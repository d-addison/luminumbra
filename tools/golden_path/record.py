"""Replay the evidence journal to find the first task still due."""

from datetime import datetime, timezone

from . import context, findings, loop
from .common import digest, exclusive, identifier, local, note, read, require, save, sha
from .evidence import artifact, outputs, parts
from .path import CONTRACT, load


def now():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def timestamp(value):
    require(isinstance(value, str) and datetime.fromisoformat(value).tzinfo is not None,
            "supply an ISO timestamp with time zone")
    return value


def record_file(root, item):
    return root / "tools/golden_path/records" / f"{identifier(item)}.json"


def header(item, path):
    return dict(schema="golden_path.item", version=1, item=item, path=path["id"],
                path_version=path["hash"], skips=[
                    dict(step=step, reason=reason) for step, reason in path["skips"].items()
                ])


def start(root, item, kind):
    dest = record_file(root, item)
    path = load(kind)
    with exclusive(root, item):
        require(not dest.exists(), f"already started {item}")
        save(dest, dict(header(item, path), events=[]))
    return Journal(root, item)


class Journal:
    def __init__(self, root, item):
        self.root = root
        self.item = item
        self.file = record_file(root, item)
        data = read(self.file)
        self.path = load(data["path"])
        self.events = data.pop("events")
        require(data == header(item, self.path) and isinstance(self.events, list),
                "invalid item record or changed path version")
        self.done = {}
        self.parts = []
        self.rounds = {}
        self.pending = None
        self.outdated = None
        self.changed_output = None
        self.open = {}
        self.decisions = []
        self.starts = {}
        self.active = self.history()
        self.replay()

    def event(self, **data):
        return dict(schema="golden_path.event", version=1, item=self.item,
                    path=self.path["id"], path_version=self.path["hash"], **data)

    def append(self, *events):
        with exclusive(self.root, self.item):
            before = dict(header(self.item, self.path), events=self.events)
            require(read(self.file) == before, "journal changed, reopen it")
            save(self.file, dict(before, events=self.events + list(events)))
        return Journal(self.root, self.item)

    def design_start(self, finding, active):
        key = finding["affects"]
        part = finding["part"] if key == "target" else None
        return next((i for i in active if self.events[i].get("for_step") == key
                     and self.events[i]["part"] == part), None)

    def history(self):
        """A restart cuts only the active view. Preserve earlier evidence and decisions."""
        active, ids, counts = [], set(), {}
        for index, event in enumerate(self.events):
            kind = event["event"]
            require(all(event[k] == v for k, v in self.event().items()), "bad event identity")
            if kind == "gather":
                key = (event["for_step"], event["part"])
                counts[key] = counts.get(key, 0) + 1
                expected = self.gathered(key, counts[key], event["entries"], event["started"],
                                         event["ended"])
                require(event == expected, "changed context or attempt number")
            if kind in {"gather", "attempt", "judge"}:
                require(not self.open, "settle findings before continuing")
                active.append(index)
            elif kind == "restart":
                cut = event["before"]
                require(cut in active and self.events[cut]["event"] == "gather"
                        and event == self.event(event="restart", before=cut), "bad restart")
                active = active[:active.index(cut)]
            elif kind == "finding":
                key = event["id"]
                require(key not in ids and event["state"] == "open", "invalid finding")
                ids.add(key)
                self.open[key] = event
            elif kind == "decision":
                original = self.open.pop(event["id"])
                checked = findings.decision(self.root, original, event["evidence"]["path"])
                timestamp(checked["when"])
                require(event == self.event(**checked), "unverified decision")
                self.decisions.append((original, event))
                cut = self.design_start(original, active)
                if event["state"] != "rejected" and cut is not None:
                    require(self.events[index + 1] == self.event(event="restart", before=cut),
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
        if step["check"] == CONTRACT:
            items.append(artifact(self.root, "schema", CONTRACT, "application/json"))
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
        results = [] if failed else outputs(self.root, task, data, receipt)
        if step["id"] == "target" and not failed:
            require(all(row["outputs"][0]["sha256"] != results[0]["sha256"]
                        for (key, _), row in self.done.items() if key == "target"),
                    "each part needs its own target")
        kind = "attempt"
        details = {}
        if not failed and step["id"] in {"judge", "judge_assembly"}:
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

    def finish(self, step, part, result):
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

    def invalidate(self, step, part, reason, implementation=False):
        key = (step["id"], part)
        if implementation:
            feedback = step["feedback"]
            key = (feedback, part) if (feedback, part) in self.starts else (feedback, None)
        self.done = {name: result for name, result in self.done.items()
                     if self.starts[name] < self.starts[key]}
        self.outdated = (key, reason)

    def replay(self):
        for index in self.active:
            event = self.events[index]
            require(self.due(), "extra events after acceptance")
            step, part = self.due()
            key = (step["id"], part)
            if self.pending is None:
                require(event["event"] == "gather" and event["for_step"] == step["id"]
                        and event["part"] == part, "gather missing or out of order")
                self.starts.setdefault(key, index)
                self.pending = event
                entries = event["entries"]
                for entry in entries:
                    if entry["path"] and not self.current(entry):
                        self.invalidate(step, part, "existing work changed")
                        return
                continue
            require(event["event"] in {"attempt", "judge"}, "missing receipt")
            if not self.current(event["receipt"]):
                self.invalidate(step, part, "receipt changed")
                return
            for output in event["outputs"] + event.get("trials", []):
                if not self.current(output):
                    self.changed_output = output
                    self.invalidate(step, part, f"{output['role']} changed",
                                    step["id"] not in {"look", "split", "target"})
                    return
            if step["check"] == CONTRACT and not self.current(event["inputs"][-1]):
                self.invalidate(step, part, "schema changed")
                return
            expected = self.submit(event["receipt"]["path"], event["ended"])
            require(expected == self.events[index:index + len(expected)],
                    "evidence disagrees with the journal")
            self.finish(step, part, event)

    def current(self, ref):
        try:
            return sha(local(self.root, ref["path"])) == ref["sha256"]
        except (OSError, ValueError):
            return False

    def restart(self, key):
        return self.event(event="restart", before=self.starts[key])

    def gathered(self, key, attempt, entries, started, ended):
        context.validate(entries, self.item)
        inputs = [dict(role=row["decision"], path=row["path"], sha256=row["sha256"],
                       media_type="application/octet-stream") for row in entries if row["path"]]
        outputs = [dict(role="context", path=self.file.relative_to(self.root).as_posix(),
                        media_type="application/json", sha256=digest(entries), field="entries")]
        source = "reviewed" if any(row["source"] == "reviewed" for row in entries) else "search"
        return self.event(event="gather", step="gather", for_step=key[0], part=key[1],
                          attempt=attempt, entries=entries, inputs=inputs, outputs=outputs,
                          started=timestamp(started), ended=timestamp(ended), exit_result=0,
                          tool="gather", tool_version="1", settings=source)

    def prepare(self, reviewed=()):
        if self.outdated:
            journal = self.append(self.restart(self.outdated[0]))
            if self.changed_output and not journal.open:
                return journal.gather((), self.changed_output)
            return journal.prepare()
        if self.pending or self.open or not self.due():
            return self
        return self.gather(reviewed, None)

    def gather(self, reviewed, changed):
        step, part = self.due()
        started = now()
        key = (step["id"], part)
        entries = context.gather(self.root, self.item, step, self.previous(key), self.decisions,
                                 reviewed, changed)
        attempt = 1 + sum(e["event"] == "gather" and e["for_step"] == step["id"]
                          and e["part"] == part for e in self.events)
        return self.append(self.gathered(key, attempt, entries, started, now()))

    def record(self, receipt_path):
        require(not self.outdated, "outdated evidence, request a new brief")
        if self.open:
            finding = next(iter(self.open.values()))
            decision = self.event(**findings.decision(self.root, finding, receipt_path))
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
