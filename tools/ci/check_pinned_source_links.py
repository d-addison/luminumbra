#!/usr/bin/env python3
"""Check first-party GitHub blob/tree links pinned to full commit identities.

Links use github.com/d-addison/luminumbra/blob/<sha>/<path> (or tree).
Absent commits and unavailable trees fail separately from broken paths.
--fetch-missing opts into one blobless depth-one fetch per absent commit and
one blobless depth-one commit fetch, without negotiation, per commit whose root
or ancestor trees are unavailable. Requests name commits, never tree IDs, so
remotes that refuse arbitrary object IDs still serve them. Fetching is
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
    tree_fetches = {}
    findings = []

    def present(object_name):
        return git(root, "cat-file", "-e", object_name).returncode == 0

    def path_exists(link):
        object_name = f"{link.commit}:{link.path}"
        if present(object_name):
            return True
        # Blobless fetches omit contents; resolving a tree entry needs no blob.
        return git(root, "rev-parse", "--verify", object_name).returncode == 0

    def probe(link):
        """Classify a link as ok, broken or missing (trees to fetch).

        Walks the root tree and each directory above the final path component, so
        a partial clone that lacks any of those trees is "missing", never broken.
        """
        if link.path and path_exists(link):
            return "ok"
        if git(root, "ls-tree", "-z", "--full-tree", "--name-only", link.commit).returncode != 0:
            return "missing"
        if not link.path:
            return "ok"
        parts = [part for part in link.path.split("/") if part]
        directories = parts if link.path.endswith("/") else parts[:-1]
        for count in range(1, len(directories) + 1):
            prefix = "/".join(directories[:count])
            entry = git(root, "ls-tree", "-z", "--full-tree", link.commit, "--", prefix)
            fields = entry.stdout.split(b"\t", 1)[0].split()
            if entry.returncode != 0 or len(fields) != 3 or fields[1] != b"tree":
                return "broken"
            if not present(fields[2].decode("ascii")):
                return "missing"
        return "broken"

    def fetch_trees(commit):
        """Fetch one commit's trees once; True only when Git reports success."""
        if commit not in tree_fetches:
            # A commit already present locally is a negotiated "have", so a plain fetch of it
            # sends nothing. Skipping negotiation makes the remote send its trees, and asking
            # for the commit (not a tree ID) works on remotes that refuse arbitrary object IDs.
            fetched = git(root, "-c", "fetch.negotiationAlgorithm=noop", "fetch", "--no-tags",
                          "--depth=1", "--filter=blob:none", remote, commit, network=True)
            tree_fetches[commit] = fetched.returncode == 0
        return tree_fetches[commit]

    def resolve(link):
        status = probe(link)
        if status == "missing" and fetch_missing and fetch_trees(link.commit):
            status = probe(link)
        return status

    # Cache probes per commit/pair; one tree fetch per commit serves every path.
    for link in links:
        if not link.path and link.kind == "blob":
            findings.append(Finding(link, "MALFORMED-LINK"))
            continue
        if "\0" in link.path:
            findings.append(Finding(link, "BROKEN-PIN"))
            continue
        if link.commit not in available:
            present_commit = present(link.commit + "^{commit}")
            if not present_commit and fetch_missing:
                fetched = git(root, "fetch", "--no-tags", "--depth=1", "--filter=blob:none", remote, link.commit,
                              network=True)
                present_commit = present(link.commit + "^{commit}")
                present_commit = present_commit and fetched.returncode == 0
                # The fetch sent this commit's trees; repeating it would ask for the same thing.
                tree_fetches[link.commit] = present_commit
            available[link.commit] = present_commit
        if not available[link.commit]:
            findings.append(Finding(link, "UNAVAILABLE-COMMIT"))
            continue
        pair = (link.commit, link.path)
        if pair not in exists:
            exists[pair] = resolve(link)
        if exists[pair] == "broken":
            findings.append(Finding(link, "BROKEN-PIN"))
        elif exists[pair] != "ok":
            findings.append(Finding(link, "UNAVAILABLE-TREE"))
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
