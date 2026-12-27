"""Game adapter. The journal and review loop have no catalogue dependencies."""

import json
from pathlib import Path
import subprocess

from .common import identifier, local, pairs, read, require
from .delivery import rows
from .record import Journal

HOME = "tools/golden_path"
CATALOGUE = "data/common/items/items.json"
LEGACY = f"{HOME}/legacy.json"
FINALS = f"{HOME}/final.json"
CREATURES = "data/common/creatures/presentation.json"
FOLIAGE = "data/common/foliage/scatter_set.json"
MANIFESTS = "parts-library/manifests"


def _parse_data(text):
    return json.loads(text.lstrip("\ufeff"), object_pairs_hook=pairs)


def _read_data(path):
    return _parse_data(path.read_text(encoding="utf-8-sig"))


def _finals_from(documents, markers):
    require(isinstance(markers, dict), "expected item to data file mapping")
    result = {}
    for path, document in documents:
        for name, row in rows(document):
            if (row.get("final") is True or row.get("status") == "final"
                    or (path == CATALOGUE and "render" in row)
                    or row.get("stage") == "final" or row.get("quality") == "final"
                    or (isinstance(name, str) and markers.get(name) == path)):
                identifier(name)
                require(result.setdefault(name, path) == path, f"ambiguous final item {name}")
    require(markers.items() <= result.items(), "final marker has no matching game data")
    return result


def _catalogues_from(documents):
    entries = set()
    for path, document in documents:
        if path == CREATURES and isinstance(document.get("species"), dict):
            for name in document["species"]:
                entries.add((name, path))
        elif path == FOLIAGE:
            cover = document.get("cover")
            if isinstance(cover, dict) and isinstance(cover.get("profiles"), dict):
                for name in cover["profiles"]:
                    entries.add((name, path))
            if isinstance(document.get("archetypes"), list):
                for row in document["archetypes"]:
                    if isinstance(row, dict) and isinstance(row.get("name"), str):
                        entries.add((row["name"], path))
        elif path.startswith("parts-library/manifests/") and isinstance(document.get("parts"), list):
            for row in document["parts"]:
                if isinstance(row, dict) and isinstance(row.get("id"), str):
                    entries.add((row["id"], path))
    return entries


def _root_catalogues(root):
    docs = []
    for path in (CREATURES, FOLIAGE):
        file = root / path
        if file.is_file():
            docs.append((path, _read_data(local(root, path))))
    manifests = root / "parts-library/manifests"
    if manifests.is_dir():
        for file in sorted(manifests.glob("*.json")):
            rel = file.relative_to(root).as_posix()
            docs.append((rel, _read_data(local(root, rel))))
    return _catalogues_from(docs)


def _item_present(root, name, path):
    target = root / path
    if not target.is_file():
        return False
    document = _read_data(local(root, path))
    return any(row_name == name for row_name, _ in rows(document))


def history(root, base="HEAD^"):
    """Verify append-only history against a verified base commit and snapshot prior policy."""
    require(isinstance(base, str) and base.strip(), "missing comparison base")

    def git(*args):
        return subprocess.check_output(["git", *args], cwd=root, encoding="utf-8")

    require(git("rev-parse", "--is-shallow-repository").strip() == "false",
            "full git history required")
    rev = git("rev-parse", "--verify", f"{base}^0").strip()
    lengths = {}
    for name in git("ls-tree", "-r", "--name-only", rev, "--", f"{HOME}/records").splitlines():
        if name.endswith(".json"):
            prior = json.loads(git("show", f"{rev}:{name}"))
            events = prior.pop("events")
            current = read(local(root, name))
            prefix = current.pop("events")[:len(events)]
            require(current == prior and prefix == events, f"history rewritten in {name}")
            lengths[Path(name).stem] = len(events)
    if git("ls-tree", "--name-only", rev, "--", LEGACY).strip():
        prior_legacy = json.loads(git("show", f"{rev}:{LEGACY}"))
    elif git("ls-tree", "--name-only", rev, "--", CATALOGUE).strip():
        prior_legacy = [item["id"] for item in json.loads(git("show", f"{rev}:{CATALOGUE}"))["items"]]
    else:
        prior_legacy = []
    prior_markers = (json.loads(git("show", f"{rev}:{FINALS}"))
                     if git("ls-tree", "--name-only", rev, "--", FINALS).strip() else {})
    data_docs = []
    for name in sorted(git("ls-tree", "-r", "--name-only", rev, "--", "data").splitlines()):
        if name.endswith(".json"):
            data_docs.append((name, _parse_data(git("show", f"{rev}:{name}"))))
    cat_docs = [pair for pair in data_docs if pair[0] in {CREATURES, FOLIAGE}]
    for name in sorted(git("ls-tree", "-r", "--name-only", rev, "--", MANIFESTS).splitlines()):
        if name.endswith(".json"):
            pair = (name, _parse_data(git("show", f"{rev}:{name}")))
            cat_docs.append(pair)
            data_docs.append(pair)
    prior_finals = _finals_from(data_docs, prior_markers)
    return dict(base=rev, legacy=prior_legacy, finals=prior_finals,
                catalogues=_catalogues_from(cat_docs), events=lengths)


def parent_history(root):
    return history(root, "HEAD^")


def finals(root):
    # Strict game readers cannot accept additional metadata. A sidecar can mark a
    # row final, but cannot override a final declaration in game data.
    markers = read(root / FINALS)
    docs = []
    data_dir = root / "data"
    if data_dir.is_dir():
        for file in sorted(data_dir.rglob("*.json")):
            path = file.relative_to(root).as_posix()
            docs.append((path, _read_data(local(root, path))))
    manifests = root / MANIFESTS
    if manifests.is_dir():
        for file in sorted(manifests.glob("*.json")):
            path = file.relative_to(root).as_posix()
            docs.append((path, _read_data(local(root, path))))
    return _finals_from(docs, markers)


def check(root, previous=None):
    base = None
    if isinstance(previous, dict):
        base = previous.get("base")
        prev_legacy = previous.get("legacy")
        prev_finals = previous.get("finals", {})
        prev_catalogues = previous.get("catalogues")
        prior_events = previous.get("events")
    elif previous is not None:
        prev_legacy = list(previous)
        prev_finals = {}
        prev_catalogues = None
        prior_events = None
    else:
        prev_legacy = None
        prev_finals = {}
        prev_catalogues = None
        prior_events = None

    catalogue = {item["id"]: item for item in read(local(root, CATALOGUE))["items"]}
    legacy = read(root / LEGACY)
    require(isinstance(legacy, list) and legacy == sorted(set(legacy)), "invalid legacy list")
    if prev_legacy is not None:
        require(set(legacy) <= set(prev_legacy), "legacy list grew")
    marked = finals(root)
    required = dict(marked)
    for name in catalogue:
        if name not in legacy:
            require(required.setdefault(name, CATALOGUE) == CATALOGUE, f"ambiguous item {name}")
    entries = _root_catalogues(root)
    if prev_catalogues is not None:
        for name, path in sorted(entries - prev_catalogues):
            require(required.setdefault(name, path) == path, f"ambiguous item {name}")

    failures = []
    for name, path in sorted(prev_finals.items()):
        if marked.get(name) != path and _item_present(root, name, path):
            failures.append(f"final marker removed for retained asset {name} in {path}")
    for name in legacy:
        print(f"legacy  {name}")
        if name not in catalogue or "render" in catalogue[name] or name in marked:
            failures.append(f"{name} must leave the legacy list")
    journals = {}
    records_dir = root / HOME / "records"
    for path in sorted(records_dir.glob("*.json")) if records_dir.is_dir() else ():
        journal = Journal(root, path.stem, base=base)
        journals[path.stem] = journal
        if path.stem in legacy and journal.complete():
            failures.append(f"remove migrated item {path.stem} from legacy")
        if prior_events is not None:
            # A survey added by this change must have seen what the comparison base already
            # held. Files this change adds are its own work, and `next` judges the same way.
            for index, decision in journal.missed:
                if index >= prior_events.get(path.stem, 0):
                    failures.append(f"{path.stem} gather missed existing {decision} work")
    # An entry whose record was once accepted stays covered after the change which added it.
    for name, path in sorted(entries):
        if name in journals and journals[name].accepted_once():
            required.setdefault(name, path)
    for name, path in sorted(required.items()):
        if name not in journals:
            failures.append(f"{name} has no record")
            continue
        journal = journals[name]
        if not journal.complete():
            reason = ("unresolved finding" if journal.open else
                      "outdated evidence" if journal.outdated else
                      "missing owner acceptance" if not journal.due() else
                      "incomplete evidence")
            failures.append(f"{name} has {reason}")
            continue
        outputs = journal.done["integrate", None]["outputs"]
        if not any(out["role"] == "binding" and out["path"] == path for out in outputs):
            failures.append(f"{name} has no evidence for {path}")
        if path == CATALOGUE and journal.path["id"] != "hand-item":
            failures.append(f"{name} requires a hand-item contract")
    print(f"{len(required)} required, {len(legacy)} legacy, {len(journals)} records")
    require(not failures, "\n".join(failures))
