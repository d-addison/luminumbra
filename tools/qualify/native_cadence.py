#!/usr/bin/env python3
"""Native evidence family `cadence`: regional cadence under distant owners.

Part of #136 and #138. Per lane the family contributes:

* `<preset>.<seed>.a<anchors>.r<repeat>` cells: one fresh server `--smoke --sim-budget
  --regional-cadence-workload` process each, run by the `cell` wrapper with a scrubbed
  environment and a bounded log. The artifact is validated by the existing
  `tools/perf/capture_regional_cadence.validate_artifact`. Repeats are separate fresh
  processes, so the 64-anchor proof is a pair of fresh processes like every other cell.
* `gtest.*`: the cadence, water, elapsed-window and reopen native tests.

Reduction compares the repeats of one cell by the canonical digest of the integer
evidence (counters, work traces, hashes). Wall-clock durations are validated for
shape by the producer's validator and are never scored. A pass repeated as the second
pass is refused: repeats must carry distinct run nonces and distinct artifact bytes.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import importlib
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
from native_plan import Job, OutputSpec, PlanError, Recipe  # noqa: E402

FAMILY = "cadence"
ISSUES = (136, 138)
CELL_DEADLINE = 600
CELL_TIMEOUT = 720
CELL_TIMEOUT_SOURCE = ("capture_regional_cadence default cell deadline 600 s, plus 120 s for the "
                       "bounded log drain and artifact write")
GTEST_TIMEOUT = 1500
GTEST_TIMEOUT_SOURCE = "CTest default test timeout 1500 s; these tests set no explicit TIMEOUT"
COMMAND_SCHEMA = "luminumbra.cadence_cell_command.v1"
WATER_CELL_CAP = 4096

GTESTS = {
    "cadence": ("common_tests", (
        "RegionalCadenceIntegration.IntegerPathsMatchIndependentFullRateOracle",
        "RegionalCadenceIntegration.FrozenOwnersRemainByteIdentical",
        "RegionalCadenceIntegration.ReopenPreservesNextDueWindow",
        "RegionalCadenceIntegration.BatchedFramesAbortAndResumePublishOnce",
        "RegionalWaterCadence.GlobalCapIncludesPreparationAndBothSeamEndpoints",
        "RegionalWaterCadence.SealedOwnersConserveVolumeAndRegisters",
        "RegionalWaterCadence.ApprovedRankingSurvivesPermutationAndReload",
        "RegionalWaterCadence.ReopenPreservesCursorDebtAndSealedMass",
        "FoliageFieldPages.ElapsedWindowsMatchIndependentSoilAndIrrigationSteps")),
    "frontier": ("frontier_gates_test", (
        "PlantCoarseGrowth.RegionalWindowsMatchSingleTicksAtCadenceBoundaries",
        "RegionElapsedTicks.LegacyDueFrozenAndZeroWindows")),
}

CELL_CHECKS = {"command_ok": ("eq", 1), "log_ok": ("eq", 1), "artifact_ok": ("eq", 1),
               "water_cells_max": ("le", WATER_CELL_CAP), "anchored_services_min": ("ge", 1),
               "anchored_water_windows_min": ("ge", 1), "control_advance_total": ("eq", 0),
               "control_frozen_samples_min": ("ge", 1)}


def _perf(name: str) -> Any:
    directory = str(HERE.parent / "perf")
    if directory not in sys.path:
        sys.path.insert(0, directory)
    return importlib.import_module(name)


def cell_name(preset: str, seed: str, anchors: int, repeat: int) -> str:
    return f"{preset}.{seed}.a{anchors}.r{repeat}"


# --------------------------------------------------------------------------
# Wrapper: one fresh smoke process
# --------------------------------------------------------------------------

def run_cell(args: argparse.Namespace) -> int:
    capture = _perf("capture_regional_cadence")
    process = _perf("render_runner_process")
    out = Path(args.out)
    server, runtime = Path(args.server), Path(args.runtime)
    workload = capture.matrix([args.preset], [args.seed], capture.MIN_REPEATS, args.ticks, 1, 1,
                              [args.anchors])
    argv = capture.command(server, runtime, out / "cell.json", workload, args.preset, args.seed, args.anchors)
    environment = {key: value for key, value in os.environ.items() if not key.upper().startswith("LUMINUMBRA_")}
    status: dict[str, Any] = {"evidence_errors": []}
    timed_out = False
    returncode: int | None
    started = time.time()
    try:
        with process.bounded_log(out / "cell.log", status, exclusive=True) as log:
            try:
                returncode = subprocess.run(argv, cwd=out, env=environment, stdout=log,
                                            stderr=subprocess.STDOUT, check=False,
                                            timeout=CELL_DEADLINE).returncode
            except subprocess.TimeoutExpired:
                returncode, timed_out = 124, True
    finally:
        (out / "cell.log.json").write_bytes(np_.canonical_bytes({
            "log_truncated": status.get("log_truncated"), "log_limit_bytes": status.get("log_limit_bytes"),
            "log_bytes_retained": status.get("log_bytes_retained"),
            "log_complete": status.get("log_truncated") is False and not status["evidence_errors"]}))
    (out / "command.json").write_bytes(np_.canonical_bytes({
        "schema": COMMAND_SCHEMA, "argv": argv, "returncode": returncode, "timed_out": timed_out,
        "repeat": args.repeat, "run_nonce": os.urandom(16).hex(),
        "started_unix": int(started), "preset": args.preset, "seed": args.seed, "anchors": args.anchors,
        "ticks": args.ticks}))
    return 0 if returncode == 0 else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    cell = sub.add_parser("cell")
    for name in ("server", "runtime", "out", "preset", "seed"):
        cell.add_argument("--" + name, required=True)
    for name in ("anchors", "repeat", "ticks"):
        cell.add_argument("--" + name, type=int, required=True)
    return run_cell(parser.parse_args(argv))


# --------------------------------------------------------------------------
# Shared helpers (kept local so each family module is self-contained)
# --------------------------------------------------------------------------

def _flag(name: str, ok: bool, source: str) -> dict:
    return np_.observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                           limit_source=source)


def _verdict(document: Mapping[str, Any], checks: Mapping[str, tuple[str, Any]]) -> str:
    """Per-job state from planned limits: missing evidence is blocked, a miss is a fail."""
    by_name = {entry["name"]: entry for entry in document["observations"]}
    states = []
    for name, (operator, limit) in checks.items():
        entry = by_name.get(name)
        if entry is None or entry["status"] != "observed":
            states.append("blocked")
            continue
        value = entry["value"]
        if operator == "eq":
            good = value == limit
        elif operator == "le":
            good = value <= limit
        else:
            good = value >= limit
        states.append("pass" if good else "fail")
    return np_.combine_states(states)


def _gtest_job(lane: str, name: str, target: str, filter_text: str, expected: tuple[str, ...],
               min_tests: int, budget: int | None) -> Job:
    return Job(
        id=f"{lane}/{FAMILY}/gtest.{name}", family=FAMILY, issues=ISSUES, kind="native",
        role="gtest",
        argv=("{gtest_" + target + "}", "--gtest_filter=" + filter_text,
              "--gtest_output=json:{job_dir}/gtest.json"),
        outputs=(OutputSpec("gtest", "gtest.json"),),
        timeout_seconds=np_.resolve_timeout(GTEST_TIMEOUT, budget), timeout_source=GTEST_TIMEOUT_SOURCE,
        seed_note="fixed inside the named native tests",
        attributes={"unit": "gtest", "test_target": target, "ctest_names": list(expected),
                    "watch_files": ["gtest_" + target],
                    "gtest": {"expected": list(expected), "min_tests": min_tests}})


def _gtest_entries(job: Job, files: Mapping[str, bytes]) -> list[dict]:
    names = ("tests_run", "tests_failed", "tests_skipped", "expected_missing")
    raw = files.get("gtest.json")
    if raw is None:
        return [np_.missing_observation(name, "count", "gtest.json absent") for name in names]
    document = np_.loads_strict(raw)
    results = {}
    for suite in document["testsuites"]:
        for case in suite["testsuite"]:
            results[f"{suite['name']}.{case['name']}"] = case
    spec = job.attributes["gtest"]

    def skipped(case: Mapping[str, Any]) -> bool:
        return case.get("result") in ("SKIPPED", "SUPPRESSED") or case.get("status") == "NOTRUN"

    def failed(case: Mapping[str, Any]) -> bool:
        return bool(case.get("failures")) or (not skipped(case) and case.get("result") != "COMPLETED")

    ran = [name for name, case in results.items() if not skipped(case) and not failed(case)]
    missing = [name for name in spec["expected"] if name not in results]
    return [
        np_.observation("tests_run", len(ran), "tests", rule="at_least", limit=spec["min_tests"],
                        limit_source="plan"),
        np_.observation("tests_failed", sum(1 for case in results.values() if failed(case)), "tests",
                        rule="equals", limit=0, limit_source="plan"),
        np_.observation("tests_skipped", sum(1 for case in results.values() if skipped(case)), "tests",
                        rule="equals", limit=0, limit_source="plan"),
        np_.observation("expected_missing", len(missing), "tests", rule="equals", limit=0,
                        limit_source="plan"),
    ]


def _gtest_checks(job: Job) -> dict[str, tuple[str, Any]]:
    return {"tests_run": ("ge", job.attributes["gtest"]["min_tests"]), "tests_failed": ("eq", 0),
            "tests_skipped": ("eq", 0), "expected_missing": ("eq", 0)}


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    np_.expect_mapping(config, FAMILY, ("lane", "issues", "presets", "seeds", "anchors", "repeats", "ticks"),
                       ("lane",))
    capture = _perf("capture_regional_cadence")
    lane = config["lane"]
    np_.validate_job_id(f"{lane}/x")
    issues = tuple(config.get("issues", ISSUES))
    presets = list(config.get("presets", capture.PRESETS))
    seeds = list(config.get("seeds", ["1337"]))
    anchors = list(config.get("anchors", capture.ANCHORS))
    repeats, ticks = config.get("repeats", capture.MIN_REPEATS), config.get("ticks", 3600)
    try:
        capture.matrix(presets, seeds, repeats, ticks, 1, 1, anchors)
    except ValueError as error:
        raise PlanError("cadence-matrix", str(error)) from error
    budget = inputs.get("budgets", {}).get(FAMILY)
    jobs: list[Job] = []
    for preset in presets:
        for seed in seeds:
            for count in anchors:
                for repeat in range(1, repeats + 1):
                    jobs.append(Job(
                        id=f"{lane}/{FAMILY}/{cell_name(preset, seed, count, repeat)}", family=FAMILY,
                        issues=issues, kind="native", role="python",
                        argv=("{executable}", "-B", "{cadence_tool}", "cell", "--server", "{cadence_server}",
                              "--runtime", "{dir_runtime_root}", "--out", "{job_dir}", "--preset", preset,
                              "--seed", seed, "--anchors", str(count), "--repeat", str(repeat),
                              "--ticks", str(ticks)),
                        outputs=(OutputSpec("artifact", "cell.json"), OutputSpec("command", "command.json"),
                                 OutputSpec("log", "cell.log"), OutputSpec("log_status", "cell.log.json")),
                        timeout_seconds=np_.resolve_timeout(CELL_TIMEOUT, budget),
                        timeout_source=CELL_TIMEOUT_SOURCE, seed=int(seed),
                        attributes={"unit": "cell", "preset": preset, "seed": seed, "anchors": count,
                                    "repeat": repeat, "repeats": repeats, "ticks": ticks,
                                    "watch_files": ["cadence_tool", "cadence_server"]}))
    for name, (target, expected) in GTESTS.items():
        jobs.append(_gtest_job(lane, name, target, ":".join(expected), expected, len(expected), budget))
    return [Recipe(id=FAMILY, family=FAMILY, issues=issues, jobs=tuple(jobs),
                   description="regional cadence: distant owners, repeats, native tests")]


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

def _refusal(error: Exception) -> str:
    return f"{type(error).__name__}: {error}"[:200]


def _command_ok(job: Job, files: Mapping[str, bytes], capture: Any) -> str | None:
    """None when the recorded command is exactly the one the plan implies, else the reason."""
    document = np_.loads_strict(files["command.json"])
    attrs = job.attributes
    if document.get("schema") != COMMAND_SCHEMA or document.get("returncode") != 0 or document.get("timed_out"):
        return "smoke process did not complete"
    if (document.get("preset"), document.get("seed"), document.get("anchors"), document.get("repeat"),
            document.get("ticks")) != (attrs["preset"], attrs["seed"], attrs["anchors"], attrs["repeat"],
                                      attrs["ticks"]):
        return "recorded cell identity differs from the plan"
    argv = document["argv"]
    workload = capture.matrix([attrs["preset"]], [attrs["seed"]], capture.MIN_REPEATS, attrs["ticks"], 1, 1,
                              [attrs["anchors"]])
    expected = capture.command(argv[0], argv[argv.index("--root") + 1], argv[argv.index("--artifact") + 1],
                               workload, attrs["preset"], attrs["seed"], attrs["anchors"])
    if argv != expected:
        return "recorded command differs from the capture command"
    if not isinstance(document.get("run_nonce"), str) or len(document["run_nonce"]) != 32:
        return "missing run nonce"
    return None


def _observe_cell(job: Job, files: Mapping[str, bytes]) -> dict:
    capture = _perf("capture_regional_cadence")
    attrs = job.attributes
    needs = {"command_ok": ("command.json",), "log_ok": ("cell.log.json",), "artifact_ok": ("cell.json",)}
    entries: list[dict] = []
    refusals: dict[str, str] = {}
    evidence: dict[str, Any] = {"unit": "cell", "preset": attrs["preset"], "seed": attrs["seed"],
                                "anchors": attrs["anchors"], "repeat": attrs["repeat"], "refusals": refusals}
    for name, paths in needs.items():
        absent = [path for path in paths if path not in files]
        if absent:
            entries.append(np_.missing_observation(name, "flag", absent[0] + " absent"))
            continue
        try:
            if name == "command_ok":
                reason = _command_ok(job, files, capture)
                if reason:
                    raise ValueError(reason)
                evidence["run_nonce"] = np_.loads_strict(files["command.json"])["run_nonce"]
            elif name == "log_ok":
                if np_.loads_strict(files["cell.log.json"]).get("log_complete") is not True:
                    raise ValueError("smoke log is truncated or incomplete")
            else:
                data = capture.parse_artifact(files["cell.json"]) if hasattr(capture, "parse_artifact") \
                    else np_.loads_strict(files["cell.json"])
                workload = capture.matrix([attrs["preset"]], [attrs["seed"]], capture.MIN_REPEATS,
                                          attrs["ticks"], 1, 1, [attrs["anchors"]])
                summary = capture.validate_artifact(data, workload, attrs["preset"], attrs["seed"],
                                                    attrs["anchors"])
                evidence["integer_digest"] = np_.canonical_digest(summary["integer"])
                evidence["artifact_sha256"] = hashlib.sha256(files["cell.json"]).hexdigest()
                evidence["world_hash"] = summary["integer"]["world_hash"]
                evidence["_owner_scores"] = _owner_scores(summary["integer"], attrs)
            entries.append(_flag(name, True, "capture_regional_cadence"))
        except (ValueError, KeyError, TypeError, IndexError, np_.PlanError) as error:
            refusals[name] = _refusal(error)
            entries.append(_flag(name, False, "capture_regional_cadence"))
    scores = evidence.pop("_owner_scores", None)
    for name, unit, operator in (("water_cells_max", "cells", "le"), ("anchored_services_min", "services", "ge"),
                                 ("anchored_water_windows_min", "windows", "ge"),
                                 ("control_advance_total", "services", "eq"),
                                 ("control_frozen_samples_min", "samples", "ge")):
        if scores is None:
            entries.append(np_.missing_observation(name, unit, "artifact refused or absent"))
        else:
            rule = {"le": "at_most", "ge": "at_least", "eq": "equals"}[operator]
            entries.append(np_.observation(name, scores[name], unit, rule=rule,
                                           limit=CELL_CHECKS[name][1], limit_source="capture_regional_cadence"))
    return np_.observations_document(job.id, entries, evidence)


def _owner_scores(integer: Mapping[str, Any], attrs: Mapping[str, Any]) -> dict:
    regional = integer["regional"]
    owners, anchors = regional["owners"], attrs["anchors"]
    anchored, control = owners[:anchors], owners[anchors:]
    trace_max = max((sample for sample in integer["stages"]["server_water"]["trace"]), default=0)
    return {
        "water_cells_max": max(regional["water_total_cells_max"], trace_max),
        "anchored_services_min": min(owner["plant_services"] for owner in anchored),
        "anchored_water_windows_min": min(owner["water_interior_windows"] for owner in anchored),
        "control_advance_total": sum(owner[key] for owner in control for key in (
            "plant_services", "elapsed_steps", "water_services", "water_interior_windows")),
        "control_frozen_samples_min": min(owner["frozen_samples"] + owner["unadmitted_samples"]
                                          for owner in control),
    }


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    if job.attributes["unit"] == "cell":
        return _observe_cell(job, files)
    return np_.observations_document(job.id, _gtest_entries(job, files))


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    states: dict[str, str] = {}
    groups: dict[tuple, list[tuple[Job, Mapping[str, Any]]]] = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        document = observations.get(job.id)
        if document is None:
            states[job.id] = "blocked"
            continue
        if job.attributes["unit"] == "gtest":
            states[job.id] = _verdict(document, _gtest_checks(job))
            continue
        states[job.id] = _verdict(document, CELL_CHECKS)
        if states[job.id] == "pass":
            attrs = job.attributes
            groups.setdefault((attrs["preset"], attrs["seed"], attrs["anchors"]), []).append(
                (job, document["evidence"]))
    expected: dict[tuple, int] = {}
    for job in plan.jobs:
        if job.family == FAMILY and job.attributes["unit"] == "cell":
            attrs = job.attributes
            key = (attrs["preset"], attrs["seed"], attrs["anchors"])
            expected[key] = expected.get(key, 0) + 1
    for key, members in groups.items():
        if len(members) < expected[key]:
            # One repeat alone cannot show the second pass was a fresh process.
            for job, _ in members:
                states[job.id] = "blocked"
            continue
        evidence = [item for _, item in members]
        distinct = lambda key: len({item[key] for item in evidence}) == len(evidence)
        diverged = len({item["integer_digest"] for item in evidence}) > 1
        copied = not distinct("run_nonce") or not distinct("artifact_sha256")
        if diverged or copied:
            for job, _ in members:
                states[job.id] = "fail"
    return {"jobs": states}


# --------------------------------------------------------------------------
# Dry fixtures
# --------------------------------------------------------------------------

DRY_LANE = "dry-linux"
DRY_TICKS = 2
DRY_SERVER = "/runs/server/luminumbra_server"
DRY_RUNTIME = "/runs/runtime"
HASH = "0123456789abcdef"


def _artifact(anchors: int, *, repeat: int = 1, preset: str = "default", seed: str = "1337") -> dict:
    """A smoke artifact in the producer's real shape; durations differ between repeats."""
    capture = _perf("capture_regional_cadence")
    ticks = DRY_TICKS
    owners = []
    for index in range(anchors + 1):
        owner = dict.fromkeys(capture.OWNER_COUNTERS, 0)
        owner.update(x=-4 + (index % 3) * 4, z=-4 + (index // 3) * 4)
        if index < anchors:
            owner.update(plant_services=2, elapsed_steps=2, last_plant_tick=2, max_service_gap=1,
                         water_services=2, water_interior_windows=2, max_water_service_gap=1)
        else:
            owner.update(frozen_samples=2, service_gap=2, max_service_gap=2, water_service_gap=2,
                         max_water_service_gap=2)
        owners.append(owner)
    diagnostic = dict.fromkeys(capture.COUNTERS, 0)
    diagnostic.update(tick=2, observations=2, owner_visits=2 * (anchors + 1), owners=owners,
                      water_publications=2, water_window_visits=2 * anchors * (anchors + 1),
                      water_granted_windows=2 * anchors, water_completed_cells=128 * anchors,
                      water_total_cells_max=64 * anchors)
    stages = []
    for name in capture.budget.STAGES:
        inactive = name == "wind_weather"
        stages.append({"name": name, "samples": 0 if inactive else ticks, "work_total": 0 if inactive else 3,
                       "work_trace": [] if inactive else [{"tick": 1, "work": 1}, {"tick": 2, "work": 2}],
                       "duration_ms": None if inactive else
                       {"p50": 0.1 * repeat, "p95": 0.2 * repeat, "p99": 0.3 * repeat, "maximum": 0.4 * repeat}})
    counted = anchors != 8
    return {"schema": "luminumbra.server_tick.v1", "preset": preset, "seed": seed, "ticks_requested": ticks,
            "surface_radius": 1, "collision_radius": 1, "passed": True, "deterministic": True,
            "sub_hashes_match": True, "world_hash": HASH, "world_hash_replay": HASH,
            "effective_simulation": dict.fromkeys(
                capture.budget.shipping_simulation_gates() + ("finite_hydrology", "weather_rain"), True),
            "runs": [{"ok": True, "ticks_executed": ticks, "world_hash": HASH,
                      "sub_hashes": dict.fromkeys(capture.SUB_HASHES, HASH)} for _ in range(2)],
            "sim_budget": {"schema": "luminumbra.sim_budget.v2", "work_replay_match": True, "stages": stages,
                           "work_items": {"schema": "luminumbra.sim_work.v1", "counters": [
                               {"name": name, "work_trace": [{"tick": 1, "work": 1}, {"tick": 2, "work": 2}]}
                               for name in capture.budget.WORK_ITEMS]}},
            "regional_cadence": {
                "schema": "luminumbra.regional_cadence.v2" if counted else "luminumbra.regional_cadence.v1",
                "workload": capture.COUNTED_WORKLOAD if counted else capture.WORKLOAD,
                "anchors": anchors, "participants": anchors + 1, "observations_replay_match": True,
                "run": diagnostic, "replay": copy.deepcopy(diagnostic)}}


def _cell_files(preset: str, seed: str, anchors: int, repeat: int, *, artifact: dict | None = None,
                nonce: str | None = None) -> dict[str, bytes]:
    capture = _perf("capture_regional_cadence")
    workload = capture.matrix([preset], [seed], capture.MIN_REPEATS, DRY_TICKS, 1, 1, [anchors])
    out = f"/runs/{cell_name(preset, seed, anchors, repeat)}"
    argv = capture.command(Path(DRY_SERVER), Path(DRY_RUNTIME), Path(out) / "cell.json", workload, preset,
                           seed, anchors)
    command = {"schema": COMMAND_SCHEMA, "argv": argv, "returncode": 0, "timed_out": False, "repeat": repeat,
               "run_nonce": nonce or hashlib.sha256(f"{preset}{seed}{anchors}{repeat}".encode()).hexdigest()[:32],
               "started_unix": 1, "preset": preset, "seed": seed, "anchors": anchors, "ticks": DRY_TICKS}
    value = artifact if artifact is not None else _artifact(anchors, repeat=repeat, preset=preset, seed=seed)
    return {"cell.json": np_.canonical_bytes(value), "command.json": np_.canonical_bytes(command),
            "cell.log": b"synthetic smoke complete\r\n",
            "cell.log.json": np_.canonical_bytes({"log_truncated": False, "log_limit_bytes": 16 * 1024 ** 2,
                                                  "log_bytes_retained": 25, "log_complete": True})}


def _gtest_json(names, *, fail=None, skip=None, drop=None) -> bytes:
    suites: dict[str, list[dict]] = {}
    for full in names:
        if full == drop:
            continue
        suite, _, test = full.partition(".")
        case = {"name": test, "status": "RUN", "result": "COMPLETED", "time": "0s", "classname": suite}
        if full == fail:
            case["failures"] = [{"failure": "Expected equality", "type": ""}]
        if full == skip:
            case["result"] = "SKIPPED"
        suites.setdefault(suite, []).append(case)
    return np_.canonical_bytes({"testsuites": [{"name": name, "tests": len(cases), "testsuite": cases}
                                               for name, cases in sorted(suites.items())]})


def dry_fixtures() -> dict:
    capture = _perf("capture_regional_cadence")
    config = {"lane": DRY_LANE, "presets": ["default"], "seeds": ["1337"],
              "anchors": list(capture.ANCHORS), "repeats": 2, "ticks": DRY_TICKS}
    inputs = {"lanes": {DRY_LANE: {"platform": "linux", "roles": {
        "python": {"requirement": "required"}, "gtest": {"requirement": "required"}}}},
        "families": {FAMILY: config}}
    lane = f"{DRY_LANE}/{FAMILY}/"
    files: dict[str, dict[str, bytes]] = {}
    for anchors in capture.ANCHORS:
        for repeat in (1, 2):
            files[lane + cell_name("default", "1337", anchors, repeat)] = _cell_files("default", "1337",
                                                                                      anchors, repeat)
    for name, (_, expected) in GTESTS.items():
        files[lane + "gtest." + name] = {"gtest.json": _gtest_json(expected)}
    return {"inputs": inputs, "files": files, "broken": _broken_cases(lane, files)}


def _broken_cases(lane: str, files: Mapping[str, Mapping[str, bytes]]) -> list[dict]:
    capture = _perf("capture_regional_cadence")
    cases: list[dict] = []
    first = lane + cell_name("default", "1337", 64, 1)
    second = lane + cell_name("default", "1337", 64, 2)

    def add(name: str, job: str, data: Mapping[str, bytes]) -> None:
        cases.append({"name": name, "job": job, "files": dict(data)})

    def variant(anchors: int, repeat: int, change) -> dict[str, bytes]:
        value = _artifact(anchors, repeat=repeat)
        change(value)
        return _cell_files("default", "1337", anchors, repeat, artifact=value)

    def water_cap(value):
        for part in ("run", "replay"):
            value["regional_cadence"][part]["water_total_cells_max"] = WATER_CELL_CAP + 1

    def advanced_control(value):
        for part in ("run", "replay"):
            value["regional_cadence"][part]["owners"][-1].update(plant_services=1, frozen_samples=1,
                                                                 unadmitted_samples=0)

    def removed_grant(value):
        for part in ("run", "replay"):
            value["regional_cadence"][part]["owners"][0]["water_interior_windows"] = 0

    def changed_trace(value):
        value["sim_budget"]["stages"][0]["work_trace"][1]["work"] = 3
        value["sim_budget"]["stages"][0]["work_total"] = 4

    add("water-cells-over-cap", first, variant(64, 1, water_cap))
    add("advanced-zero-service-control", first, variant(64, 1, advanced_control))
    add("removed-interior-grant", first, variant(64, 1, removed_grant))
    # The second pass is a byte copy of the first pass (nonce and artifact included) whose
    # command record was edited to claim it is the second repeat.
    copied = dict(files[first])
    record = np_.loads_strict(copied["command.json"])
    record["repeat"] = 2
    copied["command.json"] = np_.canonical_bytes(record)
    add("pass-one-repeated-as-pass-two", second, copied)
    # One changed trace item in the second pass (kept internally consistent so it validates).
    add("one-changed-trace-item", second, variant(64, 2, changed_trace))
    add("command-for-other-cell", first, dict(files[first], **{"command.json": files[second]["command.json"]}))
    add("log-truncated", first, dict(files[first], **{"cell.log.json": np_.canonical_bytes({
        "log_truncated": True, "log_limit_bytes": 1, "log_bytes_retained": 1, "log_complete": False})}))
    add("artifact-absent", first, {k: v for k, v in files[first].items() if k != "cell.json"})
    for name, (_, expected) in GTESTS.items():
        add(f"gtest-{name}-failed", lane + "gtest." + name, {"gtest.json": _gtest_json(expected, fail=expected[0])})
        add(f"gtest-{name}-skipped", lane + "gtest." + name, {"gtest.json": _gtest_json(expected, skip=expected[-1])})
        add(f"gtest-{name}-dropped", lane + "gtest." + name, {"gtest.json": _gtest_json(expected, drop=expected[-1])})
    return cases


if __name__ == "__main__":
    raise SystemExit(main())
