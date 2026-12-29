#!/usr/bin/env python3
"""Measure compiler-cache cacheability and compare cold and warm objects.

``report`` turns ``ccache --print-stats`` (and, when a log file is available,
the ccache log) into a step summary that names every reason a compile was not
cacheable. ``snapshot`` and ``compare`` hash object files from two builds so a
cache hit can be shown to reproduce the object a miss produced.

The report never fails a build by default: it is a measurement. Pass
``--fail-above`` to turn the share threshold into a failing exit status.

``cleanups`` warns when ccache evicted entries while the build ran. A lane
whose cap is smaller than the restored cache plus one build's misses evicts
objects it needs later in the same build, so its hit rate collapses and the
build can exceed the job limit.
It never fails a build either.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from typing import Iterable, Mapping

# Classifications derived from ccache 4.9.1's --show-log-stats -vv output and
# --print-stats IDs (see https://ccache.dev/manual/4.9.1.html#_cache_statistics).
# Also include unsupported_source_encoding from ccache 4.14.1 (issue #2012):
# https://github.com/ccache/ccache/blob/v4.14.1/src/ccache/core/statistics.cpp
# Errors count toward total calls, but are not "Uncacheable calls".
UNCACHEABLE_REASONS = {
    "autoconf_test": "Autoconf compile/link",
    "bad_compiler_arguments": "Bad compiler arguments",
    "called_for_link": "Called for linking",
    "called_for_preprocessing": "Called for preprocessing",
    "compile_failed": "Compilation failed",
    "compiler_produced_empty_output": "Compiler produced empty output",
    "compiler_produced_no_output": "Compiler output file missing",
    "compiler_produced_stdout": "Compiler produced stdout",
    "could_not_use_modules": "Could not use modules",
    "could_not_use_precompiled_header": "Could not use precompiled header",
    "disabled": "Disabled",
    "multiple_source_files": "Multiple source files",
    "no_input_file": "No input file",
    "output_to_stdout": "Output to stdout",
    "preprocessor_error": "Preprocessing failed",
    "recache": "Forced recache",
    "unsupported_code_directive": "Unsupported code directive",
    "unsupported_compiler_option": "Unsupported compiler option",
    "unsupported_environment_variable": "Unsupported environment variable",
    "unsupported_source_encoding": "Unsupported source encoding",
    "unsupported_source_language": "Unsupported source language",
}
ERROR_REASONS = {
    "bad_input_file": "Could not read or parse input file",
    "bad_output_file": "Could not write to output file",
    "compiler_check_failed": "Compiler check failed",
    "could_not_find_compiler": "Could not find compiler",
    "error_hashing_extra_file": "Error hashing extra file",
    "internal_error": "Internal error",
    "missing_cache_file": "Missing cache file",
    "modified_input_file": "Input file modified during compilation",
}
# The two reasons issue 671 set out to remove; they are always named in the
# report, even at zero, so a regression is visible without reading the table.
WATCHED_REASONS = ("could_not_use_precompiled_header", "unsupported_compiler_option")
HIT_COUNTERS = ("direct_cache_hit", "preprocessed_cache_hit")
MISS_COUNTERS = ("cache_miss",)
OBJECT_SUFFIXES = (".obj", ".o")

_LOG_LINE = re.compile(r"^\[[^\]\s]+\s+(\d+)\s*\]\s+(.*)$")
_UNSUPPORTED_OPTION = re.compile(r"^Compiler option (.+) is unsupported(?:\s|$)")
_INPUT_FILE = re.compile(r"^Detected input file: (.+)$")
_STARTED = re.compile(r"^=== CCACHE .+ STARTED ={3,}$")


def parse_print_stats(text: str) -> dict[str, int]:
    """Parse the tab-separated ``ccache --print-stats`` output."""
    counters: dict[str, int] = {}
    for line in text.splitlines():
        key, separator, raw = line.partition("\t")
        if not separator:
            continue
        try:
            counters[key.strip()] = int(raw.strip())
        except ValueError:
            continue
    return counters


def summarize(counters: Mapping[str, int]) -> dict:
    hits = sum(counters.get(name, 0) for name in HIT_COUNTERS)
    misses = sum(counters.get(name, 0) for name in MISS_COUNTERS)
    reasons = {name: counters.get(name, 0) for name in UNCACHEABLE_REASONS}
    error_reasons = {name: counters.get(name, 0) for name in ERROR_REASONS}
    uncacheable = sum(reasons.values())
    errors = sum(error_reasons.values())
    total = hits + misses + uncacheable + errors
    return {
        "hits": hits,
        "misses": misses,
        "cacheable": hits + misses,
        "uncacheable": uncacheable,
        "errors": errors,
        "total": total,
        "uncacheable_percent": (100.0 * uncacheable / total) if total else 0.0,
        "reasons": reasons,
        "error_reasons": error_reasons,
    }


def parse_log(lines: Iterable[str]) -> dict:
    """Attribute unsupported options, PCH and preprocessing failures to the input file.

    Events can precede the source. Keep a source slot per invocation and resolve
    events after reading it; a start marker separates invocations reusing a PID.
    """
    # Each shared slot holds exactly one source, even when many events refer to it.
    inputs: dict[str, list[str]] = {}
    events: list[tuple[str | None, list[str]]] = []
    options: dict[str, list[str]] = {}
    pch_inputs: list[str] = []
    failed: list[list[str]] = []
    for line in lines:
        match = _LOG_LINE.match(line.rstrip("\r\n"))
        if not match:
            continue
        pid, message = match.groups()
        if _STARTED.match(message):
            inputs[pid] = ["?"]
            continue
        found = _INPUT_FILE.match(message)
        if found:
            inputs.setdefault(pid, ["?"])[0] = found.group(1)
            continue
        found = _UNSUPPORTED_OPTION.match(message)
        if found:
            events.append((found.group(1), inputs.setdefault(pid, ["?"])))
            continue
        if message == "Result: could_not_use_precompiled_header":
            events.append((None, inputs.setdefault(pid, ["?"])))
        elif message == "Result: preprocessor_error":
            failed.append(inputs.setdefault(pid, ["?"]))
    for option, source in events:
        if option is None:
            pch_inputs.append(source[0])
        else:
            options.setdefault(option, []).append(source[0])
    parsed = {"unsupported_options": options, "pch_inputs": pch_inputs}
    if failed:
        parsed["preprocessor_inputs"] = [source[0] for source in failed]
    return parsed


def render_markdown(label: str, summary: Mapping, log: Mapping | None, max_percent: float,
                    sample_limit: int = 5) -> str:
    out = [f"### Compiler cache: {label}", ""]
    total = summary["total"]
    if total == 0:
        out.append("No cacheable, uncacheable or error compiler calls were recorded.")
        out.append("")
        return "\n".join(out)
    out.append(f"- Hits: {summary['hits']}, misses: {summary['misses']}, "
               f"uncacheable: {summary['uncacheable']}, errors: {summary['errors']} of {total} calls")
    out.append(f"- Uncacheable share: {summary['uncacheable_percent']:.2f}% "
               f"(acceptance: below {max_percent:g}%)")
    out.append("")
    out.append("| Uncacheable reason | Calls |")
    out.append("| --- | ---: |")
    for name, count in summary["reasons"].items():
        if count or name in WATCHED_REASONS:
            out.append(f"| {UNCACHEABLE_REASONS[name]} (`{name}`) | {count} |")
    out.append("")
    if summary["errors"]:
        out.extend(["| Error reason | Calls |", "| --- | ---: |"])
        for name, count in summary["error_reasons"].items():
            if count:
                out.append(f"| {ERROR_REASONS[name]} (`{name}`) | {count} |")
        out.append("")
    if log is not None:
        options = log["unsupported_options"]
        if options:
            out.append("Unsupported compiler options (by occurrence):")
            out.append("")
            for option, sources in sorted(options.items(), key=lambda item: (-len(item[1]), item[0])):
                examples = ", ".join(f"`{source}`" for source in sources[:sample_limit])
                out.append(f"- `{option}`: {len(sources)} calls, e.g. {examples}")
            out.append("")
        if log["pch_inputs"]:
            examples = ", ".join(f"`{source}`" for source in log["pch_inputs"][:sample_limit])
            out.append(f"Could not use precompiled header: {len(log['pch_inputs'])} calls, e.g. {examples}")
            out.append("")
        if log.get("preprocessor_inputs"):
            sources = log["preprocessor_inputs"]
            examples = ", ".join(f"`{source}`" for source in sources[:sample_limit])
            out.append(f"Preprocessing failed: {len(sources)} calls, e.g. {examples}")
            out.append("")
    return "\n".join(out)


def _read_stats(args: argparse.Namespace) -> str:
    if args.stats_file:
        return Path(args.stats_file).read_text(encoding="utf-8")
    result = subprocess.run([args.ccache, "--print-stats"], capture_output=True, text=True,
                            encoding="utf-8", check=False)
    if result.returncode != 0:
        raise SystemExit(f"{args.ccache} --print-stats failed: {result.stderr.strip()}")
    return result.stdout


def command_report(args: argparse.Namespace) -> int:
    summary = summarize(parse_print_stats(_read_stats(args)))
    log = None
    log_path = args.log or os.environ.get("CCACHE_LOGFILE")
    if log_path and Path(log_path).is_file():
        with open(log_path, encoding="utf-8", errors="replace") as handle:
            log = parse_log(handle)
    markdown = render_markdown(args.label, summary, log, args.max_uncacheable_percent)
    print(markdown)
    destination = args.summary or os.environ.get("GITHUB_STEP_SUMMARY")
    if destination:
        with open(destination, "a", encoding="utf-8") as handle:
            handle.write(markdown + "\n")
    over = summary["total"] > 0 and summary["uncacheable_percent"] >= args.max_uncacheable_percent
    if over:
        print(f"::warning::{args.label}: {summary['uncacheable_percent']:.2f}% of compiler calls are "
              f"uncacheable (limit {args.max_uncacheable_percent:g}%)")
    return 1 if over and args.fail_above else 0


def cleanup_warning(label: str, counters: Mapping[str, int]) -> str | None:
    """Return a warning annotation when ccache evicted entries since ``ccache -z``."""
    cleanups = counters.get("cleanups_performed", 0)
    if cleanups <= 0:
        return None
    size_mb = counters.get("cache_size_kibibyte", 0) * 1024 / 1_000_000
    cap_mb = counters.get("max_cache_size_kibibyte", 0) * 1024 / 1_000_000
    return (f"::warning::{label}: ccache ran {cleanups} cleanups during this build "
            f"({size_mb:.0f} MB of the {cap_mb:.0f} MB cap). The cache evicts entries "
            "this build or the next one needs; raise CCACHE_MAXSIZE to twice one full build.")


def command_cleanups(args: argparse.Namespace) -> int:
    message = cleanup_warning(args.label, parse_print_stats(_read_stats(args)))
    if message:
        print(message)
    return 0


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def snapshot_objects(root: Path) -> dict[str, str]:
    """Hash every object under ``root``, keyed by its root-relative POSIX path."""
    objects: dict[str, str] = {}
    for path in sorted(root.rglob("*")):
        if path.suffix.lower() in OBJECT_SUFFIXES and path.is_file():
            objects[path.relative_to(root).as_posix()] = sha256_file(path)
    return objects


def compare_objects(before: Mapping[str, str], after: Mapping[str, str],
                    samples: Iterable[str] = ()) -> dict:
    """Compare two snapshots; ``samples`` are case-insensitive path fragments.

    With samples, the first sorted object present in both snapshots matching
    each fragment is compared; a fragment matching nothing is a failure.
    Without samples every object is compared and any one-sided object fails.
    """
    problems: list[str] = []
    compared: dict[str, bool] = {}
    samples = list(samples)
    if samples:
        shared = sorted(set(before) & set(after))
        for fragment in samples:
            needle = fragment.lower()
            match = next((name for name in shared if needle in name.lower()), None)
            if match is None:
                problems.append(f"sample {fragment!r} matches no object present in both builds")
            else:
                compared[match] = before[match] == after[match]
    else:
        for name in sorted(set(before) | set(after)):
            if name not in before or name not in after:
                problems.append(f"{name} exists in only one build")
            else:
                compared[name] = before[name] == after[name]
        if not compared:
            problems.append("no objects were compared")
    differing = sorted(name for name, same in compared.items() if not same)
    problems.extend(f"{name} differs between the builds" for name in differing)
    return {"compared": sorted(compared), "differing": differing, "problems": problems}


def command_snapshot(args: argparse.Namespace) -> int:
    root = Path(args.root)
    objects = snapshot_objects(root)
    if not objects:
        print("no object files found under the build root", file=sys.stderr)
        return 1
    Path(args.out).write_text(json.dumps({"schema": 1, "objects": objects}, indent=1, sort_keys=True) + "\n",
                              encoding="utf-8")
    print(f"hashed {len(objects)} objects")
    return 0


def _load_snapshot(path: str) -> dict[str, str]:
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if data.get("schema") != 1 or not isinstance(data.get("objects"), dict):
        raise SystemExit(f"{path} is not an object snapshot")
    return data["objects"]


def command_compare(args: argparse.Namespace) -> int:
    result = compare_objects(_load_snapshot(args.cold), _load_snapshot(args.warm), args.sample)
    for name in result["compared"]:
        print(f"{'DIFFERENT' if name in result['differing'] else 'identical'} {name}")
    for problem in result["problems"]:
        print(f"problem: {problem}", file=sys.stderr)
    return 1 if result["problems"] else 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    report = commands.add_parser("report", help="summarize uncacheable compiler calls")
    report.add_argument("--label", required=True, help="lane name shown in the summary")
    report.add_argument("--ccache", default="ccache")
    report.add_argument("--stats-file", help="read --print-stats output from a file")
    report.add_argument("--log", help="ccache log file (default: CCACHE_LOGFILE)")
    report.add_argument("--summary", help="append markdown here (default: GITHUB_STEP_SUMMARY)")
    report.add_argument("--max-uncacheable-percent", type=float, default=5.0)
    report.add_argument("--fail-above", action="store_true")
    report.set_defaults(handler=command_report)

    cleanups = commands.add_parser("cleanups", help="warn when ccache evicted entries during the build")
    cleanups.add_argument("--label", required=True, help="lane name shown in the warning")
    cleanups.add_argument("--ccache", default="ccache")
    cleanups.add_argument("--stats-file", help="read --print-stats output from a file")
    cleanups.set_defaults(handler=command_cleanups)

    snapshot = commands.add_parser("snapshot", help="hash every object under a build root")
    snapshot.add_argument("--root", required=True)
    snapshot.add_argument("--out", required=True)
    snapshot.set_defaults(handler=command_snapshot)

    compare = commands.add_parser("compare", help="compare a cold and a warm object snapshot")
    compare.add_argument("cold")
    compare.add_argument("warm")
    compare.add_argument("--sample", action="append", default=[],
                         help="path fragment selecting one object to compare (repeatable)")
    compare.set_defaults(handler=command_compare)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    return args.handler(args)


if __name__ == "__main__":
    sys.exit(main())
