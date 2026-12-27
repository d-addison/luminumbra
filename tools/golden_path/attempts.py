"""The shared record of one attempt at one node.

Every attempt of a node keeps the same fields, whoever made it (a program, a small model, a
large model) and whoever judged it. The record is built from the receipt and the journal
only, so replaying a journal rebuilds it exactly. Fields this version does not know are kept
when a record is read and written again. Unknown values are null, never 0."""

import re

from .common import identifier, note, require

RESULTS = ("passed", "failed", "not_run", "refused", "limit_reached")
KINDS = ("program", "small_model", "large_model")
SEVERITIES = ("low", "medium", "high", "critical")
STATES = ("open", "fixed", "closed")
USAGE = ("waiting_seconds", "tokens", "cost", "peak_memory")
FIELDS = ("node", "part", "number", "parent", "result", "reason", "limit", "inputs", "commit",
          "maker", "judge", "started", "ended", "waiting_seconds", "tokens", "cost",
          "peak_memory", "proofs", "findings")
RUNG_KIND = dict(program="program", small="small_model", large="large_model")
COMMIT = re.compile(r"^([a-f0-9]{40}|[a-f0-9]{64})$")


def party(value, what):
    require(isinstance(value, dict) and set(value) >= {"kind", "name", "version"}
            and value["kind"] in KINDS, f"{what} is a program or a model: kind, name and version")
    return dict(value, kind=value["kind"], name=identifier(value["name"]),
                version=note(value["version"]))


def amount(value, what):
    require(value is None or (type(value) in (int, float) and value >= 0),
            f"{what} is a number or null (unknown), not a guess")
    return value


def finding(row):
    require(isinstance(row, dict) and row.get("severity") in SEVERITIES
            and row.get("state") in STATES, "a finding has id, severity, place and state")
    out = dict(row, id=identifier(row.get("id")), severity=row["severity"],
               place=note(row.get("place")), state=row["state"], reason=None)
    if row["state"] == "closed":
        out["reason"] = note(row.get("reason"))
    return out


def blank():
    """What a receipt fills in for the record of its attempt."""
    return dict(result="", reason="", limit=None, commit="",
                maker=dict(kind="", name="", version=""), judge=None,
                usage=dict.fromkeys(USAGE), checked={}, findings=[])


def build(task, number, parent, data, proofs, passed, started, ended, counted=None, actor=None):
    """The record of this attempt. `data` is the `record` block of the receipt; `counted` is
    the number of items a program of the node really checked, which overrides any claim."""
    require(isinstance(data, dict), "the receipt needs its attempt record")
    result = data.get("result")
    require(result in RESULTS and (result == "passed") == passed,
            "result must say passed exactly when the work passed")
    limit = data.get("limit")
    require((result == "limit_reached") == (limit is not None),
            "name the limit when, and only when, the result is limit_reached")
    reason = data.get("reason")
    if result != "passed" or reason:
        reason = note(reason)
    require(isinstance(data.get("commit"), str) and COMMIT.match(data["commit"]),
            "record the exact commit")
    maker, judge = party(data.get("maker"), "maker"), data.get("judge")
    if judge is not None:
        judge = party(judge, "judge")
        require((judge["kind"], judge["name"]) != (maker["kind"], maker["name"]),
                "a judge cannot judge their own work")
    doer = judge if task["role"] == "independent" else maker
    if actor is not None:
        require(doer is not None and doer["name"] == actor,
                "the record names the one who signed the receipt as "
                + ("judge" if task["role"] == "independent" else "maker"))
        require(maker["name"] != actor or task["role"] != "independent",
                "a judge cannot judge their own work")
    if "rung" in task:
        if task["rung"] is None:
            require(result == "limit_reached",
                    "the ladder is used up: record result limit_reached or change the path")
        else:
            require(doer is not None and doer["kind"] == RUNG_KIND[task["rung"]],
                    f"this round is for {task['rung']}: a rung is left only after "
                    f"{task['patience']} flat rounds, and never skipped")
    usage = data.get("usage", {})
    require(isinstance(usage, dict) and set(usage) <= set(USAGE), "unknown usage field")
    checked = data.get("checked", {})
    require(isinstance(checked, dict), "say how many items each proof checked")
    files = []
    for row in proofs:
        # The receipt itself, and a file a program attached to the node (evidence a report
        # measured, a dependency a binding names), count as one item each.
        own = (row["role"] not in task["outputs"] or row["role"] == "receipt"
               or row["sha256"] == proofs[-1]["sha256"])
        count = checked.get(row["role"], 1 if own else None)
        if counted is not None and not own:
            count = counted
        require(count is None or (type(count) is int and count >= 0), "checked is a count")
        files.append(dict(role=row["role"], path=row["path"], sha256=row["sha256"], checked=count))
    block = dict(node=task["step"], part=task["part"], number=number, parent=parent,
                 result=result, reason=reason, limit=None if limit is None else note(limit),
                 inputs=[dict(role=row["role"], sha256=row["sha256"]) for row in task["inputs"]],
                 commit=data["commit"], maker=maker, judge=judge, started=started, ended=ended,
                 **{key: amount(usage.get(key), key) for key in USAGE}, proofs=files,
                 findings=[finding(row) for row in data.get("findings", [])])
    require(len({row["id"] for row in block["findings"]}) == len(block["findings"]),
            "finding ids repeat")
    for key, value in data.items():
        if key not in {"usage", "checked", *FIELDS}:
            block[key] = value
    check(block)
    return block


def check(block):
    """Rules a stored record must satisfy, whoever wrote it."""
    require(block["result"] in RESULTS, "unknown result")
    if block["result"] == "passed":
        counts = [row["checked"] for row in block["proofs"]]
        empty = [row["role"] for row in block["proofs"]
                 if not (type(row["checked"]) is int and row["checked"] > 0)]
        require(counts and not empty
                or block.get("migrated") and all(n is None for n in counts),
                "a pass needs proof files and each must have checked at least one item"
                + (f" (none counted for {', '.join(empty)})" if empty else ""))
    if block["judge"] is not None and block["maker"] is not None:
        mine, theirs = block["maker"], block["judge"]
        require((mine["kind"], mine["name"]) != (theirs["kind"], theirs["name"]),
                "a judge cannot judge their own work")


def known(value, other):
    """`value` as an older reader sees it: only the fields `other` has, at every level."""
    if isinstance(value, dict) and isinstance(other, dict):
        return {key: known(item, other[key]) for key, item in value.items() if key in other}
    if isinstance(value, list) and isinstance(other, list) and len(value) == len(other):
        return [known(item, match) for item, match in zip(value, other)]
    return value


def migrate(events):
    """Attempt records of a version 1 journal, in memory only (the file is never rewritten)."""
    numbers, blocks = {}, []
    for event in events:
        if event["event"] not in {"attempt", "judge"}:
            continue
        key = (event["step"], event["part"])
        last = numbers.get(key)
        numbers[key] = (last or 0) + 1
        passed = event["exit_result"] == 0
        blocks.append(dict(
            node=event["step"], part=event["part"], number=numbers[key], parent=last,
            result="passed" if passed else "failed", reason="recorded before attempt records",
            limit=None, inputs=[dict(role=row["role"], sha256=row["sha256"])
                                for row in event["inputs"]],
            commit=None, maker=dict(kind=None, name=event["approval"]["who"],
                                    version=event["tool_version"]),
            judge=None, started=event["started"], ended=event["ended"],
            **dict.fromkeys(USAGE), proofs=[
                dict(role=row["role"], path=row["path"], sha256=row["sha256"], checked=None)
                for row in event["outputs"]], findings=[], migrated=True))
    return blocks
