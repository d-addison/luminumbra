"""Collect public inputs before issuing a task. Search only project source areas."""

from pathlib import Path
import re

from .common import digest, fields, identifier, local, note, require, sha

SOURCES = {
    "data": "keep", "parts-library": "reuse", "docs": "keep", "tools": "reuse",
    "src": "reuse", "include": "reuse", "res": "reuse", "test/fixtures": "keep",
    "config": "keep",
}
TEXT = {".json", ".md", ".py", ".h", ".cpp", ".toml", ".glsl", ".yaml", ".txt"}
BINARY = {".glb", ".gltf", ".lmesh", ".wav", ".png", ".jpg", ".lanim", ".blend", ".ogg"}


def matches(root, folder, item):
    words = re.compile(r"(?<![a-z0-9])" + re.sub("[-_]", "[-_ ]?", item) + r"(?![a-z0-9])",
                       re.IGNORECASE)
    found = []
    for path in (root / folder).rglob("*"):
        ext = path.suffix.lower()
        if ext not in TEXT | BINARY or not path.is_file() or path.is_symlink():
            continue
        name = path.relative_to(root).as_posix()
        if name.startswith(("tools/golden_path/", "docs/golden-path.",
                            "docs/evidence/golden-path/")):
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


def gather(root, item, step, previous, decisions, reviewed=(), changed=None):
    entries = []

    def add(source, decision, reason, name=None):
        entry = dict(source=source, item=item, decision=decision, reason=reason)
        if name:
            entry.update(path=name, sha256=sha(root / name))
        else:
            entry.update(path=None, sha256=digest([]))
        entries.append(entry)

    if reviewed:
        for row in reviewed:
            if row["path"] is not None:
                local(root, row["path"])
            else:
                require(row["decision"] == "missing", "only missing work can omit a source")
            add("reviewed", row["decision"], note(row["reason"]), row["path"])
    else:
        for folder, decision in SOURCES.items():
            for name in matches(root, folder, item):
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
        action = "keep" if decision["state"] == "rejected" else "change"
        add("decision", action, decision["reason"], decision["evidence"]["path"])
        add("finding", action, finding["proposed_change"], finding["evidence"][0]["path"])
    for decision, message in (("keep", "No existing reference found. Search further."),
                              ("reuse", "No shared implementation found. Search further."),
                              ("change", "No revision requested yet.")):
        if not any(entry["decision"] == decision for entry in entries):
            add("search", decision, message)
    add("path", "missing", f"Still due for {step['id']}: " + ", ".join(step["outputs"]))
    return entries


def validate(entries, item):
    require({row["decision"] for row in entries} == {"keep", "reuse", "change", "missing"},
            "invalid context")
    for row in entries:
        fields(row, "item source decision reason path sha256")
        identifier(row["source"])
        note(row["reason"])
        require(row["item"] == item and re.fullmatch("[0-9a-f]{64}", row["sha256"]),
                "wrong context item or digest")
        if row["path"] is None:
            require(row["source"] in {"path", "search", "reviewed"}
                    and row["sha256"] == digest([]),
                    "missing context evidence")
