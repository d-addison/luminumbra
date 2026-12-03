#!/usr/bin/env python3
"""Check first-party GitHub blob/tree links pinned to full commit identities.

Links use github.com/d-addison/luminumbra/blob/<sha>/<path> (or tree).
Absent commits and unavailable trees fail separately from broken paths.
--fetch-missing opts into one blobless depth-one fetch per absent commit and
one blobless root-tree fetch per commit with unavailable trees. Fetching is
deterministic: a pinned commit is reachable from the remote or reported by name.
It is opt-in because it writes to the clone's object store; CI workspaces are throwaway.
Object probes never fetch implicitly, including in partial clones.
"""

import argparse
from dataclasses import dataclass
import errno
import os
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
import sys
from urllib.parse import unquote


ROOT = Path(__file__).resolve().parents[2]
MAX_INPUT = 10 * 1024 * 1024
EXCLUDED = ("vendor/", "src/luminumbra_client/ui/gl3/", "test/support/net_sockets/steam/")
EXCLUDED_PARTS = {"third_party", "_deps", "__pycache__"}
LINK = re.compile(
    r"(?<![\w.@/\-])(?:https?://)?(?i:github\.com/d-addison/luminumbra)/"
    r"(?P<kind>blob|tree)/(?P<commit>[0-9a-f]{40})(?![0-9A-Za-z])"
    r"(?:/(?P<path>[^\s)\]>\"'`#?]*))?"
)


@dataclass(frozen=True)
class SourceLink:
    file: str
    line: int
    commit: str
    path: str
    kind: str = "blob"


@dataclass(frozen=True)
class Finding:
    link: SourceLink
    condition: str

    def __str__(self):
        prefix = f"{self.link.file}:{self.link.line}: {self.condition}"
        commit = self.link.commit[:12]
        if self.condition == "UNAVAILABLE-COMMIT":
            return (f"{prefix} commit {commit} is absent; fetch history or use --fetch-missing "
                    f"(path {self.link.path!r})")
        if self.condition == "UNAVAILABLE-TREE":
            return (f"{prefix} commit {commit} trees are unavailable; fetch them or use --fetch-missing "
                    f"(path {self.link.path!r})")
        if self.condition == "MALFORMED-LINK":
            return (f"{prefix} a blob link needs a path; use a tree link for the repository root "
                    f"(commit {commit}, path {self.link.path!r})")
        return f"{prefix} commit {commit} has no path {self.link.path!r}"


def git(root, *arguments, network=False):
    environment = dict(os.environ, GIT_NO_LAZY_FETCH="1", GIT_TERMINAL_PROMPT="0")
    if not network:
        # Older Git ignores GIT_NO_LAZY_FETCH; block transports for probes too.
        environment["GIT_ALLOW_PROTOCOL"] = "none"
    return subprocess.run(["git", *arguments], cwd=root, env=environment,
                          capture_output=True, check=False)


def read_text(path):
    """Read at most 10 MiB from one regular-file descriptor; ignore binary files."""
    try:
        descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0)
                             | getattr(os, "O_NOFOLLOW", 0))
    except FileNotFoundError:
        return None
    except OSError as error:
        if error.errno == errno.ELOOP:
            return None
        raise
    with os.fdopen(descriptor, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_INPUT:
            return None
        # The extra byte detects growth after fstat without unbounded reads.
        data = stream.read(MAX_INPUT + 1)
    if len(data) > MAX_INPUT or b"\0" in data[:8000]:
        return None
    return data.decode("utf-8", errors="replace")


def scan(root):
    """Return every matching occurrence in git-listed first-party working files."""
    listed = git(root, "ls-files", "-z", "-s")
    listed.check_returncode()
    paths = set()
    for record in listed.stdout.split(b"\0"):
        if not record:
            continue
        metadata, raw_path = record.split(b"\t", 1)
        if metadata.split()[0] in (b"120000", b"160000"):
            continue
        path = os.fsdecode(raw_path)
        if path.startswith(EXCLUDED) or EXCLUDED_PARTS.intersection(PurePosixPath(path).parts):
            continue
        paths.add(path)
    links = []
    # Discovery is bounded by the index; each file is capped by MAX_INPUT.
    for path in sorted(paths):
        content = read_text(root / path)
        if content is None:
            continue
        line = 1
        last = 0
        for match in LINK.finditer(content):
            line += content.count("\n", last, match.start())
            last = match.start()
            historical = unquote((match["path"] or "").rstrip(".,;:"))
            links.append(SourceLink(path, line, match["commit"], historical, match["kind"]))
        # The last regex match also retains the file during the next bounded read.
        content = match = None
    return links


def check_links(root, links, fetch_missing=False, remote="origin"):
    available = {}
    exists = {}
    trees = {}
    findings = []

    def path_exists(link):
        object_name = f"{link.commit}:{link.path}"
        if git(root, "cat-file", "-e", object_name).returncode == 0:
            return True
        # Blobless fetches omit contents; resolving a tree entry needs no blob.
        return git(root, "rev-parse", "--verify", object_name).returncode == 0

    # Cache probes per commit/pair; only a tree fetch requires rechecking paths.
    for link in links:
        if not link.path and link.kind == "blob":
            findings.append(Finding(link, "MALFORMED-LINK"))
            continue
        if "\0" in link.path:
            findings.append(Finding(link, "BROKEN-PIN"))
            continue
        if link.commit not in available:
            present = git(root, "cat-file", "-e", link.commit + "^{commit}").returncode == 0
            if not present and fetch_missing:
                fetched = git(root, "fetch", "--no-tags", "--depth=1", "--filter=blob:none", remote, link.commit,
                              network=True)
                present = git(root, "cat-file", "-e", link.commit + "^{commit}").returncode == 0
                present = present and fetched.returncode == 0
            available[link.commit] = present
        if not available[link.commit]:
            findings.append(Finding(link, "UNAVAILABLE-COMMIT"))
            continue
        if not link.path:
            continue
        pair = (link.commit, link.path)
        if pair not in exists:
            exists[pair] = path_exists(link)
        if not exists[pair]:
            if link.commit not in trees:
                readable = git(root, "ls-tree", "-z", "--name-only", link.commit).returncode == 0
                if not readable and fetch_missing:
                    # Revision peeling can load the missing tree on older Git.
                    tree = git(root, "log", "-1", "--format=%T", "--no-walk", "--no-show-signature",
                               "--no-notes", "--no-patch", link.commit, "--")
                    if tree.returncode == 0 and re.fullmatch(rb"[0-9a-f]{40}", tree.stdout.strip()):
                        fetched = git(root, "fetch", "--no-tags", "--filter=blob:none", remote,
                                      tree.stdout.decode("ascii").strip(), network=True)
                        readable = git(root, "ls-tree", "-z", "--name-only", link.commit).returncode == 0
                        readable = readable and fetched.returncode == 0
                        if readable:
                            exists[pair] = path_exists(link)
                trees[link.commit] = readable
            if not exists[pair]:
                condition = "BROKEN-PIN" if trees[link.commit] else "UNAVAILABLE-TREE"
                findings.append(Finding(link, condition))
    return sorted(findings, key=lambda finding: (finding.link.file, finding.link.line))


def check(root, fetch_missing=False, remote="origin"):
    return check_links(root, scan(root), fetch_missing, remote)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--fetch-missing", action="store_true")
    parser.add_argument("--remote", default="origin")
    args = parser.parse_args(argv)
    try:
        links = scan(args.root)
        findings = check_links(args.root, links, args.fetch_missing, args.remote)
    except (OSError, subprocess.CalledProcessError) as error:
        print(f"pinned source links: {error}", file=sys.stderr)
        return 1
    for finding in findings:
        print(finding)
    unavailable = sum(finding.condition in ("UNAVAILABLE-COMMIT", "UNAVAILABLE-TREE") for finding in findings)
    broken = len(findings) - unavailable
    print(f"pinned source links: {len(links)} checked, {broken} broken, {unavailable} unavailable")
    return 1 if broken else 2 if unavailable else 0


if __name__ == "__main__":
    sys.exit(main())
