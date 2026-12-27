"""Collect public inputs before issuing a task. Search only project source areas."""

import json
from pathlib import Path
import re
import subprocess

from .common import digest, fields, identifier, local, note, require, sha

TEXT = {".json", ".md", ".py", ".h", ".cpp", ".toml", ".glsl", ".yaml", ".txt"}
BINARY = {".glb", ".gltf", ".lmesh", ".wav", ".png", ".jpg", ".lanim", ".ltex", ".blend", ".ogg"}
FIXED_SOURCES = {"reviewed", "review", "revision", "decision", "finding", "search", "path"}


LIMIT = 4
MAX_TEXT = 512_000


def _words(item):
    return re.compile(r"(?<![a-z0-9])" + re.sub("[-_]", "[-_ ]?", item) + r"(?![a-z0-9])",
                      re.IGNORECASE)


def _hit(words, name, text):
    """0 when the file name matches, 1 when its text does, None otherwise."""
    if words.search(Path(name).name):
        return 0
    if text is not None and words.search(text):
        return 1
    return None


def _live_text(path):
    if path.suffix.lower() in TEXT and path.stat().st_size <= MAX_TEXT:
        return path.read_text(encoding="utf-8", errors="replace")
    return None


def _public(root, nearest):
    for _, name in nearest:
        try:
            local(root, name)
        except ValueError:
            continue
        yield name


def matches(root, folder, item, exclude=(), tree=None):
    """Existing files that name the item, nearest first, at most LIMIT.

    With a `tree` the files and their text are those of that commit; only files which are
    still present in `root` are returned."""
    words = _words(item)
    found = []
    if tree is not None:
        # Work which no longer says so would not be in a new survey either.
        for name in _public(root, tree.search(folder, item, exclude)):
            if _hit(words, name, _live_text(root / name)) is not None:
                yield name
        return
    base = root / folder
    if not base.is_dir():
        return
    for path in base.rglob("*"):
        if path.suffix.lower() not in TEXT | BINARY or not path.is_file() or path.is_symlink():
            continue
        name = path.relative_to(root).as_posix()
        if exclude and name.startswith(exclude):
            continue
        kind = _hit(words, path.name, _live_text(path))
        if kind is not None:
            found.append((kind, name))
    yield from _public(root, sorted(found)[:LIMIT])


def discover(root, item, sources, exclude=(), tree=None):
    found = {"keep": [], "reuse": []}
    for folder, decision in sources:
        for name in matches(root, folder, item, exclude, tree):
            found.setdefault(decision, []).append((Path(folder).name, name))
    return found


def _git(root, *args, data=None):
    """Output of a git command, or None when git is missing or the command fails."""
    try:
        with subprocess.Popen(["git", "-C", str(root), *args], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as proc:
            out, _ = proc.communicate(data)
    except OSError:
        return None
    return out if proc.returncode == 0 else None


def resolve_base(root, base=None):
    """The commit a survey is judged against: the given one, else where this work branched
    from the integration branch. None outside a git checkout."""
    if base is not None:
        rev = _git(root, "rev-parse", "--verify", "--quiet", f"{base}^0")
        require(rev, "unknown comparison base")
        return rev.decode().strip()
    for ref in ("origin/devel", "origin/main", "devel", "main"):
        if _git(root, "rev-parse", "--verify", "--quiet", f"{ref}^0"):
            point = _git(root, "merge-base", "HEAD", ref)
            if point:
                return point.decode().strip()
    head = _git(root, "rev-parse", "--verify", "--quiet", "HEAD^0")
    return head.decode().strip() if head else None


class Tree:
    """The text of the searched source folders at one commit, read once per process."""

    _loaded = {}

    def __init__(self, root, rev, folders):
        self.root = root
        self.rev = rev
        self.files = {}
        self.events = {}
        self.found = {}
        listing = _git(root, "ls-tree", "-r", "-z", "-l", rev, "--", *folders) or b""
        wanted = []
        for row in listing.split(b"\0"):
            if not row:
                continue
            info, _, raw = row.partition(b"\t")
            mode, kind, blob, size = info.decode().split()
            name = raw.decode("utf-8", "surrogateescape")
            if kind != "blob" or mode == "120000" or Path(name).suffix.lower() not in TEXT | BINARY:
                continue
            self.files[name] = None
            if Path(name).suffix.lower() in TEXT and int(size) <= MAX_TEXT:
                wanted.append((name, blob))
        if wanted:
            out = _git(root, "cat-file", "--batch",
                       data="".join(f"{blob}\n" for _, blob in wanted).encode()) or b""
            pos = 0
            for name, _ in wanted:
                end = out.index(b"\n", pos)
                head = out[pos:end].split()
                if len(head) < 3:
                    pos = end + 1
                    continue
                size = int(head[2])
                self.files[name] = out[end + 1:end + 1 + size].decode("utf-8", "replace")
                pos = end + 1 + size + 1

    @classmethod
    def at(cls, root, rev, folders):
        key = (str(root), rev, tuple(folders))
        if key not in cls._loaded:
            cls._loaded[key] = cls(root, rev, folders)
        return cls._loaded[key]

    def under(self, folder):
        prefix = folder.rstrip("/") + "/"
        return [(name, text) for name, text in self.files.items() if name.startswith(prefix)]

    def search(self, folder, item, exclude=()):
        """The nearest LIMIT matches of the item in a folder of this commit, as (rank, name)."""
        key = (folder, item, exclude)
        if key not in self.found:
            words = _words(item)
            found = []
            for name, text in self.under(folder):
                kind = None if exclude and name.startswith(exclude) else _hit(words, name, text)
                if kind is not None:
                    found.append((kind, name))
            self.found[key] = sorted(found)[:LIMIT]
        return self.found[key]

    def recorded(self, record):
        """How many journal events the commit already holds for this record file."""
        if record not in self.events:
            raw = _git(self.root, "show", f"{self.rev}:{record}")
            try:
                self.events[record] = len(json.loads(raw)["events"]) if raw else 0
            except (ValueError, KeyError, TypeError):
                self.events[record] = 0
        return self.events[record]


def survey_misses(root, item, entries, sources, exclude=(), tree=None):
    """Which kinds of existing work (keep, reuse) a survey does not list.

    The survey must name everything the search would find. A folder whose rows already
    reach the search limit is not judged: files added since may have pushed others out."""
    listed = {row["path"] for row in entries if row["path"]}
    missed = set()
    for folder, decision in sources:
        if decision not in {"keep", "reuse"} or decision in missed:
            continue
        if sum(row["source"] == Path(folder).name for row in entries) >= LIMIT:
            continue
        if any(name not in listed for name in matches(root, folder, item, exclude, tree)):
            missed.add(decision)
    return sorted(missed)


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
