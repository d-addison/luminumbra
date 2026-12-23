#!/usr/bin/env python3
"""Check first-party GitHub blob/tree links pinned to full commit identities.

Links use github.com/d-addison/luminumbra/blob/<sha>/<path> (or tree).
Absent commits and unavailable trees fail separately from broken paths.
--fetch-missing opts into one blobless depth-one fetch per commit that is absent
or whose root or ancestor trees are unavailable. Requests name commits, never tree
IDs, so remotes that refuse arbitrary object IDs still serve them. Fetching is
deterministic: a pinned commit is reachable from the remote or reported by name.
Fetches go into a temporary repository that probes read as an alternate object
store and that is deleted afterwards, so the checked clone keeps its refs, history,
object store and shallow boundary exactly as they were; a depth-limited fetch into
the clone itself would graft the pinned commit as parentless in a full-history clone.
Commands aimed at that repository drop the caller's repository-selection variables
(GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE, ...), bind GIT_DIR to it explicitly and run
from the checked clone's directory, so relative transport paths (core.sshCommand,
credential helpers, certificate files) resolve as they do in the clone. The clone's
effective transport listing (credentials, proxies, certificates; the selected remote's
proxy and upload-pack renamed to origin's), together with fetch object-integrity policy,
is replayed at command scope. System and global configuration are disabled where Git
supports it. On older Git, an inherited prefix is subtracted from the replay; if
conditional includes change the order, inherited helpers are reset before the full
replay. HTTP headers are replayed at the fetch URL's specificity so inherited URL
matches cannot discard generic authentication headers. First-match proxy settings
that cannot retain their order are refused. Every scope and include is resolved by
Git in the clone, empty resets included, preserving effective transport behaviour.
Config values are never printed. A failed fetch is retried once after a short pause;
if it still fails, the finding carries a short, length-capped tail of Git's error output
with URL credentials, authorization headers and token-like values removed.
Object probes never fetch implicitly, including in partial clones.
Every path handed to Git is a literal pathspec, never a glob or magic pattern.
"""

import argparse
from dataclasses import dataclass, field
import errno
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from urllib.parse import unquote


ROOT = Path(__file__).resolve().parents[2]
MAX_INPUT = 10 * 1024 * 1024
# One retry absorbs a transient transport failure (throttling, a dropped connection).
FETCH_ATTEMPTS = 2
FETCH_RETRY_DELAY = 2.0
# Bounds on the Git error text a finding carries.
FETCH_ERROR_LINES = 2
FETCH_ERROR_CHARACTERS = 300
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
    # Sanitised Git error text of a failed fetch; diagnostic only, not part of identity.
    fetch_error: str = field(default="", compare=False)

    def __str__(self):
        prefix = f"{self.link.file}:{self.link.line}: {self.condition}"
        commit = self.link.commit[:12]
        if self.condition == "UNAVAILABLE-COMMIT":
            if self.fetch_error:
                return (f"{prefix} commit {commit} is absent; fetch failed: {self.fetch_error} "
                        f"(path {self.link.path!r})")
            return (f"{prefix} commit {commit} is absent; fetch history or use --fetch-missing "
                    f"(path {self.link.path!r})")
        if self.condition == "UNAVAILABLE-TREE":
            if self.fetch_error:
                return (f"{prefix} commit {commit} trees are unavailable; fetch failed: {self.fetch_error} "
                        f"(path {self.link.path!r})")
            return (f"{prefix} commit {commit} trees are unavailable; fetch them or use --fetch-missing "
                    f"(path {self.link.path!r})")
        if self.condition == "MALFORMED-LINK":
            return (f"{prefix} a blob link needs a path; use a tree link for the repository root "
                    f"(commit {commit}, path {self.link.path!r})")
        return f"{prefix} commit {commit} has no path {self.link.path!r}"


# Credentials Git might echo: URL userinfo, query strings, authorization header values,
# bearer/basic credentials and GitHub token formats. Redaction runs before truncation.
_URL_USERINFO = re.compile(r"(?i)\b([a-z][a-z0-9+.-]*://)[^\s/'\"]*@")
_URL_QUERY = re.compile(r"(?i)(\b[a-z][a-z0-9+.-]*://[^\s?'\"]*)\?[^\s'\"]*")
_HEADER_VALUE = re.compile(r"(?i)\b((?:proxy-)?authorization|extraheader|cookie)\b\s*[:=].*")
_SCHEME_TOKEN = re.compile(r"(?i)\b(bearer|basic)\s+[^\s'\"]+")
_GITHUB_TOKEN = re.compile(r"\b(?:gh[pousr]_[A-Za-z0-9_]{16,}|github_pat_[A-Za-z0-9_]{16,})")
_CONTROL = re.compile(r"[\x00-\x1f\x7f-\x9f]")


def sanitise_git_error(stderr, returncode=None):
    """A short, single-line, credential-free summary of Git's error output.

    Prefers Git's last fatal/error lines (the trailing advice lines name no cause);
    otherwise the last non-empty lines. Never empty when returncode is given.
    """
    text = stderr.decode("utf-8", errors="replace") if isinstance(stderr, bytes) else (stderr or "")
    lines = [_CONTROL.sub(" ", line).strip() for line in text.splitlines()]
    lines = [line for line in lines if line]
    causes = [line for line in lines if line.lower().startswith(("fatal:", "error:"))]
    selected = (causes or lines)[-FETCH_ERROR_LINES:]
    cleaned = []
    for line in selected:
        line = _URL_USERINFO.sub(r"\1", line)
        line = _URL_QUERY.sub(r"\1?<redacted>", line)
        line = _HEADER_VALUE.sub(r"\1: <redacted>", line)
        line = _SCHEME_TOKEN.sub(r"\1 <redacted>", line)
        line = _GITHUB_TOKEN.sub("<redacted>", line)
        cleaned.append(" ".join(line.split()))
    summary = "; ".join(cleaned)
    if len(summary) > FETCH_ERROR_CHARACTERS:
        summary = summary[:FETCH_ERROR_CHARACTERS - 3].rstrip() + "..."
    if not summary and returncode is not None:
        summary = f"git exited with status {returncode} and no error output"
    return summary


# Variables that Git itself lists as naming a repository's location or contents. If
# Git cannot report them, this fixed list (the set Git documents) is used instead;
# a failed query never means "inherit everything".
LOCAL_ENVIRONMENT_FALLBACK = (
    "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT",
    "GIT_OBJECT_DIRECTORY", "GIT_DIR", "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE", "GIT_GRAFT_FILE",
    "GIT_INDEX_FILE", "GIT_NO_REPLACE_OBJECTS", "GIT_REPLACE_REF_BASE", "GIT_PREFIX",
    "GIT_SHALLOW_FILE", "GIT_COMMON_DIR", "GIT_NAMESPACE", "GIT_QUARANTINE_PATH",
    "GIT_INDEX_VERSION", "GIT_CEILING_DIRECTORIES", "GIT_DISCOVERY_ACROSS_FILESYSTEM",
)
_local_environment = None


def local_environment_names(refresh=False):
    """Names of the environment variables that select or describe a repository."""
    global _local_environment
    if _local_environment is None or refresh:
        names = set(LOCAL_ENVIRONMENT_FALLBACK)
        try:
            reported = subprocess.run(["git", "rev-parse", "--local-env-vars"], capture_output=True,
                                      check=False)
            if reported.returncode == 0:
                names.update(reported.stdout.decode(errors="replace").split())
        except OSError:
            pass
        _local_environment = frozenset(names)
    return _local_environment


def git(root, *arguments, network=False, alternate=None, config=(), scratch=False, cwd=None, input=None):
    """Run Git in root (or in cwd, when given).

    scratch=True is for the temporary store: every repository-selection variable
    of the caller (GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE, GIT_OBJECT_DIRECTORY,
    GIT_COMMON_DIR, config injection, ...) is dropped and GIT_DIR is bound to
    root, so nothing can redirect those commands into the checked clone. System
    and global configuration files are disabled where supported; ScratchStore
    accounts for inherited settings on older Git. cwd is the directory the process
    runs in, which decides how relative configuration paths resolve; it defaults to root.
    """
    environment = dict(os.environ, GIT_NO_LAZY_FETCH="1", GIT_TERMINAL_PROMPT="0")
    # Link paths are names, never patterns: a directory called "*" or ":(top)x" must
    # match only itself. Conflicting caller settings would make Git refuse the command.
    for name in ("GIT_GLOB_PATHSPECS", "GIT_NOGLOB_PATHSPECS", "GIT_ICASE_PATHSPECS"):
        environment.pop(name, None)
    environment["GIT_LITERAL_PATHSPECS"] = "1"
    if scratch:
        for name in local_environment_names():
            environment.pop(name, None)
        for name in [name for name in environment if name.startswith(("GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_"))]:
            del environment[name]
        environment["GIT_DIR"] = str(root)
        environment["GIT_CONFIG_NOSYSTEM"] = "1"
        environment["GIT_CONFIG_GLOBAL"] = os.devnull
        environment["GIT_CONFIG_SYSTEM"] = os.devnull
        # Keep HOME and XDG_CONFIG_HOME for SSH keys, ~ paths and credential stores.
        # Git before 2.32 ignores GIT_CONFIG_GLOBAL; ScratchStore probes the
        # remaining configuration before deciding what the fetch must replay.
    if not network:
        # Older Git ignores GIT_NO_LAZY_FETCH; block transports for probes too.
        environment["GIT_ALLOW_PROTOCOL"] = "none"
    if alternate:
        environment["GIT_ALTERNATE_OBJECT_DIRECTORIES"] = os.pathsep.join(
            filter(None, (environment.get("GIT_ALTERNATE_OBJECT_DIRECTORIES"), alternate)))
    if config:
        count = int(environment.get("GIT_CONFIG_COUNT") or 0)
        for offset, (key, value) in enumerate(config):
            environment[f"GIT_CONFIG_KEY_{count + offset}"] = key
            environment[f"GIT_CONFIG_VALUE_{count + offset}"] = value
        environment["GIT_CONFIG_COUNT"] = str(count + len(config))
    return subprocess.run(["git", *arguments], cwd=cwd or root, env=environment, input=input,
                          capture_output=True, check=False)


class ScratchStore:
    """Temporary bare repository that receives the run's bounded fetches.

    A depth-limited fetch writes a shallow boundary into the repository that
    receives it, which would graft an already-present pinned commit as parentless
    in the checked clone. Fetching here instead leaves the clone untouched;
    probes read this store as an alternate, and close() deletes it.
    """

    # Replay transport and fetch integrity settings from every scope in order.
    # Values travel by environment, not argv.
    TRANSPORT = re.compile(
        r"^(http\.|credential\.|protocol\.|core\.(sshcommand|askpass|gitproxy)$|ssh\.variant$"
        r"|fetch\.fsckobjects$|transfer\.fsckobjects$|fetch\.fsck\.)")
    RESETTABLE = re.compile(r"^(http\.(.*\.)?extraheader|credential\.(.*\.)?helper)$")
    # Per-remote transport settings; they are copied to the scratch repository's origin.
    REMOTE_TRANSPORT = frozenset(("proxy", "proxyauthmethod", "uploadpack"))

    def __init__(self, root, remote):
        self.root = root
        self.remote = remote
        self.path = None
        self.address = None
        # Sanitised Git error text of each commit whose fetch failed.
        self.errors = {}

    @property
    def objects(self):
        return os.path.join(self.path, "objects") if self.path else None

    def _git(self, *arguments, **options):
        # Run from the checked clone so relative paths in its settings keep their meaning.
        # Fetch accounts for any global settings older Git still inherits.
        return git(self.path, *arguments, scratch=True, cwd=self.root, **options)

    def _open(self):
        if self.path:
            return True
        resolved = git(self.root, "ls-remote", "--get-url", self.remote)
        address = resolved.stdout.decode(errors="replace").strip() if resolved.returncode == 0 else self.remote
        candidate = Path(self.root, address)
        if candidate.exists():
            address = str(candidate.resolve())  # a relative path is relative to the clone
        self.address = address
        self.path = tempfile.mkdtemp(prefix="pinned-links-")
        if (self._git("init", "-q", "--bare").returncode != 0
                or self._git("remote", "add", "origin", address).returncode != 0):
            return False
        return True

    @staticmethod
    def _settings(listed):
        """Key/value pairs of one `git config -z --list` result, in order."""
        # Never silently discard an unreadable policy or use a partial listing.
        listed.check_returncode()
        for entry in listed.stdout.split(b"\0"):
            if entry:
                key, separator, value = entry.decode(errors="replace").partition("\n")
                # An entry with no value at all is the boolean true, not the empty string.
                yield key, value if separator else "true"

    def _transport(self, listed, remote):
        """Transport settings of a listing, with remote's per-remote ones renamed to origin's."""
        prefix = f"remote.{remote}."
        for key, value in self._settings(listed):
            if self.TRANSPORT.match(key):
                yield key, value
            elif key.startswith(prefix) and key[len(prefix):].lower() in self.REMOTE_TRANSPORT:
                yield "remote.origin." + key[len(prefix):], value

    def _transport_config(self):
        """The clone's full ordered transport listing, for replay at command scope.

        The clone's effective configuration (every scope, conditional includes and
        worktree configuration resolved by Git itself, no scope reporting needed)
        includes empty resets. Probe the scratch listing because Git before 2.32
        ignores GIT_CONFIG_GLOBAL. An exact inherited prefix can stay in place.
        Otherwise reset inherited multivalued headers/helpers before replay,
        normalize HTTP headers at the fetch URL, and refuse first-match proxy
        reordering, so conditional includes cannot change transport behaviour.
        """
        wanted = list(self._transport(git(self.root, "config", "-z", "--list"), self.remote))
        inherited = list(self._transport(self._git("config", "-z", "--list"), "origin"))
        if wanted[:len(inherited)] == inherited:
            return wanted[len(inherited):]
        wanted_keys = {key for key, _ in wanted}
        if any(key not in wanted_keys and not self.RESETTABLE.fullmatch(key) for key, _ in inherited):
            # A scratch-only conditional scalar cannot be unset at command scope.
            raise OSError("scratch fetch inherits a transport setting absent from the clone; "
                          "cannot safely replay configuration")
        inherited_proxies = [pair for pair in inherited if pair[0] == "core.gitproxy"]
        wanted_proxies = [pair for pair in wanted if pair[0] == "core.gitproxy"]
        if wanted_proxies[:len(inherited_proxies)] != inherited_proxies:
            # Unlike scalar settings, core.gitProxy uses the first matching value.
            # Neither an empty reset nor appending the clone's list can undo it.
            raise OSError("scratch fetch changes first-match proxy order; cannot safely replay configuration")
        # Only the inherited keys need clearing. Preserve first-seen order and
        # intentional repetitions in wanted; never deduplicate entries by value.
        resets = dict.fromkeys(key for key, _ in inherited if self.RESETTABLE.fullmatch(key))
        replay = [(key, "") for key in resets] + wanted
        if self.address and self.address.lower().startswith(("https://", "http://")):
            headers = self._http_headers(wanted)
            # The full fetch URL is at least as specific as every matching inherited
            # key. Reset and replay there, preserving generic headers and empty resets.
            key = f"http.{self.address}.extraheader"
            replay.extend([(key, "")] + [(key, value) for value in headers])
        return replay

    def _http_headers(self, settings):
        """HTTP's ordered header callbacks, using Git itself for URL matching.

        HTTP keeps headers already collected when a more specific key matches,
        and ignores less specific keys afterwards. A pairwise URL-match query
        selects each callback without reimplementing Git's normalization, wildcard
        hosts, ports, paths or user matching. Each query contains at most two keys
        and fixed marker values; authentication values never enter its input.
        """
        best = None
        headers = []

        def entry(key, marker):
            if key == "http.extraheader":
                section = "http"
            else:
                scope = key[len("http."):-len(".extraheader")]
                scope = scope.replace("\\", "\\\\").replace('"', '\\"')
                section = f'http "{scope}"'
            return f"[{section}]\nextraheader = {marker}\n"

        for key, value in settings:
            if key != "http.extraheader" and not (key.startswith("http.") and key.endswith(".extraheader")):
                continue
            probe = (entry(best, "previous") if best else "") + entry(key, "current")
            reply = self._git("config", "--file=-", "--get-urlmatch", "http.extraheader", self.address,
                              input=probe.encode("utf-8"))
            if reply.returncode == 1 and not reply.stdout and best is None and key != "http.extraheader":
                continue  # Neither key matches this URL.
            if reply.returncode != 0:
                raise OSError("cannot safely replay configuration: HTTP URL match failed")
            selected = reply.stdout.splitlines()  # Native Git may write CRLF to a text pipe.
            if selected == [b"current"]:
                best = key
                headers.append(value)
            elif selected != [b"previous"]:
                raise OSError("cannot safely replay configuration: incomplete HTTP URL match")
        return headers

    def fetch(self, commit):
        """Fetch one commit and its trees; True only when Git reports success.

        A failed attempt is retried once after FETCH_RETRY_DELAY seconds; when every
        attempt fails, errors[commit] holds the sanitised tail of Git's last error.
        """
        self.errors.pop(commit, None)
        if not self._open():
            self.errors[commit] = "cannot prepare the temporary fetch repository"
            return False
        config = self._transport_config()
        for attempt in range(FETCH_ATTEMPTS):
            if attempt:
                time.sleep(FETCH_RETRY_DELAY)
            fetched = self._git("fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", commit,
                                network=True, config=config)
            if fetched.returncode == 0:
                return True
        self.errors[commit] = sanitise_git_error(fetched.stderr, fetched.returncode)
        return False

    def close(self):
        if self.path:
            def writable(function, path, _):
                os.chmod(path, stat.S_IWUSR | stat.S_IRUSR | stat.S_IXUSR)
                function(path)
            shutil.rmtree(self.path, onerror=writable)
            self.path = None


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
        if error.errno == errno.EINVAL:
            # Final links are excluded, even when Windows reports a loop as
            # EINVAL. Never turn an ordinary or unidentifiable file into absence.
            try:
                if stat.S_ISLNK(os.lstat(path).st_mode):
                    return None
            except OSError:
                pass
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
    store = ScratchStore(root, remote)
    try:
        return _check_links(root, links, fetch_missing, store)
    finally:
        store.close()


def _check_links(root, links, fetch_missing, store):
    available = {}
    exists = {}
    tree_fetches = {}
    findings = []

    def probe_git(*arguments):
        return git(root, *arguments, alternate=store.objects)

    def present(object_name):
        return probe_git("cat-file", "-e", object_name).returncode == 0

    def path_exists(link):
        object_name = f"{link.commit}:{link.path}"
        if present(object_name):
            return True
        # Blobless fetches omit contents; resolving a tree entry needs no blob.
        return probe_git("rev-parse", "--verify", object_name).returncode == 0

    def probe(link):
        """Classify a link as ok, broken or missing (trees to fetch).

        Walks the root tree and each directory above the final path component, so
        a partial clone that lacks any of those trees is "missing", never broken.
        """
        if link.path and path_exists(link):
            return "ok"
        if probe_git("ls-tree", "-z", "--full-tree", "--name-only", link.commit).returncode != 0:
            return "missing"
        if not link.path:
            return "ok"
        parts = [part for part in link.path.split("/") if part]
        directories = parts if link.path.endswith("/") else parts[:-1]
        for count in range(1, len(directories) + 1):
            prefix = "/".join(directories[:count])
            entry = probe_git("ls-tree", "-z", "--full-tree", link.commit, "--", prefix)
            fields = entry.stdout.split(b"\t", 1)[0].split()
            if entry.returncode != 0 or len(fields) != 3 or fields[1] != b"tree":
                return "broken"
            if not present(fields[2].decode("ascii")):
                return "missing"
        return "broken"

    def fetch_trees(commit):
        """Fetch one commit's trees once; True only when Git reports success."""
        if commit not in tree_fetches:
            # The scratch repository has no copy of the commit, so the remote sends its trees.
            # Asking for the commit (not a tree ID) works on remotes that refuse arbitrary object IDs.
            tree_fetches[commit] = store.fetch(commit)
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
            # ^0 peels to a commit without braces that MSYS2 can expand in argv.
            present_commit = present(link.commit + "^0")
            if not present_commit and fetch_missing:
                fetched = store.fetch(link.commit)
                present_commit = fetched and present(link.commit + "^0")
                # The fetch sent this commit's trees; repeating it would ask for the same thing.
                tree_fetches[link.commit] = present_commit
            available[link.commit] = present_commit
        if not available[link.commit]:
            findings.append(Finding(link, "UNAVAILABLE-COMMIT", store.errors.get(link.commit, "")))
            continue
        pair = (link.commit, link.path)
        if pair not in exists:
            exists[pair] = resolve(link)
        if exists[pair] == "broken":
            findings.append(Finding(link, "BROKEN-PIN"))
        elif exists[pair] != "ok":
            findings.append(Finding(link, "UNAVAILABLE-TREE", store.errors.get(link.commit, "")))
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
