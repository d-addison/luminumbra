#!/usr/bin/env python3
"""Native evidence family `fields`: regional field pages, save and reload.

Part of #136 and #138. Per lane the family contributes:

* `packet`: the regional field evidence tool in its diagnostic-pressure profile. The
  packet is validated by the existing `tools/perf/field_page_evidence.validate` with the
  full 20 km route (632 frames), then scored: freezes, activations, stable frozen
  observations, completed work and the exact reopen record.
* `storm.save`, `storm.seal`, `storm.load`: the storm reload client scenario in two
  fresh processes. Each phase artifact is validated on its own; the pair is compared in
  `reduce` with `tools/perf/storm_reload_evidence.validate`, so a reseed, a reset or a
  dropped storm is red. A sealing job records the saved session file manifest between the
  two processes.
* `gtest.*`: the named native tests for field pages, the regional wind, weather and
  aether backends, and the save service field page members.

No wall-clock field is scored. Producer limits are chosen by the plan and capped by
the family budget; they are never raised.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import importlib
import json
import sys
from pathlib import Path
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
from native_plan import Job, OutputSpec, PlanError, Recipe  # noqa: E402

FAMILY = "fields"
ISSUES = (136, 138)
FULL_ROUTE_FRAMES = 632
FULL_ROUTE_DISTANCE = 20000
STORM_SEED = "424242"
STORM_WORLD = "archipelago"
STORM_SAVE_PATH = "work/artifacts/storm-reload-phase-save.json"
STORM_LOAD_PATH = "work/artifacts/storm-reload-phase-load.json"
MAX_EMBEDDED_ARTIFACT = 4 * 1024 * 1024
PACKET_TIMEOUT = 600
PACKET_TIMEOUT_SOURCE = "plan: 600 s per-process producer limit, as for the other capture tools"
STORM_TIMEOUT = 600
STORM_TIMEOUT_SOURCE = "plan: 600 s per client process, as for the other capture tools"
GTEST_TIMEOUT = 1500
GTEST_TIMEOUT_SOURCE = "CTest default test timeout 1500 s; these tests set no explicit TIMEOUT"
SEAL_TIMEOUT = 60
SEAL_TIMEOUT_SOURCE = "hashing a small session directory"

# name -> (target, filter, exact expected names, minimum tests run)
GTESTS = {
    "pages": ("common_tests", "FieldPageStateTest.*", (), 82),
    "regional": ("common_tests",
                 "WindFieldSystem.Regional*:WeatherSystem.Regional*:AetherFieldSystem.Regional*:"
                 "HeavyComparison.FieldPage*", (
                     "HeavyComparison.FieldPageBytesDetectUnhashedMutation",
                     "HeavyComparison.FieldPagePresenceAndOwnerMasksCompare",
                     "HeavyComparison.FieldPageCaptureSurvivesRoundtripAndContinuation"), 19),
    "session": ("common_tests", ":".join((
        "GameSessionHeadlessWorldTest.SessionFieldPagesSaveLoadAndResetThroughEverySavePath",
        "GameSessionHeadlessWorldTest.SessionFieldPagesJoinCompoundRollbackAndRetry",
        "GameSessionHeadlessWorldTest.PendingRecoveryRefusalPreservesSessionFieldPages")), (
        "GameSessionHeadlessWorldTest.SessionFieldPagesSaveLoadAndResetThroughEverySavePath",
        "GameSessionHeadlessWorldTest.SessionFieldPagesJoinCompoundRollbackAndRetry",
        "GameSessionHeadlessWorldTest.PendingRecoveryRefusalPreservesSessionFieldPages"), 3),
    "save": ("frontier_gates_test", ":".join((
        "WorldSaveService.FieldPagesPreparedRoundTripRollbackAndEmptyRemoval",
        "WorldSaveService.CorruptFieldPagesRefuseWithoutChangingOutput",
        "WorldSaveService.OversizedFieldPagesRefuseWithoutChangingOutput",
        "WorldSaveService.FieldPagesRequireLedgerAndEveryCellAndEvolutionOwner",
        "WorldSaveService.FieldPageDigestCompositionPreservesAbsentMember",
        "WorldSaveService.EmptyFieldPagesPreserveLegacySaveBytes")), (
        "WorldSaveService.FieldPagesPreparedRoundTripRollbackAndEmptyRemoval",
        "WorldSaveService.CorruptFieldPagesRefuseWithoutChangingOutput",
        "WorldSaveService.OversizedFieldPagesRefuseWithoutChangingOutput",
        "WorldSaveService.FieldPagesRequireLedgerAndEveryCellAndEvolutionOwner",
        "WorldSaveService.FieldPageDigestCompositionPreservesAbsentMember",
        "WorldSaveService.EmptyFieldPagesPreserveLegacySaveBytes"), 6),
    "storm": ("storm_reload_evidence_test", "StormReloadEvidenceTest.*", (
        "StormReloadEvidenceTest.SaveReloadResumeKeepsTheActiveStormContinuous",
        "StormReloadEvidenceTest.CaptureDistinguishesAReloadThatDroppedTheStorm",
        "StormReloadEvidenceTest.SavePhaseRefusesMissingSessionDirectory",
        "StormReloadEvidenceTest.SavePhaseReportsRefusedTicks",
        "StormReloadEvidenceTest.PrimingRefusesEpochZeroAndOverflow"), 5),
}

PACKET_CHECKS = {"packet_ok": ("eq", 1), "reopen_ok": ("eq", 1), "seed_ok": ("eq", 1),
                 "frames": ("eq", FULL_ROUTE_FRAMES), "distance_m": ("eq", FULL_ROUTE_DISTANCE),
                 "freezes": ("ge", 1), "activations": ("ge", 1),
                 "stable_frozen_observations": ("ge", 1), "completed_work": ("ge", 1)}
STORM_SAVE_CHECKS = {"artifact_ok": ("eq", 1), "phase_passed": ("eq", 1), "world_ok": ("eq", 1),
                     "storm_active": ("eq", 1), "embedded": ("eq", 1)}
STORM_LOAD_CHECKS = {"artifact_ok": ("eq", 1), "phase_passed": ("eq", 1), "world_ok": ("eq", 1),
                     "embedded": ("eq", 1)}
SEAL_CHECKS = {"session_files": ("ge", 1)}


def _perf(name: str) -> Any:
    directory = str(HERE.parent / "perf")
    if directory not in sys.path:
        sys.path.insert(0, directory)
    return importlib.import_module(name)


# --------------------------------------------------------------------------
# Wrapper: the session seal between the two storm processes
# --------------------------------------------------------------------------

def run_seal(args: argparse.Namespace) -> int:
    root = Path(args.session)
    files = []
    for path in sorted(item for item in root.rglob("*") if item.is_file()):
        data = path.read_bytes()
        files.append({"path": path.relative_to(root).as_posix(), "length": len(data),
                      "sha256": hashlib.sha256(data).hexdigest()})
    document = {"schema": "luminumbra.storm_session_seal.v1", "files": files,
                "manifest_sha256": np_.canonical_digest(files)}
    Path(args.out).write_bytes(np_.canonical_bytes(document))
    return 0 if files else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    seal = sub.add_parser("seal")
    seal.add_argument("--session", required=True)
    seal.add_argument("--out", required=True)
    return run_seal(parser.parse_args(argv))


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

def _storm_argv(phase: str) -> tuple[str, ...]:
    return ("{executable}", "--scenario", "storm_reload_smoke", "--persistence-phase", phase,
            "--persistence-session-dir", "{dir_storm_session}/session", "--world-preset", STORM_WORLD,
            "--no-ui", "--hidden-window", "--no-audio", "--runtime-artifact-dir", "{runtime_artifact_dir}",
            "--save-root", "{save_root}", "--crash-dir", "{crash_dir}")


def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    np_.expect_mapping(config, FAMILY, ("lane", "issues", "storm_seed"), ("lane",))
    lane = config["lane"]
    np_.validate_job_id(f"{lane}/x")
    issues = tuple(config.get("issues", ISSUES))
    storm_seed = config.get("storm_seed", STORM_SEED)
    if not isinstance(storm_seed, str) or not storm_seed.isdigit():
        raise PlanError("fields-storm-seed", "the storm world seed is a decimal string")
    budget = inputs.get("budgets", {}).get(FAMILY)
    jobs: list[Job] = [Job(
        id=f"{lane}/{FAMILY}/packet", family=FAMILY, issues=issues, kind="native", role="gtest",
        argv=("{field_evidence}", "--diagnostic-pressure", "--out", "{job_dir}/field-packet.json"),
        outputs=(OutputSpec("packet", "field-packet.json"),),
        timeout_seconds=np_.resolve_timeout(PACKET_TIMEOUT, budget), timeout_source=PACKET_TIMEOUT_SOURCE,
        seed=1337, attributes={"unit": "packet", "seed": "1337", "frames": FULL_ROUTE_FRAMES,
                               "watch_files": ["field_evidence"]})]
    save, seal, load = (f"{lane}/{FAMILY}/storm.{name}" for name in ("save", "seal", "load"))
    storm = {"unit": "storm", "seed": storm_seed, "world": STORM_WORLD}
    jobs.append(Job(
        id=save, family=FAMILY, issues=issues, kind="native", role="client_qa", argv=_storm_argv("save"),
        outputs=(OutputSpec("artifact", STORM_SAVE_PATH),),
        timeout_seconds=np_.resolve_timeout(STORM_TIMEOUT, budget), timeout_source=STORM_TIMEOUT_SOURCE,
        seed=int(storm_seed), seed_note="the scenario's built-in world seed; the client has no seed flag",
        attributes=dict(storm, phase="save", fresh_paths=["{dir_storm_session}/session"])))
    jobs.append(Job(
        id=seal, family=FAMILY, issues=issues, kind="native", role="python",
        argv=("{executable}", "-B", "{fields_tool}", "seal", "--session", "{dir_storm_session}/session",
              "--out", "{job_dir}/seal.json"),
        outputs=(OutputSpec("seal", "seal.json"),), depends=(save,),
        timeout_seconds=np_.resolve_timeout(SEAL_TIMEOUT, budget), timeout_source=SEAL_TIMEOUT_SOURCE,
        seed_note="not applicable: a saved session is hashed",
        attributes={"unit": "seal", "watch_files": ["fields_tool"]}))
    jobs.append(Job(
        id=load, family=FAMILY, issues=issues, kind="native", role="client_qa", argv=_storm_argv("load"),
        outputs=(OutputSpec("artifact", STORM_LOAD_PATH),), depends=(seal,),
        timeout_seconds=np_.resolve_timeout(STORM_TIMEOUT, budget), timeout_source=STORM_TIMEOUT_SOURCE,
        seed=int(storm_seed), seed_note="the scenario's built-in world seed; the client has no seed flag",
        attributes=dict(storm, phase="load")))
    for name, (target, filter_text, expected, minimum) in GTESTS.items():
        jobs.append(_gtest_job(lane, name, target, filter_text, expected, minimum, budget))
    return [Recipe(id=FAMILY, family=FAMILY, issues=issues, jobs=tuple(jobs),
                   description="regional field pages: route packet, storm reload pair, native tests")]


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

def _refusal(error: Exception) -> str:
    return f"{type(error).__name__}: {error}"[:200]


def _observe_packet(job: Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get("field-packet.json")
    names = tuple(PACKET_CHECKS)
    if raw is None:
        return np_.observations_document(job.id, [
            np_.missing_observation(name, "flag" if name.endswith("_ok") else "count", "field-packet.json absent")
            for name in names])
    evidence = _perf("field_page_evidence")
    entries: list[dict] = []
    refusals: dict[str, str] = {}
    try:
        packet = evidence.parse(raw)
        summary = evidence.validate(packet, full_route=True)
        valid = True
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        packet, summary, valid = None, {}, False
        refusals["packet_ok"] = _refusal(error)
    entries.append(_flag("packet_ok", valid, "field_page_evidence.validate full route"))
    reopen_ok = False
    seed_ok = False
    if valid:
        reopen = packet["reopen"]
        reopen_ok = (reopen.get("tick") == len(packet["frames"]) and reopen.get("exact_equal") is True
                     and reopen.get("continuation_ticks") == 2)
        seed_ok = packet.get("seed") == job.attributes["seed"]
    for name, ok in (("reopen_ok", reopen_ok), ("seed_ok", seed_ok)):
        entries.append(_flag(name, ok, "packet reopen record" if name == "reopen_ok" else "plan"))
    for name, key in (("frames", "frames"), ("distance_m", "distance_m"), ("freezes", "freezes"),
                      ("activations", "activations"),
                      ("stable_frozen_observations", "stable_frozen_observations"),
                      ("completed_work", "completed_work")):
        if valid:
            operator, limit = PACKET_CHECKS[name]
            entries.append(np_.observation(name, summary[key], "m" if name == "distance_m" else "count",
                                           rule="equals" if operator == "eq" else "at_least", limit=limit,
                                           limit_source="field_page_evidence full route"))
        else:
            entries.append(np_.missing_observation(name, "count", "packet refused"))
    return np_.observations_document(job.id, entries, {"unit": "packet", "refusals": refusals})


def _observe_storm(job: Job, files: Mapping[str, bytes]) -> dict:
    phase = job.attributes["phase"]
    path = STORM_SAVE_PATH if phase == "save" else STORM_LOAD_PATH
    names = tuple(STORM_SAVE_CHECKS if phase == "save" else STORM_LOAD_CHECKS)
    raw = files.get(path)
    if raw is None:
        return np_.observations_document(job.id, [
            np_.missing_observation(name, "flag", path + " absent") for name in names])
    storm = _perf("storm_reload_evidence")
    refusals: dict[str, str] = {}
    document: Any = None
    try:
        document = np_.loads_strict(raw)
        storm._artifact(document, phase)
        artifact_ok = True
    except (ValueError, KeyError, TypeError, np_.PlanError) as error:
        artifact_ok = False
        refusals["artifact_ok"] = _refusal(error)
    passed = artifact_ok and document["passed"] is True and document["failure_reason"] == ""
    seed = job.attributes["seed"]
    captures = document["captures"].values() if artifact_ok else ()
    world_ok = artifact_ok and all(
        capture["world_seed"] == seed and capture["world_type"] == job.attributes["world"]
        and str(capture["world_identity"]["resolved_seed"]) == seed for capture in captures)
    if artifact_ok and not world_ok:
        refusals["world_ok"] = "world seed, type or resolved seed differs from the plan"
    embedded = artifact_ok and len(raw) <= MAX_EMBEDDED_ARTIFACT
    flags = {"artifact_ok": artifact_ok, "phase_passed": passed, "world_ok": world_ok, "embedded": embedded}
    if phase == "save":
        saved = document["captures"]["at_save"] if artifact_ok else {"storms": []}
        flags["storm_active"] = bool(saved["storms"]) and all(
            item["active_age"] != 0 and item["intensity"]["value"] > 0 for item in saved["storms"])
    entries = [_flag(name, flags[name], "storm_reload_evidence") for name in names]
    evidence: dict[str, Any] = {"unit": "storm", "phase": phase, "refusals": refusals}
    if embedded:
        evidence["artifact"] = document
    return np_.observations_document(job.id, entries, evidence)


def _observe_seal(job: Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get("seal.json")
    if raw is None:
        return np_.observations_document(job.id, [
            np_.missing_observation("session_files", "files", "seal.json absent")])
    document = np_.loads_strict(raw)
    entries = [np_.observation("session_files", len(document["files"]), "files", rule="at_least", limit=1,
                               limit_source="plan")]
    pages = [item["path"] for item in document["files"] if item["path"].endswith("field-pages.fpg")]
    return np_.observations_document(job.id, entries, {
        "unit": "seal", "manifest_sha256": document["manifest_sha256"], "field_pages_paths": pages})


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    unit = job.attributes["unit"]
    if unit == "packet":
        return _observe_packet(job, files)
    if unit == "storm":
        return _observe_storm(job, files)
    if unit == "seal":
        return _observe_seal(job, files)
    return np_.observations_document(job.id, _gtest_entries(job, files))


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

def _local_state(job: Job, document: Mapping[str, Any]) -> str:
    unit = job.attributes["unit"]
    if unit == "packet":
        return _verdict(document, PACKET_CHECKS)
    if unit == "seal":
        return _verdict(document, SEAL_CHECKS)
    if unit == "storm":
        return _verdict(document, STORM_SAVE_CHECKS if job.attributes["phase"] == "save"
                        else STORM_LOAD_CHECKS)
    return _verdict(document, _gtest_checks(job))


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    states: dict[str, str] = {}
    storm: dict[str, Mapping[str, Any]] = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        document = observations.get(job.id)
        if document is None:
            states[job.id] = "blocked"
            continue
        states[job.id] = _local_state(job, document)
        if job.attributes["unit"] == "storm" and states[job.id] == "pass":
            storm[job.attributes["phase"]] = document["evidence"]["artifact"]
    if set(storm) != {"save", "load"}:
        # A phase alone cannot show the storm continued across the two processes.
        for job in plan.jobs:
            if job.family == FAMILY and job.attributes["unit"] == "storm" and states[job.id] == "pass":
                states[job.id] = "blocked"
    else:
        reasons = _storm_pair(storm["save"], storm["load"])
        if reasons:
            for job in plan.jobs:
                if job.family == FAMILY and job.attributes["unit"] == "storm":
                    states[job.id] = "fail"
    return {"jobs": states}


def _storm_pair(save: Mapping[str, Any], load: Mapping[str, Any]) -> list[str]:
    """Named discontinuities between the two processes; empty means the storm continued."""
    reasons = list(_perf("storm_reload_evidence").validate(copy.deepcopy(dict(save)),
                                                           copy.deepcopy(dict(load))))
    if save["session_dir_name"] != load["session_dir_name"]:
        reasons.append("session_dir_name: the load process used another session directory")
    identity = lambda snapshot: sorted((item["spawn_tick"], item["seed_salt"]) for item in snapshot["storms"])
    if identity(save["captures"]["at_save"]) != identity(load["captures"]["at_load"]):
        reasons.append("storm_identity: the loaded storms are not the saved storms")
    return reasons


# --------------------------------------------------------------------------
# Dry fixtures
# --------------------------------------------------------------------------

DRY_LANE = "dry-linux"


def _packet(frames_total: int = FULL_ROUTE_FRAMES) -> dict:
    """A packet in the real shape: pressure phase, one freeze, a 20 km walking route."""
    base = []
    for tick in range(1, 13):
        owners, due = [], []
        for number in range(1 if tick < 5 else 2):
            frozen = number == 0 and tick >= 9
            key = [number, 0]
            if not frozen:
                due.append(key)
            owners.append({"key": key, "state": 2 if frozen else (1 if number == 0 and tick >= 7 else 0),
                           "cells": 1, "digest": "a" * 16 if number == 0 else "b" * 16,
                           "activated": tick == (1 if number == 0 else 5),
                           "frozen_at": 9 if frozen else 0, "frozen_digest": 42 if frozen else 0,
                           "last_ticked": min(tick, 8) if number == 0 else tick,
                           "completed_work": 0 if frozen else 1})
        base.append({"tick": tick, "anchor": [256 + ((tick - 1) // 4) * 512, 0, 256],
                     "schedule_digest": "c" * 16, "fields_digest": "d" * 16, "ledger_digest": "e" * 16,
                     "schedule_work": 11 if tick > 1 else 2, "activation_visits": len(due), "due": due,
                     "owners": owners,
                     "masks": [{"key": [row["key"][0] * 2, 0], "words": [1, 0, 0, 0]} for row in owners],
                     "tick_us": 1})
    frames = []
    for index in range(frames_total):
        frame = copy.deepcopy(base[min(index, 11)])
        frame.update(tick=index + 1, anchor=[256 + min(FULL_ROUTE_DISTANCE, (index // 4) * 128), 0, 256])
        for owner in frame["owners"]:
            if owner["state"] != 2:
                owner["last_ticked"] = index + 1
        frames.append(frame)
    return {"schema": "luminumbra.field_page_evidence.v1", "profile": "diagnostic-pressure",
            "scheduler": {"work_limit": 10, "hold_ticks": 2, "reduced_shift": 1}, "seed": "1337",
            "distance_m": FULL_ROUTE_DISTANCE, "stride_m": 128, "frames": frames,
            "reopen": {"tick": frames_total, "fields_digest": "d" * 16, "ledger_digest": "e" * 16,
                       "exact_equal": True, "continuation_ticks": 2, "save_us": 1, "load_us": 1}}


def _storm_fixture(name: str, seed: str = STORM_SEED) -> dict:
    path = HERE.parents[1] / "test" / "fixtures" / "storm-reload" / name
    document = json.loads(path.read_text(encoding="utf-8"))
    for capture in document["captures"].values():
        capture["world_seed"] = seed
        capture["world_identity"]["resolved_seed"] = int(seed)
    return document


def _json(value: Any) -> bytes:
    return np_.canonical_bytes(value)


def _seal(paths: tuple[str, ...]) -> bytes:
    files = [{"path": path, "length": 1, "sha256": hashlib.sha256(path.encode()).hexdigest()} for path in paths]
    return _json({"schema": "luminumbra.storm_session_seal.v1", "files": files,
                  "manifest_sha256": np_.canonical_digest(files)})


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
    return _json({"testsuites": [{"name": name, "tests": len(cases), "testsuite": cases}
                                 for name, cases in sorted(suites.items())]})


def _wildcard_names(name: str) -> tuple[str, ...]:
    """Concrete names for wildcard jobs: enough cases to satisfy the planned minimum."""
    target, _, expected, minimum = GTESTS[name]
    if expected and len(expected) >= minimum:
        return expected
    if name == "pages":
        return tuple(f"FieldPageStateTest.Case{index}" for index in range(minimum))
    return expected + tuple(f"WindFieldSystem.RegionalCase{index}" for index in range(minimum - len(expected)))


def dry_fixtures() -> dict:
    inputs = {"lanes": {DRY_LANE: {"platform": "linux", "roles": {
        "gtest": {"requirement": "required"}, "python": {"requirement": "required"},
        "client_qa": {"requirement": "required"}}}},
        "families": {FAMILY: {"lane": DRY_LANE}}}
    lane = f"{DRY_LANE}/{FAMILY}/"
    save_doc, load_doc = _storm_fixture("correct-save.json"), _storm_fixture("correct-load.json")
    files: dict[str, dict[str, bytes]] = {
        lane + "packet": {"field-packet.json": _json(_packet())},
        lane + "storm.save": {STORM_SAVE_PATH: _json(save_doc)},
        lane + "storm.seal": {"seal.json": _seal(("session/chunks/region/field-pages.fpg", "session/level.dat"))},
        lane + "storm.load": {STORM_LOAD_PATH: _json(load_doc)},
    }
    for name in GTESTS:
        files[lane + "gtest." + name] = {"gtest.json": _gtest_json(_wildcard_names(name))}
    return {"inputs": inputs, "files": files, "broken": _broken_cases(lane, files)}


def _broken_cases(lane: str, files: Mapping[str, Mapping[str, bytes]]) -> list[dict]:
    cases: list[dict] = []

    def add(name: str, job: str, data: Mapping[str, bytes]) -> None:
        cases.append({"name": name, "job": lane + job, "files": dict(data)})

    def packet_with(change) -> dict[str, bytes]:
        value = _packet()
        change(value)
        return {"field-packet.json": _json(value)}

    add("packet-truncated-route", "packet", {"field-packet.json": _json(_packet(FULL_ROUTE_FRAMES - 4))})
    add("packet-wrong-stamp", "packet",
        packet_with(lambda v: v["frames"][5]["owners"][0].update(last_ticked=0)))
    add("packet-reopen-not-exact", "packet",
        packet_with(lambda v: v["reopen"].update(exact_equal=False)))
    add("packet-short-route", "packet",
        packet_with(lambda v: v.update(distance_m=1024, stride_m=512, frames=v["frames"][:12])))
    add("packet-absent", "packet", {})
    add("storm-save-absent", "storm.save", {})
    add("storm-wrong-seed", "storm.save",
        {STORM_SAVE_PATH: _json(_storm_fixture("correct-save.json", "1337"))})
    add("storm-phase-failed", "storm.save", {STORM_SAVE_PATH: _json(
        dict(_storm_fixture("correct-save.json"), passed=False, failure_reason="refused"))})
    add("storm-load-drops-storm", "storm.load", {STORM_LOAD_PATH: _json(_storm_fixture("missing-load.json"))})
    add("storm-load-reseeded", "storm.load", {STORM_LOAD_PATH: _json(_storm_fixture("reseed-load.json"))})
    add("storm-load-reset", "storm.load", {STORM_LOAD_PATH: _json(_storm_fixture("reset-load.json"))})
    add("storm-other-session", "storm.load", {STORM_LOAD_PATH: _json(
        dict(_storm_fixture("correct-load.json"), session_dir_name="elsewhere"))})
    add("seal-empty", "storm.seal", {"seal.json": _seal(())})
    add("seal-absent", "storm.seal", {})
    for name, (_, _, expected, _) in GTESTS.items():
        names = _wildcard_names(name)
        add(f"gtest-{name}-failed", "gtest." + name, {"gtest.json": _gtest_json(names, fail=names[0])})
        add(f"gtest-{name}-skipped", "gtest." + name, {"gtest.json": _gtest_json(names, skip=names[-1])})
        add(f"gtest-{name}-dropped", "gtest." + name, {"gtest.json": _gtest_json(names, drop=names[-1])})
    return cases


if __name__ == "__main__":
    raise SystemExit(main())
