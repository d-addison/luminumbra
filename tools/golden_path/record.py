"""Replay the evidence journal to find the first task still due."""

from datetime import datetime, timezone
from pathlib import Path

from . import context, findings, loop
from .common import digest, exclusive, identifier, local, note, read, require, save, sha
from .evidence import artifact, outputs, parts
from .game import GAME
from .path import load


def now():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def timestamp(value):
    require(isinstance(value, str) and datetime.fromisoformat(value).tzinfo is not None,
            "supply an ISO timestamp with time zone")
    return value


def record_file(root, item, game):
    return root / game.records / f"{identifier(item)}.json"


def header(item, path):
    return dict(schema="golden_path.item", version=1, item=item, path=path["id"],
                path_version=path["hash"], skips=[
                    dict(step=step, reason=reason) for step, reason in path["skips"].items()
                ])


def start(root, item, kind, game=GAME):
    dest = record_file(root, item, game)
    path = load(kind, game.paths)
    with exclusive(root / game.work, item):
        require(not dest.exists(), f"already started {item}")
        save(dest, dict(header(item, path), events=[]))
    return Journal(root, item, game)


def _event_refs(event):
    for entry in event.get("entries", ()):
        if entry.get("path"):
            yield entry["path"], entry["sha256"]
    for key in ("inputs", "outputs", "trials", "evidence"):
        value = event.get(key)
        if isinstance(value, list):
            for ref in value:
                if ref.get("path"):
                    yield ref["path"], ref["sha256"]
        elif isinstance(value, dict) and value.get("path"):
            yield value["path"], value["sha256"]
    receipt = event.get("receipt")
    if isinstance(receipt, dict) and receipt.get("path"):
        yield receipt["path"], receipt["sha256"]


class Journal:
    def __init__(self, root, item, game=GAME):
        self.root = root
        self.game = game
        self.work = root / game.work
        self.exclude = game.exclude + (f"{game.records}/", f"{game.receipts}/")
        self.item = item
        self.file = record_file(root, item, game)
        data = read(self.file)
        self.path = load(data["path"], game.paths, data["path_version"])
        self.header = header(item, self.path)
        self.events = data.pop("events")
        require(data == self.header and isinstance(self.events, list),
                "invalid item record or changed path version")
        self.done = {}
        self.parts = []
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
        self._sha = {}
        self.active = self.history()
        self.replay()
        self._sha = None

    def event(self, **data):
        return dict(schema="golden_path.event", version=1, item=self.item,
                    path=self.path["id"], path_version=self.path["hash"], **data)

    def refresh(self):
        return Journal(self.root, self.item, self.game)

    def complete(self):
        if self.outdated or self.open or self.due():
            return False
        accepted = self.done.get(("accept", None))
        return (accepted is not None and accepted["exit_result"] == 0
                and accepted["approval"]["role"] == "owner")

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

    def _stale(self, ref, after_index=None):
        if not self.current(ref):
            return True
        if after_index is not None:
            for later in self.events[after_index + 1:]:
                for path, digest_val in _event_refs(later):
                    if path == ref["path"] and digest_val != ref["sha256"]:
                        return True
        return False

    def _earliest_stale(self, active, start_pos=0, after_index=None):
        starts = {}
        for idx in active:
            ev = self.events[idx]
            if ev["event"] == "gather":
                starts.setdefault((ev["for_step"], ev["part"]), idx)
        steps = {step["id"]: step for step in self.path["steps"]}
        best = None

        def consider(key, reason, changed=None):
            nonlocal best
            if key not in starts:
                return
            cand = (starts[key], key, reason, changed)
            if best is None or (cand[0], cand[3] is None) < (best[0], best[3] is None):
                best = cand

        for idx in active[start_pos:]:
            ev = self.events[idx]
            if ev["event"] == "gather":
                key = (ev["for_step"], ev["part"])
                for entry in ev["entries"]:
                    if entry["path"] and self._stale(entry, after_index):
                        consider(key, "existing work changed")
            elif ev["event"] in {"attempt", "judge"}:
                key = (ev["step"], ev["part"])
                if self._stale(ev["receipt"], after_index):
                    consider(key, "receipt changed")
                for out in ev["outputs"] + ev.get("trials", []):
                    if self._stale(out, after_index):
                        impl = (out["path"] != ev["receipt"]["path"]
                                and ev["step"] not in {"look", "split", "target"})
                        if impl:
                            fb = steps[ev["step"]]["feedback"]
                            target = (fb, ev["part"]) if (fb, ev["part"]) in starts else (fb, None)
                            consider(target, f"{out['role']} changed", out)
                        else:
                            consider(key, f"{out['role']} changed")
                for ref in ev["inputs"]:
                    if ref["role"] == "schema" and self._stale(ref, after_index):
                        consider(key, "schema changed")
        return best

    def history(self):
        """A restart cuts only the active view. Preserve earlier evidence and decisions."""
        active, ids, counts = [], set(), {}
        last_decision = None
        for index, event in enumerate(self.events):
            kind = event["event"]
            require(all(event[k] == v for k, v in self.event().items()), "bad event identity")
            if kind == "gather":
                key = (event["for_step"], event["part"])
                counts[key] = counts.get(key, 0) + 1
                expected = self.gathered(key, counts[key], event["entries"], event["started"],
                                         event["ended"])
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
                require(cut in active and self.events[cut]["event"] == "gather"
                        and event == self.event(event="restart", before=cut), "bad restart")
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
                stale = self._earliest_stale(active, start_pos=pos, after_index=index)
                by_invalidation = stale is not None and stale[0] == cut
                require(by_decision or by_reopen or by_invalidation, "unverified restart")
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
                if prior is None:
                    found = next(((i, pair) for i, pair in enumerate(self.decisions)
                                  if pair[0]["id"] == fid), None)
                    require(found is not None, "unknown finding to reopen")
                    idx_dec, (prior, _) = found
                    self.decisions.pop(idx_dec)
                new_ev = event["evidence"]
                require(isinstance(new_ev, list) and len(new_ev) == len(prior["evidence"])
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
        for step, part in loop.expand(self.path, self.parts):
            if (step["id"], part) not in self.done:
                return step, part
        return None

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
        if step["id"] in {"build", "assemble"}:
            role = "component" if step["id"] == "build" else "assembly"
            task["outputs"] = dict(step["outputs"])
            task["outputs"][role] = self.game.medium(self.path)
        if step["id"] == "budgets":
            task["max_bytes"] = self.done["look", None]["max_bytes"]
        task["input_hash"] = digest(task)
        return task

    def submit(self, receipt_path, ended):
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
        results = [] if failed else outputs(self.root, task, data, receipt,
                                            checker=self.game.check_artifact)
        if not failed:
            results.extend(self.game.validate(self.root, task, data))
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
        event = self.event(event=kind, step=step["id"], part=part, attempt=task["attempt"],
                           inputs=task["inputs"], input_hash=task["input_hash"], outputs=results,
                           tool=identifier(data["tool"]), tool_version=note(data["version"]),
                           settings=note(data["settings"]), started=self.pending["ended"],
                           ended=timestamp(ended), exit_result=int(failed), receipt=receipt,
                           approval=dict(who=actor, role=task["role"], when=timestamp(data["when"]),
                                         sha256=receipt["sha256"]), **details)
        opened = [self.event(**row) for row in findings.opened(self.root, task, data, event)]
        return [event, *opened]

    def _apply_retained_judgments(self, key, result, cut_failed):
        step_id, part = key
        if step_id not in {"build", "assemble"}:
            return
        target_key = ("target", part) if step_id == "build" else ("look", None)
        if target_key not in self.done:
            return
        target_hash = self.done[target_key]["outputs"][0]["sha256"]
        judge_step = "judge" if step_id == "build" else "judge_assembly"
        done_hashes = {out["sha256"] for out in result["outputs"]}
        existing = self.rounds.get(key, [])
        for judgment in cut_failed:
            if (judgment["step"] == judge_step and judgment["part"] == part
                    and judgment["target_hash"] == target_hash):
                if judgment not in existing:
                    self.rounds.setdefault(key, []).append(judgment)
                    existing = self.rounds[key]
                asset_hash = judgment["inputs"][1]["sha256"]
                if asset_hash in done_hashes and judgment["output_hash"] in done_hashes:
                    self.done.pop(key, None)

    def finish(self, step, part, result, cut_failed=()):
        key = (step["id"], part)
        self.pending = None
        if result["exit_result"]:
            return
        if result["event"] == "judge" and not result["met"]:
            retry = (step["feedback"], part)
            self.rounds.setdefault(retry, []).append(result)
            del self.done[retry]
        else:
            self.done[key] = result
            if key == ("split", None):
                self.parts = result["parts"]
            self._apply_retained_judgments(key, result, cut_failed)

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

    def replay(self):
        active_set = set(self.active)
        cut_failed = [self.events[i] for i in range(self.since, len(self.events))
                      if i not in active_set and self.events[i]["event"] == "judge"
                      and not self.events[i]["met"]]
        for idx in self.active:
            ev = self.events[idx]
            if ev["event"] == "gather":
                self.starts.setdefault((ev["for_step"], ev["part"]), idx)
        stale = self._earliest_stale(self.active)
        discovered = None
        for pos, index in enumerate(self.active):
            if stale is not None and index == stale[0]:
                _, cut_key, reason, changed = stale
                self.outdated = (cut_key, reason)
                self.changed_output = changed
                break
            event = self.events[index]
            require(self.due(), "extra events after acceptance")
            step, part = self.due()
            if self.pending is None:
                require(event["event"] == "gather" and event["for_step"] == step["id"]
                        and event["part"] == part, "gather missing or out of order")
                self.pending = event
                listed = {entry["path"] for entry in event["entries"] if entry["path"]}
                later_outputs = {out["path"] for later_idx in self.active[pos + 1:]
                                 if self.events[later_idx]["event"] in {"attempt", "judge"}
                                 for out in self.events[later_idx]["outputs"]}
                for entry in event["entries"]:
                    if (entry["source"] == "search" and entry["path"] is None
                            and entry["decision"] in {"keep", "reuse"}):
                        if discovered is None:
                            discovered = context.discover(self.root, self.item, self.game.sources,
                                                          self.exclude)
                        missed = [name for _, name in discovered.get(entry["decision"], ())
                                  if name not in listed and name not in later_outputs]
                        require(not missed,
                                f"evidence-free gather missed existing {entry['decision']} work")
                continue
            require(event["event"] in {"attempt", "judge"}, "missing receipt")
            expected = self.submit(event["receipt"]["path"], event["ended"])
            require(expected == self.events[index:index + len(expected)],
                    "evidence disagrees with the journal")
            self.finish(step, part, event, cut_failed)
        self._check_finding_proofs()

    def current(self, ref):
        name = ref["path"]
        if self._sha is not None and name in self._sha:
            return self._sha[name] == ref["sha256"]
        try:
            digest_val = sha(local(self.root, name))
        except (OSError, ValueError):
            digest_val = None
        if self._sha is not None:
            self._sha[name] = digest_val
        return digest_val == ref["sha256"]

    def restart(self, key):
        return self.event(event="restart", before=self.starts[key])

    def gathered(self, key, attempt, entries, started, ended):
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
        return self.event(event="gather", step="gather", for_step=key[0], part=key[1],
                          attempt=attempt, entries=entries, inputs=inputs, outputs=outputs,
                          started=timestamp(started), ended=timestamp(ended), exit_result=0,
                          tool="gather", tool_version="1", settings=source)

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
        if self.outdated:
            journal = self.append(self.restart(self.outdated[0]))
            if self.changed_output and not journal.open:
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
        entries = context.gather(self.root, self.item, step, self.previous(key), self.decisions,
                                 reviewed, changed, sources=self.game.sources,
                                 exclude=self.exclude)
        attempt = 1 + sum(e["event"] == "gather" and e["for_step"] == step["id"]
                          and e["part"] == part for e in self.events)
        return self.append(self.gathered(key, attempt, entries, started, now()))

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
