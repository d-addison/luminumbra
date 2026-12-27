"""Generate a reproducible task and a blank, input-bound receipt."""

import json

from . import attempts
from .common import HERE, atomic, digest, local, read, save


def template(name):
    return (HERE / "templates" / f"{name}.md").read_text(encoding="utf-8").strip()


def label(step, part):
    return f"{step}/{part}" if part else step


def status(journal):
    if journal.outdated:
        key, reason = journal.outdated
        return f"outdated from {label(*key)} ({reason})"
    if journal.open:
        return f"resolve {next(iter(journal.open))}"
    if journal.due():
        step, part = journal.due()
        text = f"{label(step['id'], part)} ({step['approve']})"
        if journal.version == 2:
            free, owner = journal.ready()
            text += f"; ready: {', '.join(free) or 'none'}; waiting for the owner: {', '.join(owner) or 'none'}"
        return text
    return "complete" if journal.complete() else "incomplete"


def facts(journal, step):
    """Only the profile entries and contract sections a node names in `needs`."""
    out = {}
    for kind, (node, role, field) in dict(
            profile=("profile", "project_profile", "entries"),
            contracts=("contracts", "contracts", "sections")).items():
        wanted = step["needs"].get(kind, [])
        if wanted and (node, None) in journal.done:
            ref = next(row for row in journal.done[node, None]["outputs"] if row["role"] == role)
            path = (journal.resolve_output(ref) if hasattr(journal, "resolve_output")
                    else local(journal.root, ref["path"]))
            rows = read(path)
            out[kind] = {name: rows[field].get(name, "unknown") for name in wanted}
    return out


def form(task):
    data = {k: task[k] for k in ("item", "step", "part", "attempt", "input_hash", "role")}
    data.update(actor="", when="", tool="", version="", settings="", notes="", passed=False,
                findings=[], outputs={role: {"path": "", "sha256": ""}
                                      for role, medium in task["outputs"].items()
                                      if medium != "receipt"})
    if task["step"] in {"build", "assemble"}:
        data["method"] = ""
        if task["flat"] >= task.get("patience", 3):
            data["trials"] = {}
    if task["step"] == "look":
        data["max_bytes"] = None
    if task["step"] == "integrate":
        data["capture_of"] = {"assembly": "", "binding": "", "capture": "", "dependencies": {}}
    if task["step"] in {"judge", "judge_assembly"}:
        data["scores"] = dict.fromkeys(task["criteria"])
    if task.get("record") == 2:
        data["record"] = attempts.blank()
    return data


def guidance(task):
    step = task["step"]
    if step == "look":
        return ("Approve max_bytes for the assembly. Record limits and features to preserve. "
                "Keep the approved reference available for the final comparison.")
    if step == "split":
        return ("Supply parts in dependency order, 3 to 24. Each needs id, what, joins, "
                "budget, depends and shared. Freeze the interfaces and total cost.")
    if step == "target":
        if task["sample"] == "audio/wav":
            return "Keep the original recording. Isolate the stem in a dry, level matched take."
        return template("target")
    if step in {"judge", "judge_assembly"}:
        return template("review")
    if task["flat"] >= task.get("patience", 3) and task["step"] in {"build", "assemble"}:
        return (f"Change method. Replace {task['previous_method']}. Compare three alternatives "
                "against the target. Supply trials by method name and choose the winner.")
    if step in {"build", "assemble"}:
        return ("Read the last review if present. Fix causes in shared construction. "
                "Sample the delivered result without retouching it.")
    if step == "integrate":
        text = ("Use the actual game data file as binding. Record a sample from the game. "
                "Supply capture_of with assembly, binding, capture and dependencies hashes, "
                "plus conversion when delivery uses compiled or procedural game files.")
        if "contract" in task["outputs"]:
            text += (" Include the shared validator report with passed, contract_sha256 "
                     "and schema_sha256 for these files.")
        return text
    if any(role.endswith("_report") for role in task["outputs"]):
        check = ("bytes" if step == "budgets" else "frames"
                 if step == "sound" or task["sample"] == "audio/wav" else "pixels")
        return ("Include item, step, input_hash, assembly_sha256, observations and passed. "
                f"Supply measurement with path, sha256, checker {check} and integer value.")
    return ""


def _notes(journal, task):
    lines = []
    for (step_id, scope), result in journal.done.items():
        if task["part"] and scope not in (None, task["part"]):
            continue
        receipt = read(journal.root / result["receipt"]["path"])
        extra = f" (max_bytes={result['max_bytes']})" if "max_bytes" in result else ""
        lines.append(f"- {label(step_id, scope)} ({result['approval']['role']}){extra}: "
                     f"{receipt['notes']}")
    rounds = journal.rounds.get((task["step"], task["part"]), [])
    if rounds:
        last = rounds[-1]
        # A review kept from cut work may have changed or gone since it was recorded.
        said = (read(journal.root / last["receipt"]["path"])["notes"]
                if journal.current(last["receipt"]) else "its receipt changed or is missing")
        scores = ", ".join(f"{k}={v}" for k, v in last["scores"].items())
        lines.append(f"- latest review ({scores}): {said}")
    for finding, decision in journal.decisions:
        if task["part"] and finding["part"] not in (None, task["part"]):
            continue
        target = label(finding["affects"], finding["part"])
        lines.append(f"- finding {finding['id']} [{decision['state']}] on {target}: "
                     f"proposal '{finding['proposed_change']}' — {decision['reason']}")
    return "\n".join(lines) or "No prior approved notes or finding dispositions yet."


def extras(task):
    text = ""
    if "rung" in task:
        text += ("\nMethod: " + (task["rung"] or "the ladder is used up: record result limit_reached "
                                  "and ask the owner; do not lower the goal"))
    if task.get("facts"):
        text += "\nFacts this node needs:\n" + json.dumps(task["facts"], indent=2)
    return text


def describe(journal, task, draft):
    rows = []
    seen = set()
    for row in journal.reviewed:
        key = (row["decision"], row["path"], row["reason"])
        if key not in seen:
            seen.add(key)
            rows.append(dict(row, source="reviewed"))
    for row in journal.pending["entries"]:
        key = (row["decision"], row["path"], row["reason"])
        if key not in seen:
            seen.add(key)
            rows.append(row)
    context = "\n".join(" ".join(filter(None, ["-", row["decision"], row["path"], row["reason"]]))
                        for row in rows if row["source"] != "path")
    inputs = "\n".join(f"- {row['role']}  {row['path']}  {row['sha256']}"
                       for row in task["inputs"])
    deliver = "\n".join(f"- {k}  {v}" for k, v in task["outputs"].items())
    return template("task").format(
        item=journal.item, label=label(task["step"], task["part"]), attempt=task["attempt"],
        role=task["role"], focus=journal.path["focus"], check=task["check"],
        guidance=guidance(task) + extras(task), context=context, notes=_notes(journal, task),
        inputs=inputs or "Use the gathered context.",
        outputs=deliver, form=json.dumps(draft, indent=2))


def write(journal):
    folder = journal.work / journal.item
    if journal.open:
        row = next(iter(journal.open.values()))
        draft = dict(finding_hash=digest(row), actor="", role="", when="", state="", reason="")
        text = template("decision").format(
            item=journal.item, id=row["id"], what=row["what"], proof=row["evidence"][0]["path"],
            change=row["proposed_change"], affects=row["affects"], form=json.dumps(draft, indent=2))
    elif journal.due():
        task = journal.task()
        draft = form(task)
        text = describe(journal, task, draft)
    else:
        return None
    save(folder / "draft.json", draft)
    atomic(folder / "brief.md", text + "\n")
    return (folder / "brief.md").relative_to(journal.root).as_posix()
