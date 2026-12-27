"""Generate a reproducible task and a blank, input-bound receipt."""

import json

from .common import HERE, atomic, digest, save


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
        return f"{label(step['id'], part)} ({step['approve']})"
    return "complete"


def form(task):
    data = {k: task[k] for k in ("item", "step", "part", "attempt", "input_hash", "role")}
    data.update(actor="", when="", tool="", version="", settings="", notes="", passed=False,
                findings=[], outputs={role: {"path": "", "sha256": ""}
                                      for role, medium in task["outputs"].items()
                                      if medium != "receipt"})
    if task["step"] in {"build", "assemble"}:
        data["method"] = ""
        if task["flat"] >= 3:
            data["trials"] = {}
    if task["step"] in {"judge", "judge_assembly"}:
        data["scores"] = dict.fromkeys(task["criteria"])
    return data


def guidance(task):
    step = task["step"]
    if step == "look":
        return ("Record the agreed limits and the features to preserve in the owner's notes. "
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
    if task["flat"] >= 3:
        return (f"Change method. Replace {task['previous_method']}. Compare three alternatives "
                "against the target. Supply trials by method name and choose the winner.")
    if step in {"build", "assemble"}:
        return ("Read the last review if present. Fix causes in shared construction. "
                "Sample the delivered result without retouching it.")
    if step == "integrate":
        text = "Use the actual game data file as binding. Record a sample from the game."
        if "contract" in task["outputs"]:
            text += (" Include the shared validator report with passed, contract_sha256 "
                     "and schema_sha256 for these files.")
        return text
    if any(role.endswith("_report") for role in task["outputs"]):
        return ("Include item, step and input_hash from the draft in the report. "
                "Supply observations and the boolean passed result.")
    return ""


def describe(journal, task, draft):
    first = journal.events[journal.active[0]]
    rows = [row for row in first["entries"] if first != journal.pending
            and row["source"] == "reviewed" and row["path"]]
    rows.extend(journal.pending["entries"])
    context = "\n".join(" ".join(filter(None, ["-", row["decision"], row["path"], row["reason"]]))
                        for row in rows if row["source"] != "path")
    inputs = "\n".join(f"- {row['role']}  {row['path']}  {row['sha256']}"
                       for row in task["inputs"])
    deliver = "\n".join(f"- {k}  {v}" for k, v in task["outputs"].items())
    return template("task").format(
        item=journal.item, label=label(task["step"], task["part"]), attempt=task["attempt"],
        role=task["role"], focus=journal.path["focus"], check=task["check"],
        guidance=guidance(task), context=context, inputs=inputs or "Use the gathered context.",
        outputs=deliver, form=json.dumps(draft, indent=2))


def write(journal):
    folder = journal.root / "build/golden_path" / journal.item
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
