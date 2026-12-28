#!/usr/bin/env python3
"""One entry point for finding out where time goes: record, report, compare, check, frames.

    python3 tools/perf/profile.py scenarios
    python3 tools/perf/profile.py record session-host-alone --server PATH/luminumbra_server_app
    python3 tools/perf/profile.py report --profile OUT/profile.json
    python3 tools/perf/profile.py selftest

docs/profiling.md says which layer answers which question and how to add a scenario.
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from profkit import DOCUMENT_SCHEMA, check, clientruns, compare, environment, frames, names, record as recorder, report, scenarios  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
EXIT_UNEVALUATED = 3


def _out_dir(args: argparse.Namespace, scenario: str) -> Path:
    if args.out_dir:
        return Path(args.out_dir)
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    return REPO / "build" / "profile" / f"{scenario}-{stamp}"


def _binaries(args: argparse.Namespace) -> dict[str, Path]:
    found = {}
    for kind in ("server", "planted"):
        value = getattr(args, kind, None)
        if value:
            found[kind] = Path(value).resolve()
    return found


def command_scenarios(args: argparse.Namespace) -> int:
    catalogue = scenarios.load()
    for name, scenario in sorted(catalogue["scenarios"].items()):
        params = ", ".join(f"{key}={value}" for key, value in scenario.get("params", {}).items())
        print(f"{name}\n    {scenario['description']}\n    binary: {scenario['binary']}; params: {params}")
    for name, recipe in sorted(clientruns.recipes(catalogue).items()):
        params = ", ".join(f"{key}={value}" for key, value in recipe.get("params", {}).items())
        print(f"{name}  (client run on the graphics host; `frames --print-commands {name}` prints it)\n    "
              f"{recipe['description']}\n    params: {params}")
    return 0


def command_record(args: argparse.Namespace) -> int:
    out_dir = _out_dir(args, args.scenario)
    try:
        document = recorder.record(
            args.scenario, out_dir=out_dir, binaries=_binaries(args), source=Path(args.source).resolve(),
            overrides=scenarios.parse_params(args.param), perf_path=args.perf, keep_raw=args.keep_raw,
            build_type=args.build_type, compiler=args.compiler, profile=not args.no_profile,
            frequency=args.frequency, timeout_s=args.timeout)
    except scenarios.ScenarioError as error:
        print(f"profile: {error}", file=sys.stderr)
        return 2
    path = recorder.save(document, out_dir)
    flames = report.write_flames(document, out_dir)
    text = report.render_text(document)
    (out_dir / "summary.txt").write_text(text, encoding="utf-8")
    print(text)
    print(f"document: {path}")
    for flame in flames:
        print(f"flame graph: {flame}")
    return {"evaluated": 0, "unevaluated": EXIT_UNEVALUATED}.get(document["status"], 1)


def command_report(args: argparse.Namespace) -> int:
    if args.profile:
        document = json.loads(Path(args.profile).read_text(encoding="utf-8"))
        if document.get("schema") != DOCUMENT_SCHEMA:
            print("profile: not a profile document", file=sys.stderr)
            return 2
        out_dir = Path(args.out_dir) if args.out_dir else Path(args.profile).parent
    else:
        if not args.perf_script and not args.markers:
            print("profile: report needs --profile, or --perf-script and/or --markers", file=sys.stderr)
            return 2
        out_dir = Path(args.out_dir or ".")
        document = recorder.document_from_files(
            args.name, Path(args.perf_script) if args.perf_script else None,
            Path(args.markers) if args.markers else None, args.frequency, tuple(args.exclude or ()))
    out_dir.mkdir(parents=True, exist_ok=True)
    text = report.render_text(document)
    (out_dir / "summary.txt").write_text(text, encoding="utf-8")
    print(text)
    for flame in report.write_flames(document, out_dir):
        print(f"flame graph: {flame}")
    if not args.profile:
        (out_dir / "profile.json").write_text(json.dumps(document, indent=1) + "\n", encoding="utf-8")
    return 0


def command_frames(args: argparse.Namespace) -> int:
    if args.print_commands:
        try:
            print(clientruns.powershell(scenarios.load(), args.print_commands, scenarios.parse_params(args.param)), end="")
        except scenarios.ScenarioError as error:
            print(f"profile: {error}", file=sys.stderr)
            return 2
        return 0
    if bool(args.logs) == bool(args.benchmark):
        print("profile: frames needs exactly one of --logs DIR, --benchmark FILE.json, or --print-commands NAME", file=sys.stderr)
        return 2
    try:
        capture = frames.read_logs(Path(args.logs)) if args.logs else frames.read_benchmark(Path(args.benchmark))
    except frames.FramesError as error:
        print(f"profile: {error}", file=sys.stderr)
        return 2
    explicit = Path(args.build_record) if args.build_record else None
    record = environment.find_build_record(Path(args.logs) if args.logs else Path(args.benchmark).resolve().parent, explicit)
    if explicit is not None and not record:
        print(f"profile: no compiler or build type could be read from --build-record {explicit} "
              "(expected performance-build.json from the build directory, or a directory holding one)", file=sys.stderr)
        return 2
    document = frames.build_document(
        capture, name=args.name, commit=args.commit, build_type=args.build_type, compiler=args.compiler, cpu=args.cpu,
        load_busy_pct=args.load_busy_pct, quiet=True if args.quiet else (None if args.load_busy_pct is None else False),
        params=scenarios.parse_params(args.param), build_record=record)
    out_dir = _out_dir(args, args.name)
    out_dir.mkdir(parents=True, exist_ok=True)
    path = out_dir / "profile.json"
    path.write_text(json.dumps(document, indent=1) + "\n", encoding="utf-8")
    text = report.render_text(document)
    (out_dir / "summary.txt").write_text(text, encoding="utf-8")
    print(text)
    print(f"document: {path}")
    for flame in report.write_flames(document, out_dir):
        print(f"flame graph: {flame}")
    return {"evaluated": 0, "unevaluated": EXIT_UNEVALUATED}.get(document["status"], 1)


def command_check(args: argparse.Namespace) -> int:
    try:
        budgets = json.loads(Path(args.budgets).read_text(encoding="utf-8"))
        documents = [json.loads(Path(path).read_text(encoding="utf-8")) for path in args.profile]
        result = check.evaluate(budgets, documents)
    except (OSError, ValueError) as error:  # BudgetError and JSON errors are ValueErrors
        print(f"profile: {error}", file=sys.stderr)
        return 2
    text = check.render_text(result)
    print(text)
    if args.out:
        Path(args.out).write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8")
    return check.exit_code(result)


def command_compare(args: argparse.Namespace) -> int:
    out_dir = _out_dir(args, f"compare-{args.scenario}")
    try:
        document = compare.compare_binaries(
            args.scenario, Path(args.a).resolve(), Path(args.b).resolve(), out_dir=out_dir,
            source=Path(args.source).resolve(), pairs=args.pairs,
            overrides_a=scenarios.parse_params(args.param) | scenarios.parse_params(args.param_a),
            overrides_b=scenarios.parse_params(args.param) | scenarios.parse_params(args.param_b),
            min_effect=args.min_effect / 100.0, label_a=args.label_a, label_b=args.label_b,
            build_type=args.build_type, compiler=args.compiler, process=args.process, timeout_s=args.timeout)
    except (scenarios.ScenarioError, KeyError) as error:
        print(f"profile: {error}", file=sys.stderr)
        return 2
    path = out_dir / "compare.json"
    path.write_text(json.dumps(document, indent=1) + "\n", encoding="utf-8")
    text = compare.render_text(document)
    (out_dir / "compare.txt").write_text(text, encoding="utf-8")
    print(text)
    print(f"document: {path}")
    return {"evaluated": 0, "unevaluated": EXIT_UNEVALUATED}.get(document["status"], 1)


def command_selftest(args: argparse.Namespace) -> int:
    from profkit import selftest
    return selftest.run(args, REPO)


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = root.add_subparsers(dest="command", required=True)
    commands.add_parser("scenarios", help="list the scenarios").set_defaults(run=command_scenarios)

    rec = commands.add_parser("record", help="run a scenario under the sampler and write a profile")
    rec.add_argument("scenario")
    rec.add_argument("--server", help="path to luminumbra_server_app (copy it first if a build may change it)")
    rec.add_argument("--planted", help="path to the self-test program (selftest-planted scenario)")
    rec.add_argument("--source", default=str(REPO), help="tree holding data/common and worlds/atlas/presets")
    rec.add_argument("--out-dir")
    rec.add_argument("--param", action="append", metavar="NAME=VALUE", help="override a scenario parameter")
    rec.add_argument("--perf", help="perf binary (default: find a working one)")
    rec.add_argument("--frequency", type=int, help="samples per second (default: scenario)")
    rec.add_argument("--timeout", type=int, help="seconds before the run is interrupted")
    rec.add_argument("--build-type", help="record the build type when the binary does not say")
    rec.add_argument("--compiler", help="record the compiler when the binary does not say")
    rec.add_argument("--no-profile", action="store_true", help="step timing and CPU time only; no sampler")
    rec.add_argument("--keep-raw", action="store_true", help="keep perf.data and the script text")
    rec.set_defaults(run=command_record)

    rep = commands.add_parser("report", help="summary and flame graphs from a profile or raw files")
    rep.add_argument("--profile", help="a profile.json written by record")
    rep.add_argument("--perf-script", help="`perf script` text (see profkit/perfscript.py)")
    rep.add_argument("--markers", help="step marker file (LUMINUMBRA_STEP_MARKERS)")
    rep.add_argument("--name", default="imported", help="scenario name for raw imports")
    rep.add_argument("--frequency", type=int, default=499)
    rep.add_argument("--exclude", action="append", metavar="FUNCTION",
                     help="(raw files) leave out samples under this function, to see past a known cost")
    rep.add_argument("--out-dir")
    rep.set_defaults(run=command_report)

    cmp_ = commands.add_parser("compare", help="alternate runs of two builds; CPU time, with a confidence verdict")
    cmp_.add_argument("scenario")
    cmp_.add_argument("--a", required=True, help="binary of build A (the baseline)")
    cmp_.add_argument("--b", required=True, help="binary of build B (the change)")
    cmp_.add_argument("--label-a", default="A")
    cmp_.add_argument("--label-b", default="B")
    cmp_.add_argument("--pairs", type=int, default=8, help="alternating A/B pairs (at least 6 for a verdict)")
    cmp_.add_argument("--min-effect", type=float, default=5.0,
                      help="percent: a difference this size must be ruled out before 'noise' is claimed")
    cmp_.add_argument("--process", help="which process of the scenario to measure (default: first)")
    cmp_.add_argument("--source", default=str(REPO))
    cmp_.add_argument("--out-dir")
    cmp_.add_argument("--param", action="append", metavar="NAME=VALUE", help="scenario parameter for both builds")
    cmp_.add_argument("--param-a", action="append", metavar="NAME=VALUE", help="scenario parameter for A only")
    cmp_.add_argument("--param-b", action="append", metavar="NAME=VALUE", help="scenario parameter for B only")
    cmp_.add_argument("--timeout", type=int)
    cmp_.add_argument("--build-type")
    cmp_.add_argument("--compiler")
    cmp_.set_defaults(run=command_compare)

    fr = commands.add_parser("frames", help="client frames: per-frame CPU zones and GPU pass timers, p50/p95/p99 and the slowest frames")
    fr.add_argument("--logs", help="a client logs/ directory written with --frame-attribution-csv and --gpu-pass-timing")
    fr.add_argument("--benchmark", help="a render benchmark artifact (schema v3 or v4)")
    fr.add_argument("--print-commands", metavar="RUN", help="print the PowerShell for a client run on the graphics host (not run here)")
    fr.add_argument("--param", action="append", metavar="NAME=VALUE", help="client-run parameter, or a parameter to record in the document")
    fr.add_argument("--name", default="client-frames")
    fr.add_argument("--out-dir")
    fr.add_argument("--commit", help="commit the client binary was built from")
    fr.add_argument("--build-type")
    fr.add_argument("--compiler")
    fr.add_argument("--build-record", metavar="FILE_OR_DIR",
                    help="performance-build.json of the client build (or the build directory): compiler and build type are read from it. "
                         "Without it the nearest one at or above the logs directory is used, if there is one")
    fr.add_argument("--cpu", help="CPU of the machine that ran the client")
    fr.add_argument("--load-busy-pct", type=float, help="how busy the machine was before the run (percent)")
    fr.add_argument("--quiet", action="store_true", help="the machine was quiet (the owner booked the window)")
    fr.set_defaults(run=command_frames)

    chk = commands.add_parser("check", help="hot-path budgets: fail deterministically, or say unevaluated")
    chk.add_argument("--budgets", default=str(Path(__file__).resolve().parent / "profile_budgets.json"))
    chk.add_argument("--profile", action="append", required=True, metavar="PROFILE.json",
                     help="a profile document from `record` (repeat it: share rules compare the median of several)")
    chk.add_argument("--out", help="write the result document here")
    chk.set_defaults(run=command_check)

    test = commands.add_parser("selftest", help="prove the tool on a program with planted defects")
    test.add_argument("--out-dir")
    test.add_argument("--perf")
    test.add_argument("--pairs", type=int, default=8, help="alternating pairs for the comparison checks")
    test.set_defaults(run=command_selftest)
    return root


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
