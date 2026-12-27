"""Game adapter. The journal and review loop have no catalogue dependencies."""

import json
import subprocess

from .common import identifier, local, read, require
from .record import Journal

HOME = "tools/golden_path"
CATALOGUE = "data/common/items/items.json"
LEGACY = f"{HOME}/legacy.json"


def parent_history(root):
    """Verify append-only history and return the previous ceiling for legacy items."""
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=root, encoding="utf-8")

    for name in git("ls-tree", "-r", "--name-only", "HEAD^", "--", f"{HOME}/records").splitlines():
        if name.endswith(".json"):
            prior = json.loads(git("show", f"HEAD^:{name}"))
            events = prior.pop("events")
            current = read(local(root, name))
            prefix = current.pop("events")[:len(events)]
            require(current == prior and prefix == events, f"history rewritten in {name}")
    if git("ls-tree", "--name-only", "HEAD^", "--", LEGACY).strip():
        return json.loads(git("show", f"HEAD^:{LEGACY}"))
    return [item["id"] for item in json.loads(git("show", f"HEAD^:{CATALOGUE}"))["items"]
            if "fallback" in item and "render" not in item]


def rows(data, key=None):
    if isinstance(data, list):
        for row in data:
            yield from rows(row)
    elif isinstance(data, dict):
        yield data.get("id", data.get("name", key)), data
        for name, value in data.items():
            yield from rows(value, name)


def finals(root):
    # Strict game readers cannot accept additional metadata. A sidecar can mark a
    # row final, but cannot override a final declaration in game data.
    markers = read(root / HOME / "final.json")
    require(isinstance(markers, dict), "expected item to data file mapping")
    result = {}
    for file in sorted((root / "data").rglob("*.json")):
        path = file.relative_to(root).as_posix()
        for name, row in rows(read(local(root, path))):
            if (row.get("final") is True or row.get("status") == "final"
                    or (path == CATALOGUE and "render" in row)
                    or row.get("stage") == "final" or row.get("quality") == "final"
                    or (isinstance(name, str) and markers.get(name) == path)):
                identifier(name)
                require(result.setdefault(name, path) == path, f"ambiguous final item {name}")
    require(markers.items() <= result.items(), "final marker has no matching game data")
    return result


def check(root, previous=None):
    catalogue = read(local(root, CATALOGUE))["items"]
    fallback = {item["id"] for item in catalogue if "fallback" in item and "render" not in item}
    legacy = read(root / LEGACY)
    require(isinstance(legacy, list) and legacy == sorted(set(legacy)), "invalid legacy list")
    if previous is not None:
        require(set(legacy) <= set(previous), "legacy list grew")
    marked = finals(root)
    failures = []
    for name in legacy:
        print(f"legacy  {name}")
        if name not in fallback or name in marked:
            failures.append(f"{name} must leave the legacy list")
    journals = {}
    for path in sorted((root / HOME / "records").glob("*.json")):
        journal = Journal(root, path.stem)
        journals[path.stem] = journal
        if path.stem in legacy and not (journal.due() or journal.outdated or journal.open):
            failures.append(f"remove migrated item {path.stem} from legacy")
    for name, path in marked.items():
        if name not in journals:
            failures.append(f"{name} has no record")
            continue
        journal = journals[name]
        if journal.outdated or journal.open or journal.due():
            failures.append(f"{name} has incomplete or outdated evidence")
            continue
        outputs = journal.done["integrate", None]["outputs"]
        if not any(out["role"] == "binding" and out["path"] == path for out in outputs):
            failures.append(f"{name} has no evidence for {path}")
        if path == CATALOGUE and journal.path["id"] != "hand-item":
            failures.append(f"{name} requires a hand-item contract")
    if previous is not None:
        for name in (set(previous) - set(legacy)) & fallback:
            journal = journals.get(name)
            if not journal or journal.outdated or journal.open or journal.due():
                failures.append(f"unfinished fallback {name} left the legacy list")
    print(f"{len(marked)} final, {len(legacy)} legacy, {len(journals)} records")
    require(not failures, "\n".join(failures))
