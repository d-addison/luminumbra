"""Collect public inputs before issuing a task. Search only project source areas."""

from pathlib import Path
import re
import subprocess

from .addons.launcher import BRANCHES, COMMAND
from .common import digest, fields, identifier, local, note, require, sha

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


def matches(root, folder, item, tree, exclude=()):
    """The nearest LIMIT files of `folder` in the commit `tree` which name the item.

    Which files these are depends on that commit alone, never on the work tree or on later
    commits. Of them only files which can be cited from `root` (public, present, not linked)
    are returned: a file the change has removed cannot be listed."""
    for _, name in tree.search(folder, item, exclude):
        try:
            local(root, name)
        except ValueError:
            continue
        yield name


def _git(root, *args, data=None):
    """Output of a git command, or None when git is missing or the command fails."""
    try:
        with subprocess.Popen(["git", "-C", str(root), *args], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as proc:
            out, _ = proc.communicate(data)
    except OSError:
        return None
    return out if proc.returncode == 0 else None


INTEGRATION = BRANCHES


def repair(item):
    """The command which gives an item a survey base which lands with it."""
    return f"{COMMAND} next {item} --base $(git merge-base HEAD {INTEGRATION[0]})"


def on_integration(root, rev):
    """A commit which a named integration branch holds survives landing; a branch-only one may not."""
    return any(_git(root, "rev-parse", "--verify", "--quiet", f"{ref}^0")
               and _git(root, "merge-base", "--is-ancestor", rev, ref) is not None
               for ref in INTEGRATION)


def has_base(root, rev):
    """Whether this history still holds a recorded survey base."""
    return (isinstance(rev, str) and re.fullmatch("[0-9a-f]{40}|[0-9a-f]{64}", rev) is not None
            and _git(root, "cat-file", "-t", rev) == b"commit\n"
            and _git(root, "merge-base", "--is-ancestor", rev, "HEAD") is not None)


def resolve_base(root, base=None):
    """The commit a new survey is judged against: the given one, else where this work
    branched from the integration branch. There is no fallback: without one, fail."""
    if base is not None:
        rev = _git(root, "rev-parse", "--verify", "--quiet", f"{base}^0")
        require(rev, "unknown comparison base")
        rev = rev.decode().strip()
        require(on_integration(root, rev),
                f"base {rev[:12]} is on no integration branch ({', '.join(INTEGRATION)}) and "
                f"would be lost when this work lands; use the merge-base with {INTEGRATION[0]}")
        return rev
    for ref in INTEGRATION:
        if _git(root, "rev-parse", "--verify", "--quiet", f"{ref}^0"):
            point = _git(root, "merge-base", "HEAD", ref)
            if point:
                return point.decode().strip()
    raise ValueError("no comparison base: name one with --base")


def base_format(rev):
    """A survey base is a full commit id; a name could move."""
    require(isinstance(rev, str) and re.fullmatch("[0-9a-f]{40}|[0-9a-f]{64}", rev),
            "a survey base is a full commit id")
    return rev


def known_base(root, rev):
    """A survey base is a full commit id of this history."""
    base_format(rev)
    require(_git(root, "cat-file", "-t", rev) == b"commit\n"
            and _git(root, "merge-base", "--is-ancestor", rev, "HEAD") is not None,
            "survey base is not a commit of this history")
    return rev


class Tree:
    """The text of the searched source folders at one commit, read once per process."""

    _loaded = {}

    def __init__(self, root, rev, folders, text, binary):
        self.root = root
        self.rev = known_base(root, rev)
        self.files = {}
        self.found = {}
        listing = _git(root, "ls-tree", "-r", "-z", "-l", rev, "--", *folders)
        require(listing is not None, "cannot read the survey base")
        wanted = []
        for row in listing.split(b"\0"):
            if not row:
                continue
            info, _, raw = row.partition(b"\t")
            mode, kind, blob, size = info.decode().split()
            name = raw.decode("utf-8", "surrogateescape")
            if kind != "blob" or mode == "120000" or Path(name).suffix.lower() not in text | binary:
                continue
            self.files[name] = None
            if Path(name).suffix.lower() in text and int(size) <= MAX_TEXT:
                wanted.append((name, blob))
        if wanted:
            out = _git(root, "cat-file", "--batch",
                       data="".join(f"{blob}\n" for _, blob in wanted).encode())
            require(out is not None, "cannot read the survey base")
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
    def at(cls, root, rev, folders, text, binary):
        """`text` and `binary` are the file extensions the project wants searched."""
        key = (str(root), rev, tuple(folders), frozenset(text), frozenset(binary))
        if key not in cls._loaded:
            cls._loaded[key] = cls(root, rev, folders, set(text), set(binary))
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


def survey_misses(root, item, entries, sources, exclude, tree):
    """Which kinds of existing work (keep, reuse) a survey does not list.

    The survey must name everything the search finds in the commit it was made against."""
    listed = {row["path"] for row in entries if row["path"]}
    return sorted({decision for folder, decision in sources if decision in {"keep", "reuse"}
                   and any(name not in listed
                           for name in matches(root, folder, item, tree, exclude))})


def gather(root, item, step, previous, decisions, reviewed, changed, *, tree, sources, exclude):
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
        for name in matches(root, folder, item, tree, exclude):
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
