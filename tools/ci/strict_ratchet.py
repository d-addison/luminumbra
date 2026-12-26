#!/usr/bin/env python3
"""Ratchet strict compiler diagnostics in the client libraries.

The first-party warning policy that CMake applies to a target (-Wall -Wextra
-Wpedantic, fatal under CI) deliberately leaves the client libraries and their
rendering tests out, and it never enables -Wshadow, -Wconversion or
-Wsign-conversion. This checker compiles the changed client translation units,
and every unit that includes a changed header, with a strict flag set under
-fsyntax-only, and fails when a unit reports a diagnostic that
tools/ci/strict_diagnostics_baseline.json does not allow.

Baseline entries are keyed by translation unit, compiler family, the file the
diagnostic points at and the warning option, with a count. Line numbers are not
part of the key, so unrelated edits do not churn the baseline. A count above the
baseline is a new diagnostic. A count below it is a fixed entry: it fails too,
until `--shrink-only` removes it, so a fix cannot silently regress later.
`--shrink-only` never adds an entry and never raises a count; `--seed` only
creates a baseline that does not exist yet.

Only C++ sources, headers and header templates (`Name.h.in`, which configure
turns into a generated header) are selected, through tools/ci/changed_tus.py's
dependency scan; other changed paths cannot introduce a diagnostic. Each
compiler's own compile database is scanned, so a consumer that only one compiler
builds is kept. Each build's generated header and template must match the hashes
recorded by configure. Only that exact header path is attributed to the template.
Local runs include staged, unstaged and untracked changes; --committed-only
restricts the diff to commits, as CI does on a clean checkout.

A header selection that the configure provenance cannot prove falls back, in
changed_tus.select, to every unit. The ratchet does not follow that fallback: it
analyzes the units whose dependency scan includes a changed input, which is what
it documents. In CI --shard-output emits an Actions matrix for oversized
selections. With --all it always emits the complete GCC and Clang matrix.
Each --shard worker analyzes its entire list in one compiler's
database. No deferral record excuses pairs in this mode. Without a matrix,
above --max-pairs the local ratchet samples up to --max-pairs in path
then compiler order, sized to the time left after selection. A clean sample
still exits 4 (deferred) without an applicable override.

Local reviews use tools/ci/strict_ratchet_deferrals/<slug>.json. The ratchet
validates all records, including the legacy single file, but only uses those
added or modified in the selected diff. An exact schema 1 SHA-256 fingerprint
accepts a deferral after the full bounded sample passes. Otherwise, for
oversized selections the ratchet skips the union of schema 2 reviewed
"compiler path" pairs, ignores entries outside the selection and applies
the same limit and time budget to the remaining pairs. Violations in
analyzed pairs still fail.
Use --write-reviewed-override PATH --reason TEXT with --max-pairs covering
the full diff or with --all to write schema 2 only after a clean full run.

A schema 1 record pins one of two fingerprints. "selection" is the SHA-256 of
the sorted "compiler path" pair list together with the paths and content digests
of changed sources, headers, templates and configure inputs. Refresh older
pair-only records for review. "full_tree_inputs" applies only to a
full-tree selection: every in-scope pair is selected (in CI, apart from units the
base branch added since the diff tip). It is the SHA-256 of the changed sources, headers,
header templates and CMake/configure inputs (CMakeLists.txt, CMakePresets.json,
*.cmake, cmake/) that drive selection, each with a digest of this diff's own
added and removed lines for that path (line numbers and context excluded). A
devel landing that adds or renames a unit leaves it valid. Changing the diff's own
edits to those inputs invalidates it. A full-tree selection with no such input
has no "full_tree_inputs" fingerprint.

In a committed-only run of a merge whose first parent is the diff base (the CI
pull-request merge and a devel push of one merge), a "selection" record that no
longer matches is still accepted, with a warning that prints the replacement,
when it matches the selection at the second parent: the pairs of units the base
side added are dropped and pairs of up to four units it removed may be restored.
--refresh-deferral PATH rewrites an existing schema 1 record in place without
compiling. It keeps the reason and pins "full_tree_inputs" for a full-tree
selection with inputs, otherwise "selection".

Committed-only release promotions whose content matches reachable devel history
(except VERSION and release-gate records) reuse that ratchet and report
"promotion: units already ratcheted on devel". Other events retain the pair cap.

Exit status: 0 passed (or a deferral accepted by the committed override), 1 ratchet
violation, 2 error, 3 time budget exhausted, 4 selection deferred,
5 insufficient time for even one bounded sample pair after selection.
"""

from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
_SPEC = importlib.util.spec_from_file_location("_strict_ratchet_changed_tus", ROOT / "tools/ci/changed_tus.py")
CT = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(CT)

BASELINE = "tools/ci/strict_diagnostics_baseline.json"
SCHEMA = 1
# Translation units the ratchet covers: the client library and the client-linked
# tests. Server, common and simulation units keep the CMake first-party policy.
SCOPE_PREFIXES = ("src/luminumbra_client/", "test/audio/", "test/client/", "test/performance/",
                  "test/rendering/", "test/ui/")
# Diagnostics are attributed to the file they point at, but only first-party
# files count: third-party headers are not ours to fix.
OWNED_TOP_LEVELS = ("src", "include", "test", "tools")
# Header templates configure turns into generated headers (EngineVersion.h.in).
TEMPLATE_SUFFIX = ".in"
TEMPLATE_SKIPPED_DIRECTORIES = frozenset({".git", "node_modules", "third_party", "vendor"})
COMPILERS = ("gcc", "clang")
DEFAULT_BUDGET_SECONDS = 900
DEFAULT_MAX_PAIRS = 40
# A pair costs about 12 CPU-seconds. Allow 25% headroom for variation and
# count only whole parallel batches. The shared deadline still bounds every tool.
SAMPLE_BATCH_SECONDS = 15
DEFERRAL_DIR = "tools/ci/strict_ratchet_deferrals"
DEFERRAL_OVERRIDE = "tools/ci/strict_ratchet_deferral.json"  # Legacy single-file reviews.
# Changed paths outside C++ that feed configure and so the compile databases.
CONFIGURE_NAMES = frozenset({"CMakeLists.txt", "CMakePresets.json"})
CONFIGURE_SUFFIX = ".cmake"
CONFIGURE_TOP_LEVEL = "cmake"
FULL_TREE_INPUTS_VERSION = "strict-ratchet full-tree inputs v1"
# Pairs of units the base side removed that a stale selection record may restore.
STALE_REMOVED_UNIT_LIMIT = 4
SHA256 = re.compile(r"[0-9a-f]{64}")
JOB_TIMEOUT_SECONDS = CT.CI_JOB_TIMEOUT_SECONDS
JOB_RESERVE_SECONDS = CT.CI_JOB_RESERVE_SECONDS
EXIT_VIOLATION, EXIT_ERROR, EXIT_BUDGET, EXIT_DEFERRED, EXIT_NO_SAMPLE = 1, 2, 3, 4, 5

COMMON_FLAGS = ("-Wall", "-Wextra", "-Wpedantic", "-Wunused", "-Wmissing-field-initializers",
                "-Wshadow", "-Wconversion", "-Wsign-conversion")
# GCC has no -Wshorten-64-to-32; Clang already enables it through -Wconversion,
# and naming it keeps the intent explicit.
COMPILER_FLAGS = {"gcc": (), "clang": ("-Wshorten-64-to-32",)}
OUTPUT_FLAGS = ("-fsyntax-only", "-fdiagnostics-color=never", "-fdiagnostics-show-option",
                "-fmessage-length=0")
CARET_FLAGS = {"gcc": "-fno-diagnostics-show-caret", "clang": "-fno-caret-diagnostics"}
DIAGNOSTIC = re.compile(r"^(?P<file>.+?):(?P<line>[1-9][0-9]*):(?P<column>[1-9][0-9]*): "
                        r"(?P<severity>warning|error|fatal error): (?P<message>.*?)"
                        r"(?: \[-W(?P<option>[A-Za-z0-9_+.=-]+(?:,-W[A-Za-z0-9_+.=-]+)*)\])?$")


class Budget(CT.CiBudget):
    """The shared bounded runner, logging under this tool's name."""

    def log(self, message: str) -> None:
        print(f"strict ratchet: {message}", file=sys.stderr, flush=True)


class RatchetError(ValueError):
    """Unreadable input, an invalid baseline or a failed compile."""


Key = tuple[str, str, str, str]  # translation unit, compiler, diagnostic file, option


def in_scope(relative: str) -> bool:
    return relative.endswith(tuple(CT.SOURCE_SUFFIXES)) and relative.startswith(SCOPE_PREFIXES)


def strict_flags(compiler: str) -> list[str]:
    """The ordered strict set; -Wno-error keeps diagnostics countable, not fatal."""
    return [*COMMON_FLAGS, *COMPILER_FLAGS[compiler], "-Wno-error", *OUTPUT_FLAGS, CARET_FLAGS[compiler]]


def strict_command(entry: dict, compiler: str) -> list[str]:
    command = CT.replay_arguments(entry)
    if "-w" in command or "-Wno-everything" in command:
        raise RatchetError(f"{entry['file']}: a warning-disabled command cannot be ratcheted")
    return command + strict_flags(compiler)


Templates = dict[Path, str]  # absolute generated header path -> checkout-relative template


def template_output_name(name: str) -> str | None:
    """The generated header a header template configures into, else None."""
    stem = name[:-len(TEMPLATE_SUFFIX)]
    if name.lower().endswith(TEMPLATE_SUFFIX) and Path(stem).suffix.lower() in CT.HEADER_SUFFIXES:
        return stem
    return None


def generated_header(build: Path, relative: Path) -> Path:
    """configure_file mirrors the path below src/ in this compiler's generated/ tree."""
    return build / "generated" / Path(*relative.parts[1:]).with_suffix("")


def find_templates(root: Path, build: Path) -> Templates:
    """Verify both sides of configure_file before scanning or replaying compile commands."""
    found: Templates = {}
    for top in OWNED_TOP_LEVELS:
        for directory, children, files in os.walk(root / top):
            children[:] = sorted(c for c in children if c not in TEMPLATE_SKIPPED_DIRECTORIES)
            for name in sorted(files):
                if not template_output_name(name):
                    continue
                template = Path(directory) / name
                relative = template.relative_to(root)
                header = generated_header(build, relative)
                stamp = header.with_name(header.name + ".sha256")
                if (not header.is_file() or not stamp.is_file()
                        or stamp.read_text(encoding="ascii").splitlines() != [
                            hashlib.sha256(path.read_bytes()).hexdigest() for path in (template, header)]):
                    command = shlex.join(["cmake", "-S", str(root), "-B", str(build)])
                    raise RatchetError(f"stale generated header for {relative.as_posix()}, run {command}")
                found[header] = relative.as_posix()
    return found


def owned_path(root: Path, directory: Path, name: str, templates: Templates | None = None) -> str | None:
    """Return the checkout-relative path of an owned diagnostic file, else None.

    A diagnostic in a generated header is attributed to its first-party template,
    so a change to the template is judged by the warnings it causes.
    """
    path = Path(os.path.normpath(os.path.join(directory, name)))
    try:
        relative = path.relative_to(root)
    except ValueError:
        relative = None
    if relative is not None and relative.parts[0] in OWNED_TOP_LEVELS:
        return relative.as_posix()
    return templates.get(path) if templates else None


def parse_diagnostics(root: Path, directory: Path, output: str,
                      templates: Templates | None = None) -> tuple[Counter, int, list[str]]:
    """Return (count per (file, option), ignored third-party count, hard errors).

    Positions are deduplicated, so a header diagnostic reported once per
    instantiation of the same line counts once. Notes never count.
    """
    seen, ignored, errors = set(), 0, []
    for line in output.splitlines():
        match = DIAGNOSTIC.fullmatch(line)
        if not match:
            continue
        option = match["option"]
        # An error without a warning option is a real compile failure. One with an
        # option is a warning promoted by a -Werror in the database command.
        if match["severity"] == "fatal error" or (match["severity"] == "error" and not option):
            errors.append(line)
            continue
        # Clang spells promotion `[-Werror,-Wname]`, GCC `[-Werror=name]`. The last
        # listed option names the warning; drop its -W prefix to match baseline keys.
        option = (option or "unspecified").split(",")[-1].removeprefix("-W").removeprefix("error=")
        path = owned_path(root, directory, match["file"], templates)
        if path is None:
            ignored += 1
            continue
        seen.add((path, int(match["line"]), int(match["column"]), option))
    return Counter((path, option) for path, _, _, option in seen), ignored, errors


def analyze_entry(root: Path, entry: dict, compiler: str,
                  templates: Templates | None = None) -> tuple[Counter, int]:
    """Compile one translation unit and return its diagnostics keyed like the baseline."""
    relative = entry["file"].relative_to(root).as_posix()
    result = CT.execute(strict_command(entry, compiler), entry["directory"], check=False)
    counts, ignored, errors = parse_diagnostics(root, entry["directory"], result.stdout + "\n" + result.stderr,
                                                templates)
    if errors or result.returncode:
        detail = "\n".join(errors[:5]) or (result.stderr.strip().splitlines() or ["no output"])[-1]
        raise RatchetError(f"{compiler} could not compile {relative} (exit {result.returncode}): {detail}")
    return Counter({(relative, compiler, path, option): count for (path, option), count in counts.items()}), ignored


def to_entries(allowed: Counter) -> list[dict]:
    return [{"tu": tu, "compiler": compiler, "file": path, "option": option, "count": count}
            for (tu, compiler, path, option), count in sorted(allowed.items())]


def serialize(allowed: Counter) -> str:
    return json.dumps({"schema": SCHEMA, "entries": to_entries(allowed)}, indent=2) + "\n"


def parse_baseline(text: str) -> Counter:
    data = json.loads(text)
    if (not isinstance(data, dict) or set(data) != {"schema", "entries"}
            or type(data["schema"]) is not int or data["schema"] != SCHEMA
            or not isinstance(data["entries"], list)):
        raise RatchetError("invalid baseline schema")
    result = Counter()
    for item in data["entries"]:
        if (not isinstance(item, dict) or set(item) != {"tu", "compiler", "file", "option", "count"}
                or not all(isinstance(item[key], str) and item[key]
                           for key in ("tu", "compiler", "file", "option"))
                or type(item["count"]) is not int or item["count"] <= 0
                or item["compiler"] not in COMPILERS or not in_scope(item["tu"])):
            raise RatchetError(f"invalid baseline entry: {item!r}")
        key = (item["tu"], item["compiler"], item["file"], item["option"])
        if key in result:
            raise RatchetError(f"duplicate baseline entry: {item!r}")
        result[key] = item["count"]
    if to_entries(result) != data["entries"]:
        raise RatchetError("baseline entries must be sorted by tu, compiler, file and option")
    return result


def load_baseline(root: Path, relative: str) -> Counter:
    path = root / relative
    if not path.is_file():
        raise RatchetError(f"missing baseline {relative}")
    return parse_baseline(path.read_text(encoding="utf-8"))


def target_baseline(root: Path, ref: str, relative: str) -> Counter | None:
    """Return the baseline committed at ref, or None when ref predates it."""
    # ^0 peels to a commit without braces that MSYS2 can expand in argv.
    resolved = subprocess.run(["git", "rev-parse", "--verify", "--quiet", ref + "^0"],
                              cwd=root, capture_output=True, text=True, check=False)
    if resolved.returncode != 0:
        raise RatchetError(f"unknown target revision: {ref}")
    commit = resolved.stdout.strip()
    entry = subprocess.run(["git", "ls-tree", "-z", commit, "--", relative],
                           cwd=root, capture_output=True, check=False)
    if entry.returncode != 0:
        raise RatchetError(f"cannot locate target baseline {ref}:{relative}")
    if not entry.stdout:
        return None  # Seeding: the target has no baseline yet.
    shown = subprocess.run(["git", "show", f"{commit}:{relative}"], cwd=root, capture_output=True, check=False)
    if shown.returncode != 0:
        raise RatchetError(f"cannot read target baseline {ref}:{relative}")
    try:
        return parse_baseline(shown.stdout.decode("utf-8"))
    except ValueError as error:
        raise RatchetError(f"invalid target baseline {ref}:{relative}: {error}") from error


def growth(allowed: Counter, target: Counter | None) -> list[str]:
    """Entries or counts the baseline gained over the target: the file may only shrink."""
    if target is None:
        return []
    return [f"baseline grew {tu} [{compiler}] {path} -W{option} (+{count}); fix the diagnostic instead"
            for (tu, compiler, path, option), count in sorted((allowed - target).items())]


def compare(observed: Counter, allowed: Counter, analyzed: set[tuple[str, str]], root: Path) -> list[str]:
    """Violations for the analyzed (tu, compiler) pairs and for baseline units that vanished."""
    errors = []
    for key, count in sorted(observed.items()):
        tu, compiler, path, option = key
        extra = count - allowed.get(key, 0)
        if extra > 0:
            errors.append(f"new diagnostic: {tu} [{compiler}] {path} -W{option} (x{extra}: {count} reported, "
                          f"{allowed.get(key, 0)} allowed); fix it, do not baseline it")
    for key, count in sorted(allowed.items()):
        tu, compiler, path, option = key
        missing = not (root / tu).is_file()
        if (tu, compiler) in analyzed or missing:
            left = count - observed.get(key, 0) if not missing else count
            if left > 0:
                why = "the translation unit no longer exists" if missing else "fixed"
                errors.append(f"stale baseline: {tu} [{compiler}] {path} -W{option} (x{left}, {why}); "
                              f"run tools/ci/strict_ratchet.py --shrink-only")
    return errors


def shard_summary(root: Path, base_ref: str, new: Counter) -> str:
    """Annotate excess counts by diagnostic file without changing the verdict."""
    changed = None
    if os.environ.get("GITHUB_EVENT_NAME") == "pull_request" and base_ref:
        try:
            changed = CT.changed_paths(root, base_ref, False, False)
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            print(f"strict ratchet: cannot determine PR paths: {error}", file=sys.stderr)

    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repository = os.environ.get("GITHUB_REPOSITORY", "d-addison/luminumbra")
    number = os.environ.get("CI_STRICT_ISSUE", "")
    # Before the first nightly failure the label link will find the issue once created.
    url = f"{server}/{repository}/issues"
    url += f"/{number}" if re.fullmatch(r"[1-9][0-9]*", number) else "?q=is%3Aissue+label%3Astrict-sweep"
    rows = []
    for (unit, compiler, path, option), count in sorted(new.items()):
        detail = f"{path} -W{option} (x{count}) in {unit} [{compiler}]"
        safe = json.dumps(detail)[1:-1].replace("`", r"\u0060")
        row = f"- `{safe}`"
        if changed is not None and root / path not in changed:
            row += f" — inherited from devel ([tracking issue]({url}))"
        rows.append(row)
    return "\n" + "\n".join(rows) + "\n"


def shrink(allowed: Counter, observed: Counter, analyzed: set[tuple[str, str]], root: Path) -> Counter:
    """Keep min(allowed, observed) for analyzed units and drop vanished units; add nothing."""
    result = Counter()
    for key, count in allowed.items():
        tu, compiler, _, _ = key
        if not (root / tu).is_file():
            continue
        kept = min(count, observed.get(key, 0)) if (tu, compiler) in analyzed else count
        if kept > 0:
            result[key] = kept
    return result


def write_atomic(path: Path, text: str) -> None:
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", newline="\n", delete=False, dir=path.parent) as stream:
        stream.write(text)
    os.replace(stream.name, path)


def budget_seconds(args) -> tuple[float, float | None]:
    seconds = args.time_budget_seconds
    if args.job_started_epoch is None:
        return seconds, None
    # Setup before this command already used part of the job timeout.
    used = max(0.0, time.time() - args.job_started_epoch)
    return max(0.0, min(seconds, JOB_TIMEOUT_SECONDS - JOB_RESERVE_SECONDS - used)), used


def fast_scans(args, root: Path, budget, databases: dict[str, list[dict]]) -> dict[int, set[Path]]:
    """Accept only complete raw scans from the preceding step of this job."""
    if not args.committed_only or not getattr(args, "scan_file", None) or not args.scan_sha256:
        return {}
    try:
        raw = args.scan_file.read_bytes()
        if hashlib.sha256(raw).hexdigest() != args.scan_sha256:
            raise ValueError("scan file digest mismatch")
        data = json.loads(raw)
        if data["identity"] != CT.scan_identity(root, databases):
            raise ValueError("checkout or compile database changed")
        paths = [Path(path) for path in data["paths"]]
        if any(not p.is_absolute() or not p.is_file() for p in paths):
            raise ValueError("missing dependency")
        # Database order is authenticated above. Keep variant identity through
        # scope filtering and path sorting, including multiple commands per TU.
        scans = {}
        for label, entries in databases.items():
            for entry, row in zip(entries, data["scans"][label], strict=True):
                found = {paths[index] for index in row}
                if entry["file"] not in found:
                    raise ValueError("incomplete dependency scan")
                scans[id(entry)] = found
    except (OSError, ValueError, TypeError, KeyError, IndexError) as error:
        budget.log(f"cannot reuse fast-checks scans ({error}); scanning dependencies again")
        return {}
    budget.log(f"reusing fast-checks dependency scans for {len(scans)} command variants")
    return scans


def header_consumers(args, root: Path, budget, label: str, entries: list[dict], headers: set[Path],
                     generated: set[Path], cached: dict[int, set[Path]] | None = None) -> set[Path]:
    """Units of one compiler's database that consume a changed header or header template.

    Each compiler is scanned on its own: a unit that only one compiler builds, or
    that one compiler reaches through different preprocessor branches, still counts.
    """
    scans = []

    def scan_runner(function, items, jobs):
        if cached:
            scans.append([cached[id(entry)] for entry in items])
        else:
            # The fast checks hand over no scans for a full selection (#2999), so
            # these may be the job's only ones: preprocessing uses every CPU.
            jobs = max(jobs, min(CT.CI_SCAN_JOBS, os.cpu_count() or 1))
            scans.append(budget.map("scan-" + label, function, items, jobs,
                                    lambda index, entry: CT.unit_name(root, entry, index)))
        return scans[-1]
    build = CT.checked_resolve(root / getattr(args, label + "_build_dir"))
    consumers = set()
    if headers:
        selected, info = CT.select(root, entries, headers, args.jobs, build, scan_runner=scan_runner)
        inputs = {CT.checked_resolve(p) for p in headers}
        scanned = set().union(*scans[-1]) if scans else set()
        if info.get("full_selection") and scans and all(p.exists() for p in headers) \
                and inputs <= scanned:
            # Unproven configure provenance selects every unit. When every changed
            # header is a direct dependency of some unit, keep to the units whose own
            # scan includes a changed input. A deleted header, or one reached only
            # through a configure copy, keeps the full selection (and its deferral).
            selected = [entry for entry, scan in zip(entries, scans[-1]) if scan & inputs]
        consumers |= {e["file"] for e in selected}
    if generated:
        scan = scans[-1] if scans else scan_runner(CT.dependencies, entries, args.jobs)
        consumers |= {entry["file"] for entry, found in zip(entries, scan) if found & generated}
    return consumers


PROMOTION_MESSAGE = "promotion: units already ratcheted on devel"
RELEASE_BRANCH = re.compile(r"release/v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-rc\.[1-9]\d*)?")


def promotion_base(root: Path, *, head="HEAD", event=None, base=None, branch=None, ref=None) -> str | None:
    """Prove promotion content against a reachable devel commit, never a branch name alone.

    VERSION and release-gate records are the only release-tooling differences.
    Every other blob and mode (including compiler policy and baseline) must match.
    Missing history or an unrecognized event keeps the ordinary bounded ratchet.
    """
    event = os.environ.get("GITHUB_EVENT_NAME", "") if event is None else event
    base = os.environ.get("GITHUB_BASE_REF", "") if base is None else base
    branch = os.environ.get("GITHUB_HEAD_REF", "") if branch is None else branch
    ref = os.environ.get("GITHUB_REF", "") if ref is None else ref
    if not ((event == "pull_request" and base == "main" and RELEASE_BRANCH.fullmatch(branch))
            or (event == "push" and ref == "refs/heads/main")):
        return None

    def git(*arguments):
        result = subprocess.run(["git", "--no-replace-objects", *arguments], cwd=root,
                                capture_output=True, text=True, check=True)
        return result.stdout.rstrip("\n")

    try:
        candidate = git("rev-parse", "--verify", head + "^{commit}")
        devel = git("merge-base", candidate, "refs/remotes/origin/devel")
        if event == "push":
            parents = git("rev-list", "--parents", "-n", "1", candidate).split()[1:]
            if len(parents) != 2:
                return None
            # A records merge or ordinary main change is not a fresh promotion.
            if git("merge-base", parents[0], devel) == devel:
                return None
            if git("merge-base", parents[1], devel) != devel:
                return None
        changed = git("diff", "--name-only", "-z", devel, candidate, "--").split("\0")
        if any(path and path != "VERSION" and not path.startswith("docs/release-gates/")
               for path in changed):
            return None
        return devel
    except (OSError, subprocess.CalledProcessError):
        return None


def diff_paths(args, root: Path) -> set[Path]:
    """Use one diff for review eligibility and compiler-unit selection."""
    if args.all or args.tu:
        return set()
    worktree = not args.committed_only
    return CT.changed_paths(root, args.base_ref, worktree, worktree)


def select_units(args, root: Path, budget, databases: dict[str, list[dict]],
                 paths: set[Path]) -> list[tuple[str, dict]]:
    """Return the (compiler, entry) pairs to analyze, ordered by compiler then path."""
    scoped = {label: sorted((e for e in entries if in_scope(e["file"].relative_to(root).as_posix())),
                            key=lambda e: e["file"].as_posix())
              for label, entries in databases.items()}
    listed = {e["file"] for entries in scoped.values() for e in entries}
    chosen = {label: set() for label in scoped}  # per compiler: header consumers
    if args.all:
        files = set(listed)
    elif args.tu:
        files = {CT.checked_resolve(root / t) for t in args.tu}
        unknown = sorted(p.relative_to(root).as_posix() for p in files - listed)
        if unknown:
            raise RatchetError("not a client translation unit in the compile database: " + ", ".join(unknown))
    else:
        changed = {p for p in paths
                   if p.suffix.lower() in CT.SOURCE_SUFFIXES | CT.HEADER_SUFFIXES or template_output_name(p.name)}
        templates = {p for p in changed if template_output_name(p.name) and CT.first_party(p.relative_to(root))}
        changed -= templates
        sources = {p for p in changed if p.suffix.lower() in CT.SOURCE_SUFFIXES and p.is_file()}
        headers = changed - {p for p in changed if p.suffix.lower() in CT.SOURCE_SUFFIXES}
        # The vendored GL3 backend and configuration-only sources never have a default-build
        # entry; changed_tus forces full selection for them instead (12-08: #2131 failed here).
        orphans = sorted(p.relative_to(root).as_posix() for p in sources - listed
                         if in_scope(p.relative_to(root).as_posix()) and CT.first_party(p.relative_to(root)))
        if orphans:
            raise RatchetError("missing compile database entry (possibly disabled configuration): "
                               + ", ".join(orphans))
        files = sources & listed
        if headers or templates:
            cached = fast_scans(args, root, budget, databases)
            for label, entries in scoped.items():
                build = CT.checked_resolve(root / getattr(args, label + "_build_dir"))
                generated = {generated_header(build, path.relative_to(root)) for path in templates}
                chosen[label] = header_consumers(args, root, budget, label, entries, headers, generated, cached)
    return [(label, entry) for label in COMPILERS if label in scoped
            for entry in scoped[label] if entry["file"] in files or entry["file"] in chosen[label]]


def pair_line(root: Path, unit: tuple[str, dict]) -> str:
    label, entry = unit
    return f"{label} {entry['file'].relative_to(root).as_posix()}"


def selection_fingerprint(lines: list[str], inputs: list[tuple[str, str]]) -> str:
    """Keep the reviewed inputs fixed even when accounting for base-side unit drift."""
    content = json.dumps([sorted(lines), inputs], separators=(",", ":"))
    return hashlib.sha256(content.encode("utf-8")).hexdigest()


def full_tree_input(root: Path, path: Path) -> bool:
    """A changed path that can make the selection full: a header, a template or a configure input."""
    relative = path.relative_to(root)
    suffix = path.suffix.lower()
    if suffix in CT.SOURCE_SUFFIXES:
        return False  # A source selects only itself.
    return (suffix in CT.HEADER_SUFFIXES or template_output_name(path.name) is not None or path.name in CONFIGURE_NAMES
            or path.suffix == CONFIGURE_SUFFIX or relative.parts[0] == CONFIGURE_TOP_LEVEL)


def selection_inputs(root: Path, paths: set[Path], committed_only=False) -> list[tuple[str, str]]:
    """Bind an exact selection to changed compile inputs, excluding the record itself."""
    names = sorted(p.relative_to(root).as_posix() for p in paths
                   if p.suffix.lower() in CT.SOURCE_SUFFIXES or full_tree_input(root, p))
    if committed_only:
        # A deleted input can have a locally recreated copy. Consult the tree
        # before reading blobs so a Git error never masquerades as a deletion.
        present = set(_git(root, "ls-tree", "-r", "-z", "--name-only", "HEAD").split(b"\0"))
    inputs = []
    for name in names:
        if committed_only:
            data = _git(root, "cat-file", "blob", f"HEAD:{name}") if os.fsencode(name) in present else None
        else:
            try:
                data = (root / name).read_bytes()
            except FileNotFoundError:
                data = None
        digest = "deleted" if data is None else hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest()
        inputs.append((name, digest))
    return inputs


def _git(root: Path, *arguments: str) -> bytes:
    return subprocess.run(["git", *arguments], cwd=root, capture_output=True, check=True,
                          env={**os.environ, "GIT_OPTIONAL_LOCKS": "0"}).stdout


def change_lines(patch: bytes) -> bytes:
    """The added, removed and no-newline lines of a one-file -U0 patch, without headers or line numbers."""
    lines = patch.split(b"\n")
    start = next((index for index, line in enumerate(lines) if line.startswith(b"@@")), len(lines))
    return b"\n".join(line for line in lines[start:] if not line.startswith(b"@@"))


def untracked_patch(content: bytes) -> bytes:
    """The hunk Git prints for a new file, so a local untracked input hashes like its commit."""
    if not content:
        return b""
    body = content[:-1] if content.endswith(b"\n") else content
    lines = body.split(b"\n")
    patch = b"@@ -0,0 +1 @@\n" + b"".join(b"+" + line + b"\n" for line in lines)
    return patch if content.endswith(b"\n") else patch + b"\\ No newline at end of file\n"


def full_tree_inputs_fingerprint(root: Path, base_ref: str, paths: set[Path], committed_only: bool) -> str | None:
    """Fingerprint why a full-tree selection is full, or None without a changed input.

    Each input contributes its path and the SHA-256 of this diff's own changed
    lines. Unlike content at the tip, that ignores base-branch edits elsewhere
    in a shared file such as test/CMakeLists.txt, and it is the same for a local
    branch and the CI merge of that branch.
    """
    if not any(full_tree_input(root, p) for p in paths):
        return None
    # Sources cannot induce a full selection on their own, but can change
    # diagnostics in the unsampled part of one induced by a shared header.
    inputs = sorted(p.relative_to(root).as_posix() for p in paths
                    if full_tree_input(root, p) or p.suffix.lower() in CT.SOURCE_SUFFIXES)
    base = _git(root, "merge-base", "--", base_ref, "HEAD").decode("ascii").strip()
    diff = ["-c", "core.quotePath=false", "diff", "--no-color", "--no-ext-diff", "--no-textconv",
            "--no-renames", "--text", "-U0", "--diff-algorithm=myers", "--indent-heuristic", base]
    if committed_only:
        diff.append("HEAD")
    lines = [FULL_TREE_INPUTS_VERSION]
    for relative in inputs:
        tracked = committed_only or bool(_git(root, "--literal-pathspecs", "ls-files", "-z", "--cached", "--", relative))
        path = root / relative
        if tracked or not path.is_file():
            patch = _git(root, "--literal-pathspecs", *diff, "--", relative)
        else:
            patch = untracked_patch(path.read_bytes())
        lines.append(f"{relative}\t{hashlib.sha256(change_lines(patch)).hexdigest()}")
    return hashlib.sha256("\n".join(lines).encode("utf-8")).hexdigest()


def merge_side_units(root: Path, base_ref: str) -> tuple[set[str], set[str]] | None:
    """In-scope units the merge's first parent added and removed relative to its second.

    Only a merge whose first parent is the diff base qualifies: the CI pull-request
    merge, or a devel push of one pull-request merge. Its second parent is the tip
    that the author's local run saw. Returns None otherwise.
    """
    try:
        parents = _git(root, "rev-list", "--parents", "-n", "1", "HEAD").decode("ascii").split()[1:]
        base = _git(root, "merge-base", "--", base_ref, "HEAD").decode("ascii").strip()
        if len(parents) != 2 or parents[0] != base:
            return None

        def units(commit):
            listed = _git(root, "ls-tree", "-r", "-z", "--name-only", commit, "--", *SCOPE_PREFIXES)
            return {os.fsdecode(raw) for raw in listed.split(b"\0") if raw and in_scope(os.fsdecode(raw))}
        merged, tip = units("HEAD"), units(parents[1])
    except (OSError, subprocess.CalledProcessError, UnicodeDecodeError):
        return None
    return merged - tip, tip - merged


def stale_selection_candidates(lines: list[str], inputs: list[tuple[str, str]], added: set[str], removed: set[str],
                               labels: tuple[str, ...]) -> set[str]:
    """Selection fingerprints as at the second parent: drop units the base side added, restore removed ones."""
    kept = [line for line in lines if line.partition(" ")[2] not in added]
    removed = sorted(removed)
    if len(removed) > STALE_REMOVED_UNIT_LIMIT:
        return set()
    # Each removed unit was in no, one or both compiler selections.
    options = [[[]] + [[f"{label} {unit}"] for label in labels]
               + ([[f"{label} {unit}" for label in labels]] if len(labels) > 1 else []) for unit in removed]
    candidates = set()

    def extend(index, chosen):
        if index == len(options):
            candidates.add(selection_fingerprint(kept + chosen, inputs))
            return
        for option in options[index]:
            extend(index + 1, chosen + option)
    extend(0, [])
    return candidates


def write_matrix(path: Path, root: Path, units: list[tuple[str, dict]], limit: int) -> int:
    """Send the selected compiler-specific paths to Actions, never build commands."""
    shards = []
    for label in COMPILERS:
        # Several targets can compile the same unit. Keep all its variants
        # together because they share one diagnostic count in the baseline.
        variants = Counter(entry["file"].relative_to(root).as_posix()
                           for compiler, entry in units if compiler == label)
        shard = None
        for unit, count in variants.items():
            if count > limit:
                raise RatchetError(f"{label} {unit} has more than {limit} compile commands")
            if shard is None or shard["commands"] + count > limit:
                shard = dict(index=len(shards) + 1, compiler=label, units=[], commands=0)
                shards.append(shard)
            shard["units"].append(unit)
            shard["commands"] += count
    if len(shards) > 256:
        raise RatchetError("selection exceeds the Actions matrix limit")
    matrix = json.dumps({"include": shards}, separators=(",", ":"))
    with path.open("a", encoding="utf-8") as stream:
        stream.write(f"matrix={matrix}\nsharded=true\n")
    return len(shards)


def shard_paths(raw: str, databases: dict, limit: int) -> tuple[list[str], int]:
    """Use the normal --tu lookup so a missing entry fails the worker."""
    shard = json.loads(raw)
    if not isinstance(shard, dict) or list(databases) != [shard.get("compiler")]:
        raise RatchetError("expected a single compile database matching the shard compiler")
    paths = shard.get("units")
    if (not isinstance(paths, list) or not 1 <= len(paths) <= limit
            or not all(isinstance(path, str) and in_scope(path)
                       and valid_reviewed_pair(f"{shard['compiler']} {path}") for path in paths)
            or len(set(paths)) != len(paths)):
        raise RatchetError(f"expected 1 to {limit} unique in-scope paths in the shard")
    commands = shard.get("commands")
    if type(commands) is not int or not len(paths) <= commands <= limit:
        raise RatchetError("invalid shard command count")
    return paths, commands


def bounded_subset(units: list[tuple[str, dict]], limit: int, root: Path) -> list[tuple[str, dict]]:
    """The first `limit` pairs in path then compiler order, so both compilers are sampled."""
    ordered = sorted(units, key=lambda unit: (unit[1]["file"].relative_to(root).as_posix(), unit[0]))
    return ordered[:limit]


def valid_reviewed_pair(line: str) -> bool:
    """Check the spelling only. A reviewed path may have disappeared from the checkout."""
    if not isinstance(line, str):
        return False
    label, _, path = line.partition(" ")
    return (label in COMPILERS and path == path.strip() and path.isprintable()
            and "\\" not in path and ":" not in path
            and all(part not in {"", ".", ".."} for part in path.split("/")))


def validate_record_path(directory: Path, path: Path) -> None:
    if path.parent != directory:
        raise RatchetError(f"invalid deferral path {path.name}: expected <slug>.json directly in {directory.name}")
    if (len(path.stem) > 64 or not re.fullmatch(r"[a-z][a-z0-9]*(?:-[a-z0-9]+)*\.json", path.name)
            or re.search(r"(?:^|-)(?:pr|pull|pull-request)-?[0-9]+(?:-|$)", path.stem)):
        raise RatchetError(f"invalid deferral filename {path.name}: use <slug>.json with up to 64 lowercase "
                           "letters, digits and single hyphens, starting with a letter and no PR numbers")


def parse_override(relative: str, content: bytes) -> dict:
    """Validate a whole record, including fields irrelevant to the current selection."""
    def unique_fields(items):
        fields = dict(items)
        if len(fields) != len(items):
            raise ValueError("duplicate key")
        return fields

    try:
        data = json.loads(content.decode("utf-8"), object_pairs_hook=unique_fields)
    except (ValueError, RecursionError) as error:
        raise RatchetError(f"invalid deferral override {relative} (no schema matched): {error}") from error
    if not isinstance(data, dict) or type(data.get("schema")) is not int or data["schema"] not in (1, 2):
        raise RatchetError(f"invalid deferral override {relative}: expected schema 1 or 2")
    invalid = f"invalid deferral override {relative} (schema {data['schema']})"
    if not isinstance(data.get("reason"), str) or not data["reason"].strip():
        raise RatchetError(f"{invalid}: expected a non-empty reason")
    data["reason"] = data["reason"].strip()
    if data["schema"] == 1:
        kinds = [key for key in ("selection", "full_tree_inputs") if key in data]
        if len(kinds) != 1 or set(data) != {"schema", kinds[0], "reason"} or not isinstance(data[kinds[0]], str):
            raise RatchetError(f"{invalid}: expected schema, reason and exactly one of selection or "
                               "full_tree_inputs")
        if not SHA256.fullmatch(data[kinds[0]]):
            raise RatchetError(f"{invalid}: expected a lowercase SHA-256 {kinds[0]} fingerprint")
        return data
    reviewed = data.get("reviewed")
    if (set(data) != {"schema", "reviewed", "reason"} or not isinstance(reviewed, list)
            or not all(valid_reviewed_pair(line) for line in reviewed) or reviewed != sorted(set(reviewed))):
        raise RatchetError(f"{invalid}: expected schema, sorted unique reviewed 'gcc|clang path' pairs and reason")
    return data


def committed_override(root: Path, name: str) -> dict | None:
    """Read the review at the diff tip, returning None for a deletion."""
    entry = subprocess.check_output(["git", "--literal-pathspecs", "ls-tree", "-z", "HEAD", "--", name], cwd=root)
    if not entry:
        return None
    if not entry.startswith((b"100644 blob ", b"100755 blob ")):
        raise RatchetError(f"invalid deferral override {name}: expected a committed regular file")
    content = subprocess.check_output(["git", "cat-file", "blob", f"HEAD:{name}"], cwd=root)
    return parse_override(name, content)


def load_overrides(root: Path, relative: str, changed: set[Path], budget: Budget,
                   *, committed_only: bool) -> dict[str, dict]:
    """Validate every record, keeping only reviews added or modified in this diff."""
    path = root / relative
    default = path == root / DEFERRAL_DIR
    on_disk = set()
    if path.is_symlink():
        raise RatchetError(f"invalid deferral override {relative}: unexpected symlink")
    if path.is_dir():
        on_disk.update(record for record in path.iterdir() if record.name.endswith(".json"))
    elif path.exists():
        on_disk.add(path)
    legacy = root / DEFERRAL_OVERRIDE
    if default and (legacy.exists() or legacy.is_symlink()):
        on_disk.add(legacy)

    # A committed review can also have been removed locally.
    paths = on_disk.copy()
    if committed_only:
        paths.update(p for p in changed if p == path or (default and p == legacy)
                     or (p.parent == path and p.name.endswith(".json")))
    active = {}
    inert = []
    for record in sorted(paths, key=lambda p: (p == legacy, p)):
        name = record.relative_to(root).as_posix()
        data = None
        if record in on_disk:
            if record.is_symlink() or not record.is_file():
                raise RatchetError(f"invalid deferral override {name}: expected a regular file")
            data = parse_override(name, record.read_bytes())
        if committed_only and record in changed:
            # Never credit a local edit or a recreated copy of a pruned review.
            data = committed_override(root, name)
            if data is None and record not in on_disk:
                continue
        if record.parent == path:
            validate_record_path(path, record)
        elif record.is_relative_to(root / DEFERRAL_DIR):
            validate_record_path(root / DEFERRAL_DIR, record)
        if record in changed and data is not None:
            active[name] = data
        else:
            inert.append(name)
    if inert:
        names = ": " + ", ".join(inert) if len(inert) <= 5 else ""
        noun = "record" if len(inert) == 1 else "records"
        budget.log(f"ignored {len(inert)} inert deferral {noun} outside the diff{names}")
    return active


def matching_override(records: dict[str, dict], fingerprint: str, selected: set[str],
                      inputs: str | None = None, stale=None) -> dict | None:
    """Exact selection, then full-tree inputs, then a stale selection proven by `stale()`, then schema 2."""
    # An exact acceptance requires the original sample, never a sample reduced
    # by other reviews. Choose the first exact match in deterministic path order.
    for name, record in records.items():
        if record.get("selection") == fingerprint:
            return {**record, "path": name, "matched": "selection"}
    for name, record in records.items():
        if inputs is not None and record.get("full_tree_inputs") == inputs:
            return {**record, "path": name, "matched": "full_tree_inputs"}
    pinned = {name: record["selection"] for name, record in records.items() if "selection" in record}
    candidates = stale() if pinned and stale else set()
    for name, selection in pinned.items():
        if selection in candidates:
            return {**records[name], "path": name, "matched": "stale_selection"}
    reviewed = set()
    reasons = []
    for name, record in records.items():
        pairs = record.get("reviewed", [])
        reviewed.update(pairs)
        if not selected.isdisjoint(pairs):
            reasons.append(f"{name}: {record['reason']}")
    if reasons:
        return {"schema": 2, "reviewed": reviewed, "reason": " | ".join(reasons)}
    return None


REFRESH_COMMAND = ("python3 -B tools/ci/strict_ratchet.py --gcc-build-dir build/fast-gcc "
                   "--clang-build-dir build/fast-clang --refresh-deferral {path}")


def warn_stale(override: dict, replacement: dict, added: set[str], removed: set[str]) -> None:
    """Accept a selection record that only the base side's unit changes made stale, loudly."""
    record = json.dumps({**replacement, "reason": override["reason"]})
    message = (f"{override['path']} pins the stale selection {override['selection']}. It matches the selection "
               f"at the merged branch tip once the {len(added)} unit(s) the base branch added and the "
               f"{len(removed)} it removed are discounted, so it is accepted. Replace the record with {record} "
               f"or run {REFRESH_COMMAND.format(path=override['path'])}")
    print(f"strict ratchet warning: {message}", file=sys.stderr)
    if os.environ.get("GITHUB_ACTIONS") == "true":
        print(f"::warning title=Strict ratchet stale deferral::{message}", flush=True)


def refresh_record(name: str, path: Path, current: dict, replacement: dict, selected: int, full_tree: bool) -> int:
    """Rewrite one schema 1 record to the current fingerprint, keeping its reason."""
    key = "full_tree_inputs" if "full_tree_inputs" in replacement else "selection"
    old_key = "full_tree_inputs" if "full_tree_inputs" in current else "selection"
    if current.get(key) == replacement[key]:
        print(f"strict ratchet: {name} already pins the current {key} {replacement[key]}")
        return 0
    write_atomic(path, json.dumps({"schema": 1, key: replacement[key], "reason": current["reason"]}) + "\n")
    shape = "full-tree" if full_tree else "partial"
    print(f"strict ratchet: refreshed {name} for the {selected}-pair {shape} selection: "
          f"{old_key} {current[old_key]} -> {key} {replacement[key]}")
    return 0


def run(args, root: Path) -> int:
    budget_total, used = budget_seconds(args)
    started = time.monotonic()
    budget = Budget(budget_total, started)
    CT._ACTIVE_BUDGET = budget
    summary = {"status": "failed"}
    details = ""
    try:
        if used is not None:
            budget.log(f"{used:.0f}s of the job already used; time budget {budget_total:g}s")
        if budget_total <= 0:
            raise CT.BudgetExceeded("the job's own setup used the time left before its timeout")
        if not 1 <= args.jobs <= 4:
            raise RatchetError("--jobs must be between 1 and 4")
        writing = args.write_reviewed_override is not None
        if writing:
            if args.tu or args.seed or args.shrink_only:
                raise RatchetError("schema 2 --write-reviewed-override needs a full diff or --all "
                                   "without --tu, --seed or --shrink-only")
            if not args.reason or not args.reason.strip():
                raise RatchetError("schema 2 --write-reviewed-override requires a non-empty --reason")
            destination = root / args.write_reviewed_override
            if destination.is_relative_to(root / DEFERRAL_DIR):
                validate_record_path(root / DEFERRAL_DIR, destination)
                if destination.parent.is_symlink():
                    raise RatchetError(f"invalid deferral directory {DEFERRAL_DIR}: unexpected symlink")
        elif args.reason is not None:
            raise RatchetError("--reason requires schema 2 --write-reviewed-override")
        refreshing = args.refresh_deferral is not None
        if refreshing:
            if writing or args.all or args.tu or args.seed or args.shrink_only:
                raise RatchetError("--refresh-deferral needs the full diff, without --all, --tu, --seed, "
                                   "--shrink-only or --write-reviewed-override")
            refreshed = root / args.refresh_deferral
            if refreshed.is_relative_to(root / DEFERRAL_DIR):
                validate_record_path(root / DEFERRAL_DIR, refreshed)
            if refreshed.is_symlink() or not refreshed.is_file():
                raise RatchetError(f"--refresh-deferral {args.refresh_deferral}: expected an existing regular file")
            current = parse_override(args.refresh_deferral, refreshed.read_bytes())
            if current["schema"] != 1:
                raise RatchetError(f"--refresh-deferral {args.refresh_deferral}: only schema 1 records pin a "
                                   "fingerprint; extend a schema 2 review with --write-reviewed-override")
        ordinary_diff = not (args.all or args.tu or args.seed or args.shrink_only or writing or refreshing)
        sweep = args.all and args.shard_output is not None
        if args.shard is not None or args.shard_output is not None:
            if sweep and (args.seed or args.shrink_only or writing):
                raise RatchetError("a full matrix cannot write a baseline or review")
            if not (ordinary_diff or sweep) or args.max_pairs > DEFAULT_MAX_PAIRS:
                raise RatchetError("invalid sharding mode or increased pair limit")
            if args.shard is not None:
                ordinary_diff = False
        promotion = promotion_base(root) if args.committed_only and ordinary_diff else None
        if promotion:
            summary.update(status="passed", promotion=PROMOTION_MESSAGE, analyzed=0, devel=promotion)
            print(f"strict ratchet: {PROMOTION_MESSAGE} ({promotion})")
            return 0
        baseline_path = args.baseline
        if args.seed:
            if (root / baseline_path).exists():
                raise RatchetError(f"{baseline_path} exists; --seed only creates a baseline, "
                                   "use --shrink-only to remove fixed entries")
            if not args.all:
                raise RatchetError("--seed analyzes every client translation unit: pass --all")
            allowed = Counter()
        else:
            allowed = load_baseline(root, baseline_path)
            if args.target:
                grown = growth(allowed, target_baseline(root, args.target, baseline_path))
                if grown:
                    print("\n".join(grown), file=sys.stderr)
                    return EXIT_VIOLATION
        databases = {}
        templates = {}
        for label in COMPILERS:
            directory = getattr(args, label + "_build_dir")
            if directory is not None:
                build = CT.checked_resolve(root / directory)
                databases[label] = CT.read_database(root, build)
                templates[label] = find_templates(root, build)
                if not databases[label]:
                    raise RatchetError(f"empty {label} compile database")
        if not databases:
            raise RatchetError("pass --gcc-build-dir and/or --clang-build-dir")
        if args.shard is not None:
            args.tu, expected_commands = shard_paths(args.shard, databases, args.max_pairs)
        changed = diff_paths(args, root)
        # Validate even a small diff so a broken record cannot land unnoticed.
        records = {}
        if ordinary_diff:
            records = load_overrides(root, args.deferral_override, changed, budget, committed_only=args.committed_only)
        units = select_units(args, root, budget, databases, changed)
        budget.log(f"{len(units)} compiler-unit pairs: "
                   + ", ".join(f"{label} {sum(1 for l, _ in units if l == label)}" for label in databases))
        selected = len(units)
        if args.shard is not None and selected != expected_commands:
            raise RatchetError("shard compile command count changed since selection")
        if sweep and {label for label, _ in units} != set(COMPILERS):
            raise RatchetError("a full matrix needs in-scope units for both GCC and Clang")
        if args.shard_output is not None and (sweep or selected > args.max_pairs):
            count = write_matrix(args.shard_output, root, units, args.max_pairs)
            summary.update(status="sharded", selected_pairs=selected, shards=count)
            print(f"strict ratchet: assigned all {selected} compiler-unit pairs to {count} shards")
            return 0
        override = None
        deferred = 0
        if refreshing and selected <= args.max_pairs:
            summary["status"] = "refresh_not_needed"
            print(f"strict ratchet: the selection is {selected} compiler-unit pairs, within --max-pairs "
                  f"{args.max_pairs}; {args.refresh_deferral} is not needed and was left unchanged")
            return 0
        if selected > args.max_pairs and not (args.all or args.tu or args.shrink_only):
            if writing:
                raise RatchetError("cannot write schema 2 override for a partial run: "
                                   f"pass --max-pairs {selected} or --all")
            lines = [pair_line(root, unit) for unit in units]
            identities = selection_inputs(root, changed, args.committed_only)
            fingerprint = selection_fingerprint(lines, identities)
            selection = set(lines)
            sides = merge_side_units(root, args.base_ref) if args.committed_only else None
            added, removed = sides or (set(), set())
            universe = {f"{label} {entry['file'].relative_to(root).as_posix()}"
                        for label, entries in databases.items() for entry in entries
                        if in_scope(entry["file"].relative_to(root).as_posix())}
            full_tree = {line for line in universe if line.partition(" ")[2] not in added} <= selection
            inputs = None
            if full_tree:
                try:
                    inputs = full_tree_inputs_fingerprint(root, args.base_ref, changed, args.committed_only)
                except (OSError, subprocess.CalledProcessError, UnicodeDecodeError) as error:
                    budget.log(f"cannot fingerprint the full-tree inputs ({error}); "
                               "only exact selection records apply")
            summary.update(selected_pairs=selected, max_pairs=args.max_pairs, selection=fingerprint[:16],
                           full_tree=full_tree)
            if inputs:
                summary["full_tree_inputs"] = inputs[:16]
            replacement = {"schema": 1, "full_tree_inputs": inputs} if inputs else \
                {"schema": 1, "selection": fingerprint}
            if refreshing:
                summary["status"] = "refreshed"
                return refresh_record(args.refresh_deferral, refreshed, current, replacement, selected, full_tree)
            stale = (lambda: stale_selection_candidates(lines, identities, added, removed, tuple(databases))) if sides else None
            override = matching_override(records, fingerprint, selection, inputs, stale)
            if override:
                summary["override_schema"] = override["schema"]
                summary["override_match"] = override.get("matched", "reviewed")
                if override.get("matched") == "stale_selection":
                    warn_stale(override, replacement, added, removed)
            if override and override["schema"] == 2:
                reviewed = override["reviewed"]
                covered = len(reviewed & selection)
                units = [unit for unit in units if pair_line(root, unit) not in reviewed]
                unreviewed = len(units)
                unused = len(reviewed) - covered
                summary.update(reviewed=covered, unreviewed=unreviewed, ignored_reviewed=unused)
                budget.log(f"schema 2 override {args.deferral_override}: {covered} reviewed, "
                           f"{unreviewed} unreviewed, {unused} ignored outside the selection")
            # Only shrink a sample that would already defer. At or below the
            # cap every unreviewed pair remains mandatory, even on a slow run.
            if len(units) > args.max_pairs:
                remaining = max(0.0, budget.remaining())
                limit = min(args.max_pairs, int(remaining // SAMPLE_BATCH_SECONDS) * args.jobs)
                summary.update(sample_seconds_left=round(remaining, 1), sample_pairs=limit)
                if not limit:
                    summary.update(status="insufficient_sample_budget", analyzed=0)
                    budget.log("insufficient time for even one bounded sample pair after selection "
                               f"({remaining:.1f}s left, need {SAMPLE_BATCH_SECONDS}s). "
                               "No pairs analyzed. The gate fails even with a matching override.")
                    return EXIT_NO_SAMPLE
                deferred = len(units) - limit
                units = bounded_subset(units, limit, root)
                budget.log(f"selection above {args.max_pairs} pairs; {remaining:.1f}s left after selection, "
                           f"analyzing the first {limit} in path order and deferring {deferred}")
        results = budget.map("strict", lambda unit: analyze_entry(root, unit[1], unit[0], templates[unit[0]]), units,
                             args.jobs, lambda index, unit: f"{unit[0]}:{CT.unit_name(root, unit[1], index)}")
        observed, ignored = Counter(), 0
        for counts, skipped in results:
            observed.update(counts)
            ignored += skipped
        analyzed = {(entry["file"].relative_to(root).as_posix(), label) for label, entry in units}
        if args.seed:
            write_atomic(root / baseline_path, serialize(observed))
            print(f"strict ratchet: seeded {sum(observed.values())} diagnostics in {len(observed)} entries "
                  f"over {len(analyzed)} compiler-unit pairs")
            return 0
        summary.update(analyzed=len(analyzed), diagnostics=sum(observed.values()), ignored_third_party=ignored)
        if args.shrink_only:
            shrunk = shrink(allowed, observed, analyzed, root)
            new = [e for e in compare(observed, allowed, set(), root) if e.startswith("new diagnostic")]
            write_atomic(root / baseline_path, serialize(shrunk))
            print(f"strict ratchet: baseline {sum(allowed.values())} -> {sum(shrunk.values())} diagnostics "
                  f"({len(analyzed)} compiler-unit pairs analyzed)")
            if new:
                print("\n".join(new), file=sys.stderr)
                return EXIT_VIOLATION
            return 0
        errors = compare(observed, allowed, analyzed, root)
        if errors:
            print("\n".join(errors), file=sys.stderr)
            if args.shard is not None and args.summary_file is not None:
                excess = observed - allowed
                if excess:
                    details = shard_summary(root, args.base_ref, excess)
            print(f"strict ratchet: {len(errors)} violation(s) over {len(analyzed)} compiler-unit pairs"
                  + (f" (selection of {selected} pairs deferred past them)" if deferred else ""),
                  file=sys.stderr)
            return EXIT_VIOLATION
        if deferred and (not override or override["schema"] == 2):
            summary["status"] = "deferred"
            if override:
                detail = (f"schema 2 override leaves {unreviewed} unreviewed pairs, "
                          f"above the limit of {args.max_pairs}. The first {len(analyzed)} in path order passed "
                          f"({deferred} NOT analyzed). Please extend the reviewed list after a full local run.")
            else:
                detail = (f"the selection is {selected} compiler-unit pairs, above the limit of {args.max_pairs}. "
                          f"The first {len(analyzed)} pairs in path order passed; the remaining {deferred} "
                          "were NOT analyzed, so the gate fails.")
            example = f"{DEFERRAL_DIR}/<slug>.json"
            suggestion = json.dumps({**replacement, "reason": "<why>"})
            kind = (" This full-tree selection pins its changed sources, headers, templates and CMake inputs, so devel "
                    "adding or renaming units does not invalidate it." if inputs else "")
            unmatched = [name for name, record in records.items() if record["schema"] == 1]
            refresh = (f" No schema 1 record matched ({', '.join(unmatched)}); rewrite yours with "
                       f"{REFRESH_COMMAND.format(path=unmatched[0])}." if unmatched else "")
            print(f"strict ratchet deferred: {detail} Choose a unique slug for this PR. For schema 2, "
                  f"rerun the full diff locally with --max-pairs {selected} "
                  f'--write-reviewed-override "{example}" --reason "<why>". '
                  "Use --all in place of --max-pairs to check the entire scope. "
                  f"To accept this exact selection with schema 1, commit {example} "
                  f"as {suggestion} for review.{kind}{refresh}",
                  file=sys.stderr)
            return EXIT_DEFERRED
        if override:
            schema = override["schema"]
            summary["status"] = "deferral_overridden"
            if schema == 2:
                print(f"strict ratchet (schema 2): accepted reviewed override: {covered} reviewed, "
                      f"{len(analyzed)} analyzed. {override['reason']}", file=sys.stderr)
            else:
                matched = override["matched"]
                pinned = override["full_tree_inputs" if matched == "full_tree_inputs" else "selection"]
                print(f"strict ratchet (schema 1): deferral of {deferred} of {selected} compiler-unit pairs "
                      f"accepted by the committed override {override['path']} ({matched} {pinned}): "
                      f"{override['reason']}", file=sys.stderr)
            print(f"strict ratchet ok with accepted deferral (schema {schema}): "
                  f"{len(analyzed)} compiler-unit pairs analyzed, "
                  f"{sum(observed.values())} baselined diagnostics, {ignored} third-party ignored")
            return 0
        if writing:
            pairs = sorted({pair_line(root, unit) for unit in units})
            if not all(valid_reviewed_pair(line) for line in pairs):
                raise RatchetError("cannot write schema 2 override: invalid compiler-unit path")
            data = {"schema": 2, "reviewed": pairs, "reason": args.reason.strip()}
            if destination.parent == root / DEFERRAL_DIR:
                destination.parent.mkdir(exist_ok=True)
            write_atomic(destination, json.dumps(data, indent=2) + "\n")
            print(f"strict ratchet: wrote schema 2 override {args.write_reviewed_override} ({len(pairs)} pairs)")
        print(f"strict ratchet ok: {len(analyzed)} compiler-unit pairs analyzed, "
              f"{sum(observed.values())} baselined diagnostics, {ignored} third-party ignored")
        summary["status"] = "passed"
        return 0
    except CT.BudgetExceeded as error:
        print(f"strict ratchet: time budget exhausted: {error}", file=sys.stderr)
        summary["status"] = "budget_exceeded"
        return EXIT_BUDGET
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        print(f"strict ratchet: {error}", file=sys.stderr)
        return EXIT_ERROR
    finally:
        CT._ACTIVE_BUDGET = None
        summary["seconds"] = round(time.monotonic() - started, 1)
        if args.summary_file is not None:
            try:
                with args.summary_file.open("a", encoding="utf-8") as stream:
                    stream.write(f"### Strict diagnostics ratchet\n\nstatus: {summary['status']}; "
                                 + "; ".join(f"{k} {v}" for k, v in sorted(summary.items()) if k != "status")
                                 + "\n" + details)
            except OSError as error:
                print(f"strict ratchet: summary not written: {error}", file=sys.stderr)


def positive_seconds(text: str) -> float:
    try:
        value = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a number: {text!r}") from None
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError(f"must be a finite number greater than zero: {text!r}")
    return value


def positive_count(text: str) -> int:
    try:
        value = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not an integer: {text!r}") from None
    if value <= 0:
        raise argparse.ArgumentTypeError(f"must be greater than zero: {text!r}")
    return value


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--baseline", default=BASELINE, help="checkout-relative baseline path")
    parser.add_argument("--gcc-build-dir", type=Path)
    parser.add_argument("--clang-build-dir", type=Path)
    parser.add_argument("--base-ref", default=os.environ.get("LUMINUMBRA_BASE_REF") or "origin/devel")
    parser.add_argument("--target", help="revision whose committed baseline may not grow")
    parser.add_argument("--tu", action="append", default=[], help="analyze this translation unit instead of the diff")
    parser.add_argument("--all", action="store_true", help="analyze every client translation unit")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--shrink-only", action="store_true",
                       help="drop fixed baseline entries for the analyzed units; never adds an entry")
    modes.add_argument("--seed", action="store_true",
                       help="create a baseline that does not exist yet (needs --all)")
    parser.add_argument("--committed-only", action="store_true",
                        help="select from commits only; the default also covers staged, unstaged and "
                             "untracked changes (CI runs on a clean checkout)")
    parser.add_argument("--scan-file", type=Path, help="same-job dependency scans from changed_tus.py ci")
    parser.add_argument("--scan-sha256", help="digest from the fast-checks step output (committed-only)")
    sharding = parser.add_mutually_exclusive_group()
    sharding.add_argument("--shard-output", type=Path,
                          help="emit an Actions matrix for a wide diff or the entire scope with --all")
    sharding.add_argument("--shard", help="analyze one JSON matrix entry with its matching compile database")
    parser.add_argument("--max-pairs", type=positive_count, default=DEFAULT_MAX_PAIRS,
                        help="cap diff analysis at this many compiler-unit pairs, excluding reviewed "
                             "pairs for oversized selections with a schema 2 override")
    parser.add_argument("--deferral-override", default=DEFERRAL_DIR,
                        help="checkout-relative directory of JSON reviews or a single file "
                             f"(default: {DEFERRAL_DIR}, plus legacy {DEFERRAL_OVERRIDE})")
    parser.add_argument("--write-reviewed-override", type=Path, metavar="PATH",
                        help="write a schema 2 override after a clean full diff or --all run")
    parser.add_argument("--reason", metavar="TEXT", help="review reason for --write-reviewed-override (schema 2)")
    parser.add_argument("--refresh-deferral", metavar="PATH",
                        help="rewrite this existing schema 1 record to the current fingerprint without compiling: "
                             "full_tree_inputs for a full-tree selection with changed inputs, else selection")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--time-budget-seconds", type=positive_seconds, default=DEFAULT_BUDGET_SECONDS)
    parser.add_argument("--job-started-epoch", type=positive_seconds)
    parser.add_argument("--summary-file", type=Path)
    args = parser.parse_args(argv)
    if args.all and args.tu:
        parser.error("--all and --tu are exclusive")
    try:
        root = CT.checked_resolve(args.root)
        for option, value in (("--baseline", args.baseline), ("--deferral-override", args.deferral_override),
                              ("--refresh-deferral", args.refresh_deferral)):
            if value is None:
                continue
            PurePosixPath(value)
            if Path(value).is_absolute() or ".." in Path(value).parts:
                raise RatchetError(f"{option} must be a checkout-relative path")
        return run(args, root)
    except (ValueError, OSError) as error:
        print(f"strict ratchet: {error}", file=sys.stderr)
        return EXIT_ERROR


if __name__ == "__main__":
    sys.exit(main())
