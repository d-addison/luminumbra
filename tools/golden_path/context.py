"""Collect public inputs before issuing a task. Search only project source areas."""

from pathlib import Path
import re

from .common import digest, fields, identifier, local, note, require, sha

TEXT = {".json", ".md", ".py", ".h", ".cpp", ".toml", ".glsl", ".yaml", ".txt"}
BINARY = {".glb", ".gltf", ".lmesh", ".wav", ".png", ".jpg", ".lanim", ".ltex", ".blend", ".ogg"}
FIXED_SOURCES = {"reviewed", "review", "revision", "decision", "finding", "search", "path"}


def matches(root, folder, item, exclude=()):
    base = root / folder
    if not base.is_dir():
        return
    words = re.compile(r"(?<![a-z0-9])" + re.sub("[-_]", "[-_ ]?", item) + r"(?![a-z0-9])",
                       re.IGNORECASE)
    found = []
    for path in base.rglob("*"):
        ext = path.suffix.lower()
        if ext not in TEXT | BINARY or not path.is_file() or path.is_symlink():
            continue
        name = path.relative_to(root).as_posix()
        if exclude and name.startswith(exclude):
            continue
        if words.search(path.name):
            found.append((0, name))
        elif ext in TEXT and path.stat().st_size <= 512_000:
            if words.search(path.read_text(encoding="utf-8", errors="replace")):
                found.append((1, name))
    for _, name in sorted(found)[:4]:
        try:
            local(root, name)
        except ValueError:
            continue
        yield name


def discover(root, item, sources, exclude=()):
    found = {"keep": [], "reuse": []}
    for folder, decision in sources:
        for name in matches(root, folder, item, exclude):
            found.setdefault(decision, []).append((Path(folder).name, name))
    return found


def gather(root, item, step, previous, decisions, reviewed=(), changed=None, *,
           sources=(), exclude=()):
    entries = []
    seen = set()

    def add(source, decision, reason, name=None):
        entry = dict(source=source, item=item, decision=decision, reason=reason)
        if name:
            entry.update(path=name, sha256=sha(root / name))
            seen.add(name)
        else:
            entry.update(path=None, sha256=digest([]))
        entries.append(entry)

    for row in reviewed:
        fields(row, "path decision reason")
        require(row["decision"] in {"keep", "reuse", "change", "missing"},
                "invalid reviewed decision")
        if row["path"] is not None:
            local(root, row["path"])
        else:
            require(row["decision"] == "missing", "only missing work can omit a source")
        add("reviewed", row["decision"], note(row["reason"]), row["path"])

    for folder, decision in sources:
        for name in matches(root, folder, item, exclude):
            if name in seen:
                continue
            reason = ("Inspect existing constraints." if decision == "keep"
                      else "Check for a shared implementation.")
            add(Path(folder).name, decision, reason, name)

    for entry in previous:
        add("review", "change", "Address the independent review.", entry["path"])
    if changed:
        try:
            source = local(root, changed["path"])
        except (OSError, ValueError):
            add("search", "missing", f"Replace missing {changed['role']} evidence.")
        else:
            add("revision", "change", f"Reconsider design against changed {changed['role']}.",
                source.relative_to(root).as_posix())
    for finding, decision in decisions:
        proof = finding["evidence"][0]
        dec_ref = decision["evidence"]
        require(sha(local(root, proof["path"])) == proof["sha256"], "finding proof changed")
        require(sha(local(root, dec_ref["path"])) == dec_ref["sha256"],
                "decision evidence changed")
        scope = (f"{finding['affects']} part {finding['part']}" if finding["part"]
                 else finding["affects"])
        state = decision["state"]
        action = "keep" if state == "rejected" else "change"
        dec_note = f"Finding {finding['id']} ({state} for {scope}): {decision['reason']}"
        add("decision", action, note(dec_note[:400]), dec_ref["path"])
        lead = (f"Rejected proposal for {finding['id']} ({scope}): " if state == "rejected"
                else f"Approved change for {finding['id']} ({scope}): ")
        add("finding", action, note((lead + finding["proposed_change"])[:400]), proof["path"])
    for decision, message in (("keep", "Verified empty search: no existing reference found."),
                              ("reuse", "Verified empty search: no shared implementation found."),
                              ("change", "No revision requested yet.")):
        if not any(entry["decision"] == decision for entry in entries):
            add("search", decision, message)
    add("path", "missing", f"Still due for {step['id']}: " + ", ".join(step["outputs"]))
    return entries


def validate(entries, item, *, sources=(), settings=None):
    require({row["decision"] for row in entries} == {"keep", "reuse", "change", "missing"},
            "invalid context")
    allowed = FIXED_SOURCES | {Path(folder).name for folder, _ in sources}
    if settings is not None:
        require(settings in {"search", "reviewed", "reviewed+search"}, "invalid gather settings")
    file_decisions = set()
    search_decisions = set()
    for row in entries:
        fields(row, "item source decision reason path sha256")
        identifier(row["source"])
        require(row["source"] in allowed, f"unsupported context source {row['source']}")
        note(row["reason"])
        require(row["item"] == item and re.fullmatch("[0-9a-f]{64}", row["sha256"]),
                "wrong context item or digest")
        if row["path"] is None:
            require(row["sha256"] == digest([]), "missing context evidence")
            if row["source"] == "reviewed":
                require(row["decision"] == "missing", "only missing work can omit a source")
            elif row["source"] == "path":
                require(row["decision"] == "missing", "invalid path entry")
            elif row["source"] == "search":
                require(settings is None or "search" in settings, "unperformed search")
                search_decisions.add(row["decision"])
            else:
                raise ValueError("missing context evidence")
        else:
            require(row["source"] not in {"search", "path"}, "file entry must name its source")
            file_decisions.add(row["decision"])
    require(not (search_decisions & file_decisions & {"keep", "reuse"}),
            "contradictory empty search")
