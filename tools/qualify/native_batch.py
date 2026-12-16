#!/usr/bin/env python3
"""One entry point for the native evidence batch: plan, run, collect, confirm.

    python3 -B -I tools/qualify/native_batch.py plan --dry-run --platform all --out DRY
    python3 -B -I tools/qualify/native_batch.py plan --inputs INPUTS --out PLAN
    python3 -B -I tools/qualify/native_batch.py run --plan PLAN --lane LANE --bindings LOCAL --out RUN
    python3 -B -I tools/qualify/native_batch.py collect --plan PLAN --roots ROOTS --out REVIEW
    python3 -B -I tools/qualify/native_batch.py confirm --review REVIEW --approval APPROVAL --out SIGNED

`--out` names a directory for `plan` (holding `plan.json`); `--plan` accepts that
directory or the file. Exit codes: 0 complete, 1 failure or invalid evidence,
2 usage, 3 incomplete or awaiting review. Reason codes and partial output are kept
on every nonzero exit. Nothing here starts a process in dry-run, and nothing
raises a timeout.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path
from typing import Any, Sequence

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import native_manifest  # noqa: E402
import native_plan  # noqa: E402
import native_process  # noqa: E402
from native_plan import (  # noqa: E402
    IncompleteCampaign, NativeBatchError, Plan, atomic_write_bytes, canonical_bytes, loads_strict)

READINESS_SCHEMA = "luminumbra.native_dry_readiness.v1"
EXIT_OK, EXIT_INVALID, EXIT_USAGE, EXIT_INCOMPLETE = 0, 1, 2, 3


def _emit(value: Any, stream: Any = None) -> None:
    (stream or sys.stdout).write(canonical_bytes(value).decode("utf-8"))


def _fail(error: NativeBatchError, code: int) -> int:
    _emit({"error": error.reason, "message": str(error)}, sys.stderr)
    return code


def _read_json(path: str) -> Any:
    return loads_strict(Path(path).read_bytes())


def _fresh_directory(path: str) -> Path:
    target = Path(path)
    if target.exists() and (not target.is_dir() or any(target.iterdir())):
        raise native_plan.PlanError("stale-output", target.name)
    target.mkdir(parents=True, exist_ok=True)
    return target


def _plan_path(path: str) -> Path:
    target = Path(path)
    return target / "plan.json" if target.is_dir() else target


# --------------------------------------------------------------------------
# plan
# --------------------------------------------------------------------------

def merged_dry_inputs(names: Sequence[str]) -> tuple[dict, dict]:
    """Union of every family's fixture inputs, plus the fixtures keyed by family."""
    lanes: dict[str, dict] = {}
    families: dict[str, Any] = {}
    fixtures: dict[str, dict] = {}
    for name in names:
        fixture = native_plan.load_family(name).dry_fixtures()
        fixtures[name] = fixture
        for lane, record in fixture["inputs"]["lanes"].items():
            merged = lanes.setdefault(lane, {"platform": record["platform"], "roles": {}})
            merged["roles"].update(record["roles"])
        families.update(fixture["inputs"].get("families", {}))
    inputs = {"schema": native_plan.INPUTS_SCHEMA, "candidate": native_plan.ZERO_SHA,
              "lanes": lanes, "families": families}
    return inputs, fixtures


def check_dry_contracts(plan: Plan, fixtures: dict[str, dict]) -> dict:
    """Run each family's observe and reduce on its fixtures: positive must pass, broken must not."""
    report: dict[str, Any] = {}
    for name, fixture in sorted(fixtures.items()):
        module = native_plan.load_family(name)
        jobs = {job.id: job for job in plan.jobs if job.family == name}

        def evaluate(files_by_job: dict[str, dict[str, bytes]]) -> dict[str, str]:
            observed = {}
            for job_id, files in files_by_job.items():
                observed[job_id] = native_plan.validate_observations(module.observe(jobs[job_id], files), job_id)
            for job_id in jobs:
                if job_id not in observed:
                    continue
            states = module.reduce(plan, observed)["jobs"]
            for state in states.values():
                if state not in native_plan.STATES:
                    raise native_plan.PlanError("bad-reduced-state", name)
            return states

        positive = evaluate({job_id: dict(files) for job_id, files in fixture["files"].items()})
        broken = {}
        for case in fixture["broken"]:
            states = evaluate({case["job"]: dict(case["files"])})
            broken[case["name"]] = states.get(case["job"], "blocked")
        report[name] = {"broken": broken, "positive": positive,
                        "ok": all(state == "pass" for state in positive.values())
                              and all(state != "pass" for state in broken.values())}
    return report


def command_plan(args: argparse.Namespace) -> int:
    if args.dry_run == bool(args.inputs):
        raise native_plan.PlanError("usage", "plan needs exactly one of --dry-run and --inputs")
    if args.dry_run:
        names = native_plan.available_families()
        inputs, fixtures = merged_dry_inputs(names)
        with native_plan.no_processes():
            plan = native_plan.build_plan(inputs, mode="dry", families=names, required_families=(),
                                          platform=args.platform, only=args.only)
            report = check_dry_contracts(plan, {name: fixtures[name] for name in fixtures
                                                if any(job.family == name for job in plan.jobs)})
        out = _fresh_directory(args.out)
        atomic_write_bytes(out / "plan.json", plan.to_bytes(), exclusive=True)
        readiness = {"schema": READINESS_SCHEMA, "plan_sha256": plan.digest, "families": report,
                     "missing_families": sorted(set(native_plan.CAMPAIGN_FAMILIES)
                                                - set(native_plan.available_families())),
                     "native_pass_possible": False}
        atomic_write_bytes(out / "readiness.json", canonical_bytes(readiness), exclusive=True)
        _emit({"plan_sha256": plan.digest, "ok": all(item["ok"] for item in report.values())})
        return EXIT_OK if all(item["ok"] for item in report.values()) else EXIT_INVALID
    if args.only:
        raise native_plan.PlanError("only-refused-for-native", "--only selects dry-run subtrees only")
    plan = native_plan.build_plan(_read_json(args.inputs), mode="native", platform=args.platform)
    out = _fresh_directory(args.out)
    atomic_write_bytes(out / "plan.json", plan.to_bytes(), exclusive=True)
    _emit({"plan_sha256": plan.digest, "jobs": len(plan.jobs)})
    return EXIT_OK


# --------------------------------------------------------------------------
# run, collect, confirm
# --------------------------------------------------------------------------

def command_run(args: argparse.Namespace) -> int:
    plan = Plan.load(_plan_path(args.plan).read_bytes())
    bindings = native_process.Bindings.load(args.bindings)
    shards = [args.shard] if args.shard else sorted(plan.document["shards"].get(args.lane, {}))
    if not shards:
        raise native_plan.PlanError("unknown-lane", args.lane)
    statuses: dict[str, str] = {}
    for shard in shards:
        statuses.update(native_process.run_lane(plan, args.lane, shard, args.out, bindings))
    _emit({"lane": args.lane, "statuses": statuses})
    values = set(statuses.values())
    if values & {"failed", "timeout", "exception"}:
        return EXIT_INVALID
    return EXIT_OK if values <= {"completed"} else EXIT_INCOMPLETE


def command_collect(args: argparse.Namespace) -> int:
    plan = Plan.load(_plan_path(args.plan).read_bytes())
    roots = _read_json(args.roots)
    decisions = _read_json(args.decisions) if args.decisions else None
    manifest = native_manifest.collect_bundle(plan, roots, args.out, decisions=decisions)
    _emit({"verdict": manifest["verdict"], "invalid": manifest["invalid"],
           "issues": {name: result["state"] for name, result in manifest["issues"].items()}})
    return manifest["verdict"]["exit_code"]


def command_confirm(args: argparse.Namespace) -> int:
    signoff, code = native_manifest.sign_bundle(args.review, _read_json(args.approval), args.out)
    _emit({"verdict": signoff["verdict"], "approved_issues": signoff["approved_issues"]})
    return code


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="native_batch.py", description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    plan = commands.add_parser("plan")
    plan.add_argument("--dry-run", action="store_true")
    plan.add_argument("--inputs")
    plan.add_argument("--platform", choices=("all", "linux", "windows"), default="all")
    plan.add_argument("--only")
    plan.add_argument("--out", required=True)
    plan.set_defaults(handler=command_plan)
    run = commands.add_parser("run")
    run.add_argument("--plan", required=True)
    run.add_argument("--lane", required=True)
    run.add_argument("--shard")
    run.add_argument("--bindings", required=True)
    run.add_argument("--out", required=True)
    run.set_defaults(handler=command_run)
    collect = commands.add_parser("collect")
    collect.add_argument("--plan", required=True)
    collect.add_argument("--roots", required=True)
    collect.add_argument("--decisions")
    collect.add_argument("--out", required=True)
    collect.set_defaults(handler=command_collect)
    confirm = commands.add_parser("confirm")
    confirm.add_argument("--review", required=True)
    confirm.add_argument("--approval", required=True)
    confirm.add_argument("--out", required=True)
    confirm.set_defaults(handler=command_confirm)
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    try:
        args = build_parser().parse_args(argv)
    except SystemExit as stop:
        return EXIT_USAGE if stop.code else EXIT_OK
    try:
        return args.handler(args)
    except IncompleteCampaign as error:
        return _fail(error, EXIT_INCOMPLETE)
    except NativeBatchError as error:
        return _fail(error, EXIT_USAGE if error.reason == "usage" else EXIT_INVALID)
    except (OSError, ValueError) as error:
        _emit({"error": "io-error", "message": type(error).__name__}, sys.stderr)
        return EXIT_INVALID


if __name__ == "__main__":
    sys.exit(main())
