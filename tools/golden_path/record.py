"""Replay the evidence journal to find the first task still due."""

from datetime import datetime, timezone
from pathlib import Path

from . import attempts, brief, context, findings, loop, programs
from .common import digest, exclusive, identifier, local, note, read, require, save, sha
from .evidence import artifact, outputs, parts
from .addons import GAME
from .path import load


def now():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def timestamp(value):
    require(isinstance(value, str) and datetime.fromisoformat(value).tzinfo is not None,
            "supply an ISO timestamp with time zone")
    return value


def record_file(root, item, game):
    return root / game.records / f"{identifier(item)}.json"


def header(item, path, version=1):
    return dict(schema="golden_path.item", version=version, item=item, path=path["id"],
                path_version=path["hash"], skips=[
                    dict(step=step, reason=reason) for step, reason in path["skips"].items()
                ])


def start(root, item, kind, game=GAME, base=None):
    dest = record_file(root, item, game)
    path = load(kind, game.paths)
    with exclusive(root / game.work, item):
        require(not dest.exists(), f"already started {item}")
        save(dest, dict(header(item, path, 2), events=[]))
    return Journal(root, item, game, base)


class Journal:
    def __init__(self, root, item, game=GAME, base=None):
        self.root = root
        self.base = base
        self.game = game
        self.work = root / game.work
        self.exclude = game.exclude + (f"{game.records}/", f"{game.receipts}/")
        self.item = item
        self.file = record_file(root, item, game)
        data = read(self.file)
        self.path = load(data["path"], game.paths, data["path_version"])
        self.version = data.get("version")
        require(self.version in (1, 2), "unknown record version")
        self.events = data.pop("events")
        expected = header(item, self.path, self.version)
        # Version 2 keeps fields it does not know; version 1 files must match exactly.
        require((data == expected if self.version == 1 else attempts.known(data, expected) == expected)
                and isinstance(self.events, list),
                "invalid item record or changed path version")
        self.header = data
        self.done = {}
        self.parts = []
        self.slices = []
        self.tries = {}
        self.fails = {}
        self.rounds = {}
        self.pending = None
        self.outdated = None
        self.changed_output = None
        self.open = {}
        self.decisions = []
        self.decision_index = {}
        self.stale_findings = []
        self.reviewed = []
        self.starts = {}
        self.since = 0
        self.observed = {}
        self.restart_before = None
        self.missed = []
        self._misses = {}
        self._sha = {}
        self._read_sha = {}
        self._profile_refresh = None
        self._prior_profile = None
        self.active = self.history()
        self.replay()
        self._sha = None
        self._read_sha = None

    def event(self, **data):
        return dict(schema="golden_path.event", version=self.version, item=self.item,
                    path=self.path["id"], path_version=self.path["hash"], **data)

    def refresh(self):
        return Journal(self.root, self.item, self.game, self.base)

    def survey_misses(self, index):
        """What the gather at `index` did not list of the work in the commit it recorded.

        The answer rests on the gather and its own base commit, so it is the same for
        `next` and the gate, whatever lands in the integration branch afterwards. A gather
        which recorded no base (the first format) cannot be judged and counts as missed."""
        if index not in self._misses:
            event = self.events[index]
            if "base" not in event:
                self._misses[index] = [f"a survey base which was never recorded; run: "
                                       f"{context.repair(self.item)}"]
            elif not context.has_base(self.root, event["base"]):
                # Landing can drop a commit which only the branch held. That costs one new
                # survey of this item, never the whole check.
                self._misses[index] = [f"a survey base which this history has; run: "
                                       f"{context.repair(self.item)}"]
            else:
                tree = context.Tree.at(self.root, event["base"],
                                       [folder for folder, _ in self.game.sources],
                                       self.game.text, self.game.binary)
                self._misses[index] = [f"existing {kind} work" for kind in context.survey_misses(
                    self.root, self.item, event["entries"], self.game.sources, self.exclude, tree)]
        return self._misses[index]

    def _step(self, step_id):
        return next(step for step in self.path["steps"] if step["id"] == step_id)

    def _active_accepted(self, active):
        return any(self.events[i]["event"] == "attempt" and self.events[i]["step"] == "accept"
                   and self.events[i]["exit_result"] == 0
                   and self.events[i]["approval"]["role"] == "owner"
                   for i in active)

    def _done_accepted(self):
        accepted = self.done.get(("accept", None))
        return (accepted is not None and accepted["exit_result"] == 0
                and accepted["approval"]["role"] == "owner")

    def complete(self):
        if self.outdated or self.open or self.due():
            return False
        return self._done_accepted()

    def accepted_once(self):
        """The owner accepted this item at some time, whatever has changed since."""
        return any(event["event"] == "attempt" and event["step"] == "accept"
                   and event["exit_result"] == 0 and event["approval"]["role"] == "owner"
                   for event in self.events)

    def migrate(self):
        path = load(self.path["id"], self.game.paths)
        require(path["hash"] != self.path["hash"], "already on this path version")
        require(not self.open and not self.stale_findings, "settle findings before migrating")
        return self.append(self.event(event="migrate", to=path["hash"],
                                      skips=header(self.item, path)["skips"]))

    def append(self, *events):
        with exclusive(self.work, self.item):
            before = dict(self.header, events=self.events)
            require(read(self.file) == before, "journal changed, reopen it")
            save(self.file, dict(before, events=self.events + list(events)))
        return self.refresh()

    def design_start(self, finding, active):
        key = finding["affects"]
        part = finding["part"] if key == "target" else None
        return next((i for i in active if self.events[i].get("for_step") == key
                     and self.events[i]["part"] == part), None)

    def _downstream_steps(self, step_id):
        downstream = {step_id}
        changed = True
        while changed:
            changed = False
            for step in self.path["steps"]:
                if step["id"] not in downstream and set(step["depends_on"]) & downstream:
                    downstream.add(step["id"])
                    changed = True
        downstream.discard(step_id)
        return downstream

    def _superseded(self, active, *, live=False):
        """Indices in `active` superseded by a later profile refresh.

        - Earlier profile events are superseded as soon as a later profile refresh gather appears.
        - Earlier downstream events are superseded once a refreshed profile records a different
          project_profile digest (so downstream work is dropped and redone), or while a refresh
          gather is pending and the prior profile file was already overwritten or removed."""
        sup_profile = set()
        sup_downstream = set()
        profile_indices = []
        last_prof_ref = None
        pending_refresh = False
        prof_step_id = None
        for idx in active:
            ev = self.events[idx]
            if ev["event"] == "gather" and ev["part"] is None:
                step = self._step(ev["for_step"])
                if step.get("program") == "profile":
                    prof_step_id = step["id"]
                    if last_prof_ref is not None:
                        sup_profile.update(profile_indices)
                        pending_refresh = True
                    profile_indices.append(idx)
            elif ev["event"] == "attempt" and ev["step"] == prof_step_id and ev["part"] is None:
                profile_indices.append(idx)
                if ev["exit_result"] == 0:
                    out = next(o for o in ev["outputs"] if o["role"] == "project_profile")
                    if (pending_refresh and last_prof_ref is not None
                            and out["sha256"] != last_prof_ref["sha256"]):
                        downstream = self._downstream_steps(prof_step_id)
                        for prev in active:
                            if prev >= idx:
                                break
                            pev = self.events[prev]
                            pstep = pev["for_step"] if pev["event"] == "gather" else pev.get("step")
                            if pstep in downstream:
                                sup_downstream.add(prev)
                    last_prof_ref = out
                    pending_refresh = False
        if (live and pending_refresh and last_prof_ref is not None
                and self.observe(last_prof_ref["path"]) != last_prof_ref["sha256"]):
            downstream = self._downstream_steps(prof_step_id)
            for prev in active:
                pev = self.events[prev]
                pstep = pev["for_step"] if pev["event"] == "gather" else pev.get("step")
                if pstep in downstream:
                    sup_downstream.add(prev)
        return sup_profile, sup_downstream

    def resolve_output(self, ref):
        """Locate `ref` on disk, falling back to an active output with the same digest when a
        superseded profile file was removed after an unchanged-content redo."""
        try:
            path = local(self.root, ref["path"])
            if "sha256" not in ref or sha(path) == ref["sha256"]:
                return path
        except (OSError, ValueError):
            pass
        if "sha256" in ref:
            for idx in reversed(self.active):
                ev = self.events[idx]
                if ev["event"] in {"attempt", "judge"}:
                    for out in ev.get("outputs", []):
                        if out.get("sha256") == ref["sha256"]:
                            try:
                                path = local(self.root, out["path"])
                                if sha(path) == ref["sha256"]:
                                    return path
                            except (OSError, ValueError):
                                continue
        return local(self.root, ref["path"])

    def _earliest_stale(self, active, observed=None):
        """Find the earliest gather to redo and the changed files behind it.

        Live mode compares the files on disk. With `observed`, the files seen when a restart
        was recorded decide, so later rebuilds or reverted files cannot unseat that restart."""
        sup_profile, sup_downstream = self._superseded(active, live=observed is None)
        superseded = sup_profile | sup_downstream
        starts = {}
        for idx in active:
            if idx in superseded:
                continue
            ev = self.events[idx]
            if ev["event"] == "gather":
                starts.setdefault((ev["for_step"], ev["part"]), idx)
        steps = {step["id"]: step for step in self.path["steps"]}
        accepted = self._active_accepted(active)
        best = None
        seen = {}

        def stale(ref, *, read_file=False):
            if observed is not None:
                return ref["path"] in observed and observed[ref["path"]] != ref["sha256"]
            if self.current_read(ref) if read_file else self.current(ref):
                return False
            seen[ref["path"]] = (self.observe_read(ref["path"]) if read_file
                                 else self.observe(ref["path"]))
            return True

        def consider(key, reason, changed=None):
            nonlocal best
            if key not in starts:
                return
            cand = (starts[key], key, reason, changed)
            if best is None or (cand[0], cand[3] is None) < (best[0], best[3] is None):
                best = cand

        for idx in active:
            if idx in superseded:
                continue
            ev = self.events[idx]
            if ev["event"] == "gather":
                key = (ev["for_step"], ev["part"])
                for entry in ev["entries"]:
                    if entry["path"] and stale(entry):
                        consider(key, "existing work changed")
            elif ev["event"] in {"attempt", "judge"}:
                key = (ev["step"], ev["part"])
                if stale(ev["receipt"]):
                    consider(key, "receipt changed")
                prog = ev.get("program") or {}
                if prog.get("program") == "profile":
                    # Repo-wide profile sources only count while in progress; in live mode
                    # _check_profile_reads refreshes the profile node alone without restarting.
                    if observed is not None and not accepted:
                        for ref in prog.get("reads", []):
                            if stale(ref, read_file=True):
                                consider(key, "files it checked changed")
                else:
                    for ref in prog.get("reads", []):
                        if stale(ref, read_file=True):
                            consider(key, "files it checked changed")
                for out in ev["outputs"] + ev.get("trials", []):
                    if stale(out):
                        impl = (out["path"] != ev["receipt"]["path"]
                                and ev["step"] not in {"look", "split", "target"})
                        if impl:
                            fb = steps[ev["step"]]["feedback"]
                            target = (fb, ev["part"]) if (fb, ev["part"]) in starts else (fb, None)
                            consider(target, f"{out['role']} changed", out)
                        else:
                            consider(key, f"{out['role']} changed")
                for ref in ev["inputs"]:
                    if ref["role"] == "schema" and stale(ref):
                        consider(key, "schema changed")
        return best, seen

    def history(self):
        """A restart cuts only the active view. Preserve earlier evidence and decisions."""
        active, ids, counts = [], set(), {}
        last_decision = None
        for index, event in enumerate(self.events):
            kind = event["event"]
            identity = self.event()
            if kind == "gather" and "base" in event:
                identity["version"] = 2
            require(all(event[k] == v for k, v in identity.items()), "bad event identity")
            if kind == "gather":
                key = (event["for_step"], event["part"])
                counts[key] = counts.get(key, 0) + 1
                expected = self.gathered(key, counts[key], event["entries"], event["started"],
                                         event["ended"], event.get("base"))
                require(event == expected, "changed context or attempt number")
                curated = [dict(path=row["path"], decision=row["decision"], reason=row["reason"])
                           for row in event["entries"] if row["source"] == "reviewed"]
                if curated:
                    self.reviewed = curated
            if kind in {"gather", "attempt", "judge"}:
                require(not self.open, "settle findings before continuing")
                active.append(index)
                last_decision = None
            elif kind == "migrate":
                target = load(self.path["id"], self.game.paths, event["to"])
                require(not self.open and target["hash"] != self.path["hash"]
                        and event == self.event(event="migrate", to=target["hash"],
                                                skips=header(self.item, target)["skips"]),
                        "invalid migration")
                self.path = target
                self.since = index + 1
                active.clear()
                last_decision = None
            elif kind == "restart":
                cut = event["before"]
                observed = event.get("observed")
                expected = self.event(event="restart", before=cut)
                if observed is not None:
                    require(isinstance(observed, dict) and observed and all(
                        isinstance(name, str) and (seen is None or (
                            isinstance(seen, str) and len(seen) == 64
                            and not set(seen) - set("0123456789abcdef")))
                        for name, seen in observed.items()), "bad restart")
                    expected = dict(expected, observed=observed)
                require(cut in active and self.events[cut]["event"] == "gather"
                        and event == expected, "bad restart")
                pos = active.index(cut)
                by_decision = (last_decision is not None
                               and last_decision[1]["state"] != "rejected"
                               and cut == self.design_start(last_decision[0], active))
                by_reopen = False
                if index + 1 < len(self.events) and self.events[index + 1]["event"] == "reopen":
                    fid = self.events[index + 1]["id"]
                    d_idx = self.decision_index.get(fid)
                    if d_idx is not None:
                        expected_cut = next((i for i in active if i > d_idx
                                             and self.events[i]["event"] == "gather"), None)
                        by_reopen = cut == expected_cut
                # A gather with no work after it holds nothing worth keeping.
                by_pending = cut == active[-1]
                by_invalidation = False
                if observed:
                    stale, _ = self._earliest_stale(active, observed)
                    by_invalidation = stale is not None and stale[0] == cut
                by_missed = False
                if not (by_decision or by_reopen or by_pending or by_invalidation):
                    # A survey which missed work in its base is redone, whatever followed it.
                    by_missed = bool(self.survey_misses(cut))
                require(by_decision or by_reopen or by_pending or by_invalidation or by_missed,
                        "unverified restart")
                active = active[:pos]
                last_decision = None
            elif kind == "finding":
                key = event["id"]
                require(key not in ids and event["state"] == "open", "invalid finding")
                ids.add(key)
                self.open[key] = event
                last_decision = None
            elif kind == "reopen":
                fid = event["id"]
                prior = self.open.pop(fid, None)
                prior_decision = None
                if prior is None:
                    found = next(((i, pair) for i, pair in enumerate(self.decisions)
                                  if pair[0]["id"] == fid), None)
                    require(found is not None, "unknown finding to reopen")
                    idx_dec, (prior, _) = found
                    self.decisions.pop(idx_dec)
                    prior_decision = self.decision_index[fid]
                new_ev = event["evidence"]
                require(prior_decision is None or not any(i > prior_decision for i in active),
                        "reopen needs a restart first")
                require(isinstance(new_ev, list) and len(new_ev) == len(prior["evidence"])
                        and all(isinstance(r.get("sha256"), str) and len(r["sha256"]) == 64
                                and not set(r["sha256"]) - set("0123456789abcdef")
                                for r in new_ev)
                        and [r["path"] for r in new_ev] == [r["path"] for r in prior["evidence"]]
                        and any(a["sha256"] != b["sha256"]
                                for a, b in zip(new_ev, prior["evidence"]))
                        and all(r["role"] == "proof"
                                and r["media_type"] == "application/octet-stream"
                                for r in new_ev)
                        and event == self.event(event="reopen", id=fid, evidence=new_ev,
                                                reason=note(event["reason"])),
                        "invalid reopen")
                self.open[fid] = dict(prior, evidence=new_ev)
                last_decision = None
            elif kind == "decision":
                original = self.open.pop(event["id"])
                checked = findings.decision(self.root, original, event["evidence"]["path"])
                timestamp(checked["when"])
                require(event == self.event(**checked), "unverified decision")
                self.decisions.append((original, event))
                self.decision_index[event["id"]] = index
                last_decision = (original, event)
                cut = self.design_start(original, active)
                if event["state"] != "rejected" and cut is not None:
                    require(index + 1 < len(self.events)
                            and self.events[index + 1] == self.event(event="restart", before=cut),
                            "accepted change needs design review")
            else:
                raise ValueError("unknown event")
        return active

    def due(self):
        if self._profile_refresh is not None:
            return self._step(self._profile_refresh), None
        for step, part in loop.expand(self.path, self.parts, self.slices):
            if (step["id"], part) not in self.done:
                return step, part
        return None

    def ready(self):
        """Steps whose dependencies are all done, split into those anyone may start and those
        which wait for the owner. The journal itself still records one attempt at a time."""
        units = {None: [None], "part": self.parts, "slice": self.slices}
        finished = {"gather"} | {step["id"] for step in self.path["steps"]
                    if units[step.get("scope")]
                    and all((step["id"], unit) in self.done for unit in units[step.get("scope")])}
        if self._profile_refresh is not None:
            finished.discard(self._profile_refresh)
        rows = [step for step in self.path["steps"][1:]
                if step["id"] not in finished and set(step["depends_on"]) <= finished]
        return ([step["id"] for step in rows if step["approve"] != "owner"],
                [step["id"] for step in rows if step["approve"] == "owner"])

    def previous(self, key):
        rounds = self.rounds.get(key, [])
        return rounds[-1]["outputs"] if rounds else []

    def sources(self, step, part):
        items = []
        for role in step["inputs"]:
            if role == "context":
                items.extend(self.pending["outputs"])
                continue
            matches = [file for (_, scope), result in self.done.items()
                       if not part or scope in (None, part)
                       for file in result["outputs"] if file["role"] == role]
            require(matches, f"missing input {role}")
            items.extend(matches)
        items.extend(self.previous((step["id"], part)))
        items.extend(self.game.inputs(self.root, step))
        return items

    def task(self):
        step, part = self.due()
        key = (step["id"], part)
        rounds = self.rounds.get(key, [])
        task = dict(item=self.item, step=step["id"], part=part, attempt=self.pending["attempt"],
                    path_version=self.path["hash"], context_hash=digest(self.pending),
                    prior_hash=digest(list(self.done.values())),
                    inputs=self.sources(step, part), outputs=step["outputs"],
                    role=step["approve"], check=step["check"], criteria=self.path["criteria"],
                    sample=self.path["sample"], flat=loop.flat_rounds(rounds),
                    previous_method=rounds[-1]["method"] if rounds else None)
        if self.version == 2:
            task.update(record=2, bar=self.path.get("bar", 8),
                        patience=loop.patience(self.path))
            task["flat"] += self.fails.get(key, 0)
            if "ladder" in step:
                task["rung"] = loop.rung(step["ladder"], task["flat"], task["patience"])
            if "needs" in step:
                task["facts"] = brief.facts(self, step)
        if step["id"] in {"build", "assemble"}:
            role = "component" if step["id"] == "build" else "assembly"
            task["outputs"] = dict(step["outputs"])
            task["outputs"][role] = self.game.medium(self.path)
        if step["id"] == "budgets":
            task["max_bytes"] = self.done["look", None]["max_bytes"]
        task["input_hash"] = digest(task)
        return task

    def submit(self, receipt_path, ended, pinned=None, stored=None):
        task = self.task()
        step, part = self.due()
        receipt = artifact(self.root, "receipt", receipt_path, "application/json")
        data = read(self.root / receipt_path)
        for key in ("item", "step", "part", "attempt", "input_hash", "role"):
            require(data[key] == task[key], f"wrong {key} in receipt")
        actor = identifier(data["actor"])
        note(data["notes"])
        failed = data["passed"] is False
        require(data["passed"] is True or (failed and data.get("findings") and
                not data["outputs"]), "failed work needs a finding and earns no credit")
        if task["role"] == "independent":
            require(all(actor != result["approval"]["who"] for result in self.done.values()
                        if result["approval"]["role"] == "tool"), "reviewer is a producer")
        earlier = [out for result in self.done.values() for out in result["outputs"]]
        results = [] if failed else outputs(self.root, task, data, receipt,
                                            checker=self.game.check_artifact, known=earlier)
        if not failed:
            results.extend(self.game.validate(self.root, task, data))
        checked = None
        if not failed and step.get("program") is not None:
            if stored is None or step["program"] in programs.PURE:
                checked = programs.run_program(self, step, task, results)
            else:
                # Replaying live-file programs judges from what was recorded; the files the check
                # read are compared by digest instead of making the record unreadable.
                checked = stored.get("program")
                require(isinstance(checked, dict) and checked.get("program") == step["program"]
                        and type(checked.get("counted")) is int
                        and isinstance(checked.get("reads"), list)
                        and all(isinstance(row, dict) and isinstance(row.get("path"), str)
                                and (row.get("sha256") is None or (
                                    isinstance(row.get("sha256"), str) and len(row["sha256"]) == 64
                                    and not set(row["sha256"]) - set("0123456789abcdef")))
                                for row in checked["reads"])
                        and [row["path"] for row in checked["reads"]] == programs.read_paths(
                            self, step, results),
                        "the check of this node was not recorded")
        counted = checked["counted"] if checked else None
        if step["id"] == "target" and not failed:
            require(all(row["outputs"][0]["sha256"] != results[0]["sha256"]
                        for (key, _), row in self.done.items() if key == "target"),
                    "each part needs its own target")
        kind = "attempt"
        details = {}
        if not failed and step["id"] == "look":
            limit = data.get("max_bytes")
            require(type(limit) is int and limit > 0, "approve a positive assembly byte budget")
            details["max_bytes"] = limit
        elif not failed and step["id"] in {"judge", "judge_assembly"}:
            kind = "judge"
            maker = self.done[step["feedback"], part]
            details.update(loop.review(task, data, maker["approval"]["who"]),
                           method=maker["method"])
        elif not failed and step["id"] in {"build", "assemble"}:
            details.update(loop.method(self.root, task, data))
        elif not failed and step["id"] == "split":
            details["parts"] = parts(read(self.root / results[0]["path"]))
        elif not failed and step["id"] == "slices":
            details["slices"] = [row["id"] for row in
                                 read(self.root / results[0]["path"])["slices"]]
        if self.version == 2:
            if checked:
                details["program"] = checked
            number = self.tries.get((step["id"], part), 0)
            details["node_attempt"] = attempts.build(
                task, number + 1, number or None, data.get("record"),
                [*results, dict(role="receipt", path=receipt["path"], sha256=receipt["sha256"])],
                not failed, self.pending["ended"], timestamp(ended), counted, actor)
        event = self.event(event=kind, step=step["id"], part=part, attempt=task["attempt"],
                           inputs=task["inputs"], input_hash=task["input_hash"], outputs=results,
                           tool=identifier(data["tool"]), tool_version=note(data["version"]),
                           settings=note(data["settings"]), started=self.pending["ended"],
                           ended=timestamp(ended), exit_result=int(failed), receipt=receipt,
                           approval=dict(who=actor, role=task["role"], when=timestamp(data["when"]),
                                         sha256=receipt["sha256"]), **details)
        opened = [self.event(**row) for row in findings.opened(self.root, task, data, event, pinned)]
        return [event, *opened]

    def _retain(self, judgments, upto):
        """Count failed judgments of work a restart cut, in the order they happened."""
        while judgments and judgments[0][0] < upto:
            _, judgment = judgments.pop(0)
            part = judgment["part"]
            if judgment["step"] == "judge":
                key, target_key = ("build", part), ("target", part)
            elif judgment["step"] == "judge_assembly":
                key, target_key = ("assemble", part), ("look", None)
            else:
                continue
            if (target_key not in self.done or judgment["target_hash"]
                    != self.done[target_key]["outputs"][0]["sha256"]):
                continue
            self.rounds.setdefault(key, []).append(judgment)
            result = self.done.get(key)
            if result is not None:
                done_hashes = {out["sha256"] for out in result["outputs"]}
                if (judgment["inputs"][1]["sha256"] in done_hashes
                        and judgment["output_hash"] in done_hashes):
                    del self.done[key]

    def _profile_changed(self, prior, current):
        old = next(out for out in prior["outputs"] if out["role"] == "project_profile")
        new = next(out for out in current["outputs"] if out["role"] == "project_profile")
        return old["sha256"] != new["sha256"]

    def _drop_after(self, step_id):
        downstream = self._downstream_steps(step_id)
        self.done = {k: v for k, v in self.done.items() if k[0] not in downstream}
        self.rounds = {k: v for k, v in self.rounds.items() if k[0] not in downstream}
        self.fails = {k: v for k, v in self.fails.items() if k[0] not in downstream}
        if "split" in downstream:
            self.parts = []
        if "slices" in downstream:
            self.slices = []

    def finish(self, step, part, result):
        key = (step["id"], part)
        self.pending = None
        self.tries[key] = self.tries.get(key, 0) + 1
        if result["exit_result"]:
            self.fails[key] = self.fails.get(key, 0) + 1
            return
        if result["event"] == "judge" and not result["met"]:
            retry = (step["feedback"], part)
            self.rounds.setdefault(retry, []).append(result)
            del self.done[retry]
        else:
            self.done[key] = result
            if key == ("split", None):
                self.parts = result["parts"]
            if key == ("slices", None):
                self.slices = result["slices"]
            if (self._prior_profile is not None
                    and key == (self._prior_profile["step"], self._prior_profile["part"])):
                prior = self._prior_profile
                self._prior_profile = None
                if self._profile_changed(prior, result):
                    self._drop_after(key[0])

    def _check_finding_proofs(self):
        remaining = []
        for finding, dec in self.decisions:
            if any(not self.current(ref) for ref in finding["evidence"]):
                d_idx = self.decision_index[finding["id"]]
                self.stale_findings.append((finding, d_idx))
                cut = next((i for i in self.active if i > d_idx
                            and self.events[i]["event"] == "gather"), None)
                if cut is not None:
                    ck = (self.events[cut]["for_step"], self.events[cut]["part"])
                    if (not self.outdated or self.outdated[0][0] == "finding"
                            or cut <= self.starts[self.outdated[0]]):
                        self.done = {name: res for name, res in self.done.items()
                                     if self.starts[name] < cut}
                        self.outdated = (ck, "finding proof changed")
                        self.changed_output = None
                        self.observed = {}
                        self.restart_before = None
                elif not self.outdated:
                    self.outdated = (("finding", finding["id"]), "finding proof changed")
            else:
                remaining.append((finding, dec))
        self.decisions = remaining
        for finding in self.open.values():
            if any(not self.current(ref) for ref in finding["evidence"]):
                self.stale_findings.append((finding, None))
                if not self.outdated:
                    self.outdated = (("finding", finding["id"]), "finding proof changed")

    def _check_profile_reads(self):
        """While in progress, a changed repo-wide profile source redoes the profile node alone.
        Once the owner accepts the item, repo-wide profile sources are history."""
        if self.outdated or self.open or self._done_accepted():
            return
        for (step_id, part), ev in self.done.items():
            if part is None and (ev.get("program") or {}).get("program") == "profile":
                if any(not self.current_read(ref) for ref in ev["program"].get("reads", [])):
                    self.outdated = ((step_id, None), "files it checked changed")
                    self._profile_refresh = step_id
                    return

    def replay(self):
        active_set = set(self.active)
        retained = [(i, self.events[i]) for i in range(self.since, len(self.events))
                    if i not in active_set and self.events[i]["event"] == "judge"
                    and not self.events[i]["met"]]
        sup_profile, sup_downstream = self._superseded(self.active, live=True)
        superseded = sup_profile | sup_downstream
        for idx in self.active:
            if idx in superseded:
                continue
            ev = self.events[idx]
            if ev["event"] == "gather":
                self.starts.setdefault((ev["for_step"], ev["part"]), idx)
        stale, seen = self._earliest_stale(self.active)
        for pos, index in enumerate(self.active):
            if stale is not None and index == stale[0]:
                _, cut_key, reason, changed = stale
                self.outdated = (cut_key, reason)
                self.changed_output = changed
                self.observed = seen
                break
            self._retain(retained, index)
            event = self.events[index]
            require(self.due(), "extra events after acceptance")
            step, part = self.due()
            if self.pending is None:
                if (event["event"] == "gather" and event["part"] is None
                        and (event["for_step"], None) in self.done
                        and self._step(event["for_step"]).get("program") == "profile"):
                    step, part = self._step(event["for_step"]), None
                    self._prior_profile = self.done.pop((step["id"], None))
                else:
                    require(event["event"] == "gather" and event["for_step"] == step["id"]
                            and event["part"] == part, "gather missing or out of order")
                if index not in superseded and self.survey_misses(index):
                    # The survey missed work which its base holds: it is redone. Nothing
                    # recorded after it can be trusted to rest on the right context.
                    self.missed.extend((index, kind) for kind in self.survey_misses(index))
                    self.outdated = ((event["for_step"], event["part"]), "existing work changed")
                    self.restart_before = index
                    break
                self.pending = event
                continue
            require(event["event"] in {"attempt", "judge"}, "missing receipt")
            if index in superseded:
                # Superseded profile attempt (or downstream attempt dropped by a profile content
                # change): its live files may have been overwritten or deleted during the redo.
                require(event["step"] == step["id"] and event["part"] == part
                        and event["attempt"] == self.pending["attempt"],
                        "evidence disagrees with the journal")
                self.finish(step, part, event)
                continue
            following = []
            for later in self.events[index + 1:]:
                if later["event"] != "finding":
                    break
                following.extend(later["evidence"])
            expected = self.submit(event["receipt"]["path"], event["ended"],
                                   {ref["path"]: ref for ref in following}, stored=event)
            stored = self.events[index:index + len(expected)]
            if self.version == 2:
                stored = [attempts.known(row, new) for row, new in zip(stored, expected)]
            require(expected == stored, "evidence disagrees with the journal")
            self.finish(step, part, event)
        self._retain(retained, len(self.events))
        self._check_finding_proofs()
        self._check_profile_reads()

    def observe(self, name):
        if self._sha is not None and name in self._sha:
            return self._sha[name]
        try:
            digest_val = sha(local(self.root, name))
        except (OSError, ValueError):
            digest_val = None
        if self._sha is not None:
            self._sha[name] = digest_val
        return digest_val

    def observe_read(self, name):
        if self._read_sha is not None and name in self._read_sha:
            return self._read_sha[name]
        try:
            digest_val = programs.fingerprint(self.root, name)
        except (OSError, ValueError):
            digest_val = None
        if self._read_sha is not None:
            self._read_sha[name] = digest_val
        return digest_val

    def current(self, ref):
        return self.observe(ref["path"]) == ref["sha256"]

    def current_read(self, ref):
        return self.observe_read(ref["path"]) == ref["sha256"]

    def restart(self, key):
        before = self.restart_before if self.restart_before is not None else self.starts[key]
        extra = dict(observed=self.observed) if self.observed else {}
        return self.event(event="restart", before=before, **extra)

    def gathered(self, key, attempt, entries, started, ended, base):
        area_sources = {Path(folder).name for folder, _ in self.game.sources}
        has_reviewed = any(row["source"] == "reviewed" for row in entries)
        has_search = any(row["source"] == "search" or row["source"] in area_sources
                         for row in entries)
        if has_reviewed and has_search:
            source = "reviewed+search"
        elif has_reviewed:
            source = "reviewed"
        else:
            source = "search"
        context.validate(entries, self.item, sources=self.game.sources, settings=source)
        inputs = [dict(role=row["decision"], path=row["path"], sha256=row["sha256"],
                       media_type="application/octet-stream") for row in entries if row["path"]]
        outputs = [dict(role="context", path=self.file.relative_to(self.root).as_posix(),
                        media_type="application/json", sha256=digest(entries), field="entries")]
        event = self.event(event="gather", step="gather", for_step=key[0], part=key[1],
                           attempt=attempt, entries=entries, inputs=inputs, outputs=outputs,
                           started=timestamp(started), ended=timestamp(ended), exit_result=0,
                           tool="gather", tool_version="1", settings=source)
        if base is not None:
            # Version 2 names the commit the survey was made against; version 1 does not.
            event.update(version=2, base=context.base_format(base))
        return event

    def _persisted_reviewed(self):
        rows = []
        for row in self.reviewed:
            if row["path"] is None:
                rows.append(row)
                continue
            try:
                local(self.root, row["path"])
            except (OSError, ValueError):
                rows.append(dict(path=None, decision="missing",
                                 reason=f"Previously reviewed source removed: {row['reason']}"[:400]))
            else:
                rows.append(row)
        return rows

    def prepare(self, reviewed=()):
        if self.stale_findings:
            finding, d_idx = self.stale_findings[0]
            cut = (next((i for i in self.active if i > d_idx
                         and self.events[i]["event"] == "gather"), None)
                   if d_idx is not None else None)
            earlier_other = (self.outdated and self.outdated[0][0] != "finding"
                             and (cut is None or self.starts[self.outdated[0]] < cut))
            if not earlier_other:
                events = []
                if cut is not None:
                    events.append(self.event(event="restart", before=cut))
                new_ev = [artifact(self.root, "proof", ref["path"], "application/octet-stream")
                          for ref in finding["evidence"]]
                events.append(self.event(event="reopen", id=finding["id"], evidence=new_ev,
                                         reason="finding proof changed"))
                return self.append(*events).prepare(reviewed)
        if self._profile_refresh is not None:
            if self.pending is not None:
                return self.append(self.event(event="restart", before=self.active[-1])).prepare(reviewed)
            return self.gather((), None)
        if self.outdated:
            journal = self.append(self.restart(self.outdated[0]))
            if (self.changed_output and not journal.open and not journal.stale_findings
                    and not journal._profile_refresh):
                carry = reviewed or (journal._persisted_reviewed()
                                     if journal.due() and journal.due()[0]["id"] == "look" else ())
                return journal.gather(carry, self.changed_output)
            return journal.prepare(reviewed)
        if self.pending or self.open or not self.due():
            return self
        carry = reviewed or (self._persisted_reviewed()
                             if self.due()[0]["id"] == "look" else ())
        return self.gather(carry, None)

    def gather(self, reviewed, changed):
        step, part = self.due()
        started = now()
        key = (step["id"], part)
        review = [ref for ref in self.previous(key) if self.current(ref)]
        self.base = context.resolve_base(self.root, self.base)
        tree = context.Tree.at(self.root, self.base, [folder for folder, _ in self.game.sources],
                               self.game.text, self.game.binary)
        entries = context.gather(self.root, self.item, step, review, self.decisions,
                                 reviewed, changed, tree=tree, sources=self.game.sources,
                                 exclude=self.exclude)
        attempt = 1 + sum(e["event"] == "gather" and e["for_step"] == step["id"]
                          and e["part"] == part for e in self.events)
        return self.append(self.gathered(key, attempt, entries, started, now(), self.base))

    def record(self, receipt_path):
        require(not self.outdated and not self.stale_findings,
                "outdated evidence, request a new brief")
        if self.open:
            finding = next(iter(self.open.values()))
            decision = self.event(**findings.decision(self.root, finding, receipt_path,
                                                      verify_proof=True))
            timestamp(decision["when"])
            cut = self.design_start(finding, self.active)
            if decision["state"] == "rejected" or cut is None:
                return self.append(decision)
            return self.append(decision, self.event(event="restart", before=cut))
        require(self.pending is not None, "run next before recording")
        return self.append(*self.submission(receipt_path))

    def submission(self, receipt_path):
        events = self.submit(receipt_path, now())
        ids = [entry["id"] for entry in events[1:]]
        require(len(ids) == len(set(ids)) and not any(
            e["event"] == "finding" and e["id"] in ids for e in self.events
        ), "use unique finding identifiers")
        return events
