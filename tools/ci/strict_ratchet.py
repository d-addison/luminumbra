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

Only C++ sources and headers are selected (through tools/ci/changed_tus.py's
dependency scan); other changed paths cannot introduce a diagnostic. Local runs
include staged, unstaged and untracked changes; --committed-only restricts the
diff to commits, as CI does on a clean checkout.

A header selection that the configure provenance cannot prove falls back, in
changed_tus.select, to every unit. The ratchet does not follow that fallback: it
analyzes the units whose dependency scan includes a changed input, which is what
it documents. A selection above --max-pairs compiler-unit pairs is deferred by
name instead of attempted, like the fast-lane replay's oversized selection: it
could not finish inside the CI step budget. Run --all for the whole scope.

Exit status: 0 passed or deferred, 1 ratchet violation, 2 error, 3 time budget
exhausted.
"""

from __future__ import annotations

import argparse
from collections import Counter
import importlib.util
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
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
COMPILERS = ("gcc", "clang")
DEFAULT_BUDGET_SECONDS = 900
# Largest diff selection analyzed. A pair costs about 12 CPU-seconds (the whole
# scope, roughly 590 pairs, takes about an hour at two jobs), so 40 pairs fit the
# 600 s CI step with room for the dependency scans. Larger selections are deferred.
DEFAULT_MAX_PAIRS = 40
JOB_TIMEOUT_SECONDS = CT.CI_JOB_TIMEOUT_SECONDS
JOB_RESERVE_SECONDS = CT.CI_JOB_RESERVE_SECONDS
EXIT_VIOLATION, EXIT_ERROR, EXIT_BUDGET = 1, 2, 3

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


def owned_path(root: Path, directory: Path, name: str) -> str | None:
    """Return the checkout-relative path of an owned diagnostic file, else None."""
    path = Path(os.path.normpath(os.path.join(directory, name)))
    try:
        relative = path.relative_to(root)
    except ValueError:
        return None
    return relative.as_posix() if relative.parts[0] in OWNED_TOP_LEVELS else None


def parse_diagnostics(root: Path, directory: Path, output: str) -> tuple[Counter, int, list[str]]:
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
        # Clang spells promotion `[-Werror,-Wname]`, GCC `[-Werror=name]`.
        option = (option or "unspecified").split(",-W")[-1].removeprefix("error=")
        path = owned_path(root, directory, match["file"])
        if path is None:
            ignored += 1
            continue
        seen.add((path, int(match["line"]), int(match["column"]), option))
    return Counter((path, option) for path, _, _, option in seen), ignored, errors


def analyze_entry(root: Path, entry: dict, compiler: str) -> tuple[Counter, int]:
    """Compile one translation unit and return its diagnostics keyed like the baseline."""
    relative = entry["file"].relative_to(root).as_posix()
    result = CT.execute(strict_command(entry, compiler), entry["directory"], check=False)
    counts, ignored, errors = parse_diagnostics(root, entry["directory"], result.stdout + "\n" + result.stderr)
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
    resolved = subprocess.run(["git", "rev-parse", "--verify", "--quiet", ref + "^{commit}"],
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


def select_units(args, root: Path, budget, databases: dict[str, list[dict]]) -> list[tuple[str, dict]]:
    """Return the (compiler, entry) pairs to analyze, ordered by compiler then path."""
    scoped = {label: sorted((e for e in entries if in_scope(e["file"].relative_to(root).as_posix())),
                            key=lambda e: e["file"].as_posix())
              for label, entries in databases.items()}
    listed = {e["file"] for entries in scoped.values() for e in entries}
    if args.all:
        files = set(listed)
    elif args.tu:
        files = {CT.checked_resolve(root / t) for t in args.tu}
        unknown = sorted(p.relative_to(root).as_posix() for p in files - listed)
        if unknown:
            raise RatchetError("not a client translation unit in the compile database: " + ", ".join(unknown))
    else:
        # Local runs see the working tree too, so the documented command checks an
        # edit before it is committed; CI passes --committed-only.
        worktree = not args.committed_only
        changed = {p for p in CT.changed_paths(root, args.base_ref, worktree, worktree)
                   if p.suffix.lower() in CT.SOURCE_SUFFIXES | CT.HEADER_SUFFIXES}
        sources = {p for p in changed if p.suffix.lower() in CT.SOURCE_SUFFIXES and p.is_file()}
        headers = changed - {p for p in changed if p.suffix.lower() in CT.SOURCE_SUFFIXES}
        orphans = sorted(p.relative_to(root).as_posix() for p in sources - listed
                         if in_scope(p.relative_to(root).as_posix()))
        if orphans:
            raise RatchetError("missing compile database entry (possibly disabled configuration): "
                               + ", ".join(orphans))
        files = sources & listed
        if headers:
            # One database is enough to find the includers: both compilers list the
            # same translation units. Scanning only the scope keeps this bounded.
            label = "gcc" if "gcc" in scoped else next(iter(scoped))
            scans = []

            def scan_runner(function, items, jobs):
                scans.append(budget.map("scan-" + label, function, items, jobs,
                                        lambda index, entry: CT.unit_name(root, entry, index)))
                return scans[-1]
            build = CT.checked_resolve(root / getattr(args, label + "_build_dir"))
            selected, info = CT.select(root, scoped[label], headers, args.jobs, build, scan_runner=scan_runner)
            inputs = {CT.checked_resolve(p) for p in headers | sources}
            scanned = set().union(*scans[-1]) if scans else set()
            if info.get("full_selection") and scans and all(p.exists() for p in headers) \
                    and {CT.checked_resolve(p) for p in headers} <= scanned:
                # Unproven configure provenance selects every unit. When every changed
                # header is a direct dependency of some unit, keep to the units whose own
                # scan includes a changed input. A deleted header, or one reached only
                # through a configure copy, keeps the full selection (and its deferral).
                selected = [entry for entry, scan in zip(scoped[label], scans[-1]) if scan & inputs]
            files |= {e["file"] for e in selected}
    return [(label, entry) for label in COMPILERS if label in scoped
            for entry in scoped[label] if entry["file"] in files]


def run(args, root: Path) -> int:
    budget_total, used = budget_seconds(args)
    started = time.monotonic()
    budget = Budget(budget_total, started)
    CT._ACTIVE_BUDGET = budget
    summary = {"status": "failed"}
    try:
        if used is not None:
            budget.log(f"{used:.0f}s of the job already used; time budget {budget_total:g}s")
        if budget_total <= 0:
            raise CT.BudgetExceeded("the job's own setup used the time left before its timeout")
        if not 1 <= args.jobs <= 4:
            raise RatchetError("--jobs must be between 1 and 4")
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
        for label in COMPILERS:
            directory = getattr(args, label + "_build_dir")
            if directory is not None:
                databases[label] = CT.read_database(root, CT.checked_resolve(root / directory))
                if not databases[label]:
                    raise RatchetError(f"empty {label} compile database")
        if not databases:
            raise RatchetError("pass --gcc-build-dir and/or --clang-build-dir")
        units = select_units(args, root, budget, databases)
        budget.log(f"{len(units)} compiler-unit pairs: "
                   + ", ".join(f"{label} {sum(1 for l, _ in units if l == label)}" for label in databases))
        if len(units) > args.max_pairs and not (args.all or args.tu or args.shrink_only):
            summary.update(status="deferred", selected_pairs=len(units), max_pairs=args.max_pairs)
            print(f"strict ratchet deferred: the selection is {len(units)} compiler-unit pairs, above the "
                  f"limit of {args.max_pairs}; it was not analyzed. Run tools/ci/strict_ratchet.py --all "
                  "(about an hour at two jobs) or name units with --tu to check it.")
            return 0
        results = budget.map("strict", lambda unit: analyze_entry(root, unit[1], unit[0]), units, args.jobs,
                             lambda index, unit: f"{unit[0]}:{CT.unit_name(root, unit[1], index)}")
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
            print(f"strict ratchet: {len(errors)} violation(s) over {len(analyzed)} compiler-unit pairs",
                  file=sys.stderr)
            return EXIT_VIOLATION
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
                                 + "\n")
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
    parser.add_argument("--max-pairs", type=positive_count, default=DEFAULT_MAX_PAIRS,
                        help="defer, by name, a diff selection above this many compiler-unit pairs")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--time-budget-seconds", type=positive_seconds, default=DEFAULT_BUDGET_SECONDS)
    parser.add_argument("--job-started-epoch", type=positive_seconds)
    parser.add_argument("--summary-file", type=Path)
    args = parser.parse_args(argv)
    if args.all and args.tu:
        parser.error("--all and --tu are exclusive")
    try:
        root = CT.checked_resolve(args.root)
        PurePosixPath(args.baseline)
        if Path(args.baseline).is_absolute() or ".." in Path(args.baseline).parts:
            raise RatchetError("--baseline must be a checkout-relative path")
        return run(args, root)
    except (ValueError, OSError) as error:
        print(f"strict ratchet: {error}", file=sys.stderr)
        return EXIT_ERROR


if __name__ == "__main__":
    sys.exit(main())
