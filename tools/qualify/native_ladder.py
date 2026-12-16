#!/usr/bin/env python3
"""Capture Ladder stations and byte evidence for the native evidence batch.

The family plans, per world preset, the independent station discovery and one
hidden QA capture over the five fixed views plus the discovered stations (31
stations over default, mountains, archipelago and cave_dense), the native
vertex-quantisation tests, the terrain shader contract, the retained traversal
counts and the reviewer border-crop index.

It reproduces the non-timing guards of the native Ladder gate on the raw
artifacts: the independent oracle (`far_ladder_oracle.validate_artifact` with
renderer `ladder` and a manifest), session authority at every station, the
visual station predicates and the water, sand and sliver checks. Each visual
predicate is scored on its own and never through the raw `passed` aggregate,
which includes timing.

Two comparison cells are never a pass without declared before-images:

* the byte comparison, until an approved archived baseline of the same script,
  coverage, mode and frame range is declared. The 28-byte parent and the compact
  pre-follow-up baseline are two distinct claims; neither stands in for the
  other. No stride arithmetic is ever used;
* the before/after image pairs, until pair keys are declared for every preset.

An undeclared or incomparable baseline is `pending_review`, never `pass` and
never `fail`. Counts that come from a different script than the plan pins are a
`fail` of the count origin.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import math
import sys
from pathlib import Path
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
for _directory in (HERE, ROOT / "tools" / "gates"):
    if str(_directory) not in sys.path:
        sys.path.insert(0, str(_directory))

import far_horizon_manifest as stations_tool  # noqa: E402
import far_ladder_oracle as oracle  # noqa: E402
import native_images  # noqa: E402
import native_plan as np_  # noqa: E402
import station_discovery_contract as discovery  # noqa: E402

FAMILY = "ladder"
ISSUES_DEFAULT = (1418,)
SEED = stations_tool.SEED
PRESETS = tuple(stations_tool.PRESETS)
FIXED = tuple(oracle.STATIONS)
DISCOVERED = {preset: len(list(stations_tool.queries(preset))) for preset in PRESETS}
EXPECTED_STATIONS = {preset: len(FIXED) + DISCOVERED[preset] for preset in PRESETS}
STATION_TOTAL = 31
TIMED_RUN_SECONDS = 680
OUTER_GUARD_SECONDS = max(180, TIMED_RUN_SECONDS + 120)
GTEST_TIMEOUT_SECONDS = 600
HELPER_TIMEOUT_SECONDS = 120
WATER_PRESETS = ("mountains", "archipelago")
OPEN_WATER_PRESETS = ("archipelago",)

# Thresholds the native gate reads from the artifact; the artifact must agree with these pins.
# The far-attributable sliver budget scales with the capture height, so it is not pinned.
THRESHOLDS = {"max_below_horizon_sky_ratio": 0.02, "max_boundary_band_sky_ratio": 0.02,
              "max_boundary_band_void_clusters": 0, "min_boundary_band_water_ratio_open_sea": 0.05,
              "max_boundary_band_sand_flat_ratio": 0.20}

STATIONS_PATH = "work/stations.json"
DISCOVERY_PATH = "work/stations.discovery.json"
ORACLE_PATH = "work/artifacts/farlod-horizon-ladder-oracle.json"
VISUAL_PATH = "work/artifacts/farlod-horizon-visual.json"
SCREENSHOT_DIR = "work/artifacts/screenshots"
GTEST_PATH = "work/gtest.json"
COUNTS_PATH = "work/counts.json"
CROPS_PATH = "work/crops.json"
VISUAL_SCHEMA = "luminumbra.farlod_horizon.visual.v1"
IMPORT_SCHEMA = "luminumbra.ladder_import.v1"
CROPS_SCHEMA = "luminumbra.ladder_border_crops.v1"
MAX_IMPORT_BYTES = 32 * 1024 * 1024

QUANT_SUITES = ("FarTileVertexQuantisation", "FarTileVertexCracks", "FarTileVertexNormals",
                "FarTileVertexOrder")
QUANT_UPLOAD_TEST = ("FarVolumeUpload", "AllTierWetPlaneTraversalChargesOnlySharedCompactVertices")
QUANT_FILTER = ":".join([f"{suite}.*" for suite in QUANT_SUITES] + [".".join(QUANT_UPLOAD_TEST)])
SHADER_TEST = "tools/ci/test_terrain_shader_contract.py"

TIERS = (1, 2, 3, 4, 5)
CROP_SUBJECTS = tuple(f"tier{tier}" for tier in TIERS) + tuple(
    f"tier{tier}-tier{tier + 1}" for tier in TIERS[:-1])
CROP_WETNESS = ("dry", "wet")
CROP_CELLS = tuple((subject, wet) for subject in CROP_SUBJECTS for wet in CROP_WETNESS)
CROP_FINDINGS = ("cracks", "shifted_normals", "precision_artefacts")

# Two separate claims: the 28-byte parent and the compact pre-follow-up baseline.
PARENT_KIND = "parent_28_byte_2fb5e28dea"
BASELINE_KINDS = {
    PARENT_KIND: {"short": "parent", "vertex_bytes": 28, "commit": "2fb5e28dea"},
    "compact_pre_followup": {"short": "compact", "vertex_bytes": None, "commit": None},
}
BASELINE_FIELDS = ("kind", "commit", "vertex_bytes", "script_sha256", "coverage", "mode",
                   "counts", "approval_sha256")
COUNT_FIELDS = ("frames", "frame_range", "frame_sum_peak_total_bytes", "upload_bytes_sum",
                "successful_upload_bytes_sum")
COMPARED_AT_MOST = ("upload_bytes_sum", "successful_upload_bytes_sum")


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

def _config(inputs: Mapping[str, Any]) -> dict:
    config = inputs["families"][FAMILY]
    np_.expect_mapping(config, FAMILY, ("baselines", "count_script", "discovery_inputs_sha256", "issues",
                                       "lane", "review_pairs"), ("count_script", "lane"))
    return config


def _count_script(config: Mapping[str, Any]) -> dict:
    script = config["count_script"]
    np_.expect_mapping(script, "count script", ("sha256", "coverage", "mode"),
                       ("sha256", "coverage", "mode"))
    if not np_.is_sha256(script["sha256"]) or not all(
            isinstance(script[name], str) and script[name] for name in ("coverage", "mode")):
        raise np_.PlanError("bad-count-script")
    return dict(script)


def _int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _counts_shape(counts: Any) -> bool:
    return (isinstance(counts, dict) and set(counts) == set(COUNT_FIELDS)
            and all(_int(counts[name]) and counts[name] >= 0 for name in COUNT_FIELDS if name != "frame_range")
            and isinstance(counts["frame_range"], list) and len(counts["frame_range"]) == 2
            and all(_int(item) and item >= 0 for item in counts["frame_range"])
            and counts["frame_range"][0] <= counts["frame_range"][1])


def _baselines(config: Mapping[str, Any]) -> list[dict]:
    """Validate the declared historical baselines. An empty list is allowed: the claim stays pending."""
    result, seen = [], set()
    parent = BASELINE_KINDS[PARENT_KIND]
    for entry in config.get("baselines", []):
        np_.expect_mapping(entry, "baseline", BASELINE_FIELDS,
                           ("kind", "commit", "vertex_bytes", "script_sha256", "coverage", "mode", "counts"))
        kind = entry["kind"]
        if kind not in BASELINE_KINDS or kind in seen:
            raise np_.PlanError("bad-baseline-kind", str(kind))
        seen.add(kind)
        rule = BASELINE_KINDS[kind]
        commit = entry["commit"]
        if not isinstance(commit, str) or not 10 <= len(commit) <= 40 or any(
                c not in "0123456789abcdef" for c in commit):
            raise np_.PlanError("bad-baseline-commit", kind)
        if rule["commit"] is not None and not commit.startswith(rule["commit"]):
            raise np_.PlanError("baseline-kind-mismatch", f"{kind} is not that commit")
        if rule["commit"] is None and commit.startswith(parent["commit"]):
            raise np_.PlanError("baseline-kind-mismatch", f"{kind} cannot be the parent commit")
        vertex_bytes = entry["vertex_bytes"]
        if not _int(vertex_bytes) or vertex_bytes < 1:
            raise np_.PlanError("bad-baseline-vertex-bytes", kind)
        if rule["vertex_bytes"] is not None and vertex_bytes != rule["vertex_bytes"]:
            raise np_.PlanError("baseline-kind-mismatch", f"{kind} needs {rule['vertex_bytes']} byte vertices")
        if rule["vertex_bytes"] is None and vertex_bytes == parent["vertex_bytes"]:
            raise np_.PlanError("baseline-kind-mismatch", f"{kind} cannot be 28 byte vertices")
        if not np_.is_sha256(entry["script_sha256"]) or not all(
                isinstance(entry[name], str) and entry[name] for name in ("coverage", "mode")):
            raise np_.PlanError("bad-baseline-script", kind)
        if not _counts_shape(entry["counts"]):
            raise np_.PlanError("bad-baseline-counts", kind)
        if "approval_sha256" in entry and not np_.is_sha256(entry["approval_sha256"]):
            raise np_.PlanError("bad-baseline-approval", kind)
        result.append(copy.deepcopy(entry))
    return sorted(result, key=lambda item: item["kind"])


def _pair_ids(config: Mapping[str, Any]) -> tuple[list[str], bool]:
    """Required pair ids, and whether every preset has a before/after pair declared."""
    ids, scenes = [], set()
    for key in config.get("review_pairs", []):
        checked = native_images.validate_key(key)
        ids.append(native_images.pair_id(checked))
        scenes.add(checked["scene"])
    return sorted(ids), all(f"ladder-{preset}" in scenes for preset in PRESETS)


def horizon_argv(preset: str) -> tuple[str, ...]:
    return ("{executable}", "--scenario", "farlod_horizon_smoke", "--auto-create-world",
            "--auto-enter-world", "--timed-run", str(TIMED_RUN_SECONDS), "--world-preset", preset,
            "--station-manifest", f"{{station_manifest_{preset}}}", "--hidden-window", "--no-audio",
            "--no-ui", "--crash-dir", "{crash_dir}", "--runtime-artifact-dir", "{runtime_artifact_dir}",
            "--runtime-root", "{dir_runtime_root}", "--save-root", "{save_root}")


def horizon_outputs() -> tuple[np_.OutputSpec, ...]:
    outputs = [np_.OutputSpec("oracle", ORACLE_PATH), np_.OutputSpec("visual", VISUAL_PATH)]
    for name in FIXED:
        outputs.append(np_.OutputSpec("screenshot", f"{SCREENSHOT_DIR}/farlod-horizon-{name}.ppm"))
    return tuple(outputs)


def recipes(inputs: Mapping[str, Any]) -> list[np_.Recipe]:
    config = _config(inputs)
    lane = config["lane"]
    issues = tuple(config.get("issues", ISSUES_DEFAULT))
    script = _count_script(config)
    baselines = _baselines(config)
    pair_ids, pairs_declared = _pair_ids(config)
    pin = config.get("discovery_inputs_sha256", "")
    if pin and not np_.is_sha256(pin):
        raise np_.PlanError("bad-discovery-inputs-pin")
    if sum(EXPECTED_STATIONS.values()) != STATION_TOTAL:
        raise np_.PlanError("station-total", f"expected {STATION_TOTAL}, derived {sum(EXPECTED_STATIONS.values())}")
    recipes_: list[np_.Recipe] = []
    for preset in PRESETS:
        stations = np_.Job(
            id=f"{lane}/{FAMILY}/stations-{preset}", family=FAMILY, issues=issues, kind="native",
            role="python",
            argv=("{executable}", "-B", "{far_horizon_manifest}", "--discovery", "{station_discovery}",
                  "--preset", preset, "--out", "{work_dir}/stations.json"),
            outputs=(np_.OutputSpec("station_manifest", STATIONS_PATH),
                     np_.OutputSpec("station_discovery", DISCOVERY_PATH)),
            timeout_seconds=HELPER_TIMEOUT_SECONDS, timeout_source="native_ladder.HELPER_TIMEOUT_SECONDS",
            seed=SEED,
            attributes={"part": "stations", "preset": preset, "candidate": inputs["candidate"],
                        "expected_discovered": DISCOVERED[preset], "discovery_inputs_sha256": pin,
                        "watch_files": ["far_horizon_manifest", "station_discovery"]})
        horizon = np_.Job(
            id=f"{lane}/{FAMILY}/horizon-{preset}", family=FAMILY, issues=issues, kind="native",
            role="client_qa", argv=horizon_argv(preset), outputs=horizon_outputs(),
            timeout_seconds=OUTER_GUARD_SECONDS,
            timeout_source="validate-engine-frontier.ps1 Test-FarLodHorizon outer guard",
            depends=(stations.id,), seed=SEED,
            attributes={"part": "horizon", "preset": preset, "candidate": inputs["candidate"],
                        "expected_stations": EXPECTED_STATIONS[preset], "fixed_stations": list(FIXED),
                        "thresholds": dict(THRESHOLDS),
                        "watch_files": [f"station_manifest_{preset}"],
                        "binds_dependency_output": {"name": f"station_manifest_{preset}",
                                                    "job": stations.id, "path": STATIONS_PATH}})
        recipes_.append(np_.Recipe(
            id=f"horizon-{preset}", family=FAMILY, issues=issues, jobs=(stations, horizon),
            description=f"{preset}: independent discovery and the hidden Ladder capture"))
    quantisation = np_.Job(
        id=f"{lane}/{FAMILY}/quantisation-tests", family=FAMILY, issues=issues, kind="native",
        role="gtest",
        argv=("{executable}", f"--gtest_filter={QUANT_FILTER}", "--gtest_output=json:{work_dir}/gtest.json"),
        outputs=(np_.OutputSpec("gtest", GTEST_PATH),), timeout_seconds=GTEST_TIMEOUT_SECONDS,
        timeout_source="native_ladder.GTEST_TIMEOUT_SECONDS", seed=SEED,
        attributes={"part": "quantisation", "filter": QUANT_FILTER, "suites": list(QUANT_SUITES),
                    "upload_test": ".".join(QUANT_UPLOAD_TEST)})
    shader = np_.Job(
        id=f"{lane}/{FAMILY}/shader-contract", family=FAMILY, issues=issues, kind="native",
        role="python", argv=("{executable}", "-B", "{terrain_shader_contract_test}"), outputs=(),
        timeout_seconds=HELPER_TIMEOUT_SECONDS, timeout_source="native_ladder.HELPER_TIMEOUT_SECONDS",
        seed=SEED, attributes={"part": "shader", "test": SHADER_TEST,
                               "watch_files": ["terrain_shader_contract_test"]})
    recipes_.append(np_.Recipe(id="quantisation", family=FAMILY, issues=issues, jobs=(quantisation, shader),
                               description="native vertex quantisation tests and the terrain shader contract"))
    counts = np_.Job(
        id=f"{lane}/{FAMILY}/traversal-counts", family=FAMILY, issues=issues, kind="import",
        role="python",
        argv=("{executable}", "-B", "{native_ladder}", "import", "--kind", "counts", "--source",
              "{traversal_report}", "--out", "{work_dir}/counts.json"),
        outputs=(np_.OutputSpec("counts", COUNTS_PATH),), timeout_seconds=HELPER_TIMEOUT_SECONDS,
        timeout_source="native_ladder.HELPER_TIMEOUT_SECONDS", seed=SEED,
        attributes={"part": "counts", "count_script": script, "baselines": baselines,
                    "baselines_declared": [item["kind"] for item in baselines],
                    "watch_files": ["native_ladder", "traversal_report"]})
    recipes_.append(np_.Recipe(id="byte-evidence", family=FAMILY, issues=issues, jobs=(counts,),
                               description="retained traversal counts and the historical comparison"))
    crops = np_.Job(
        id=f"{lane}/{FAMILY}/border-crops", family=FAMILY, issues=issues, kind="import",
        role="python",
        argv=("{executable}", "-B", "{native_ladder}", "import", "--kind", "crops", "--source",
              "{border_crop_index}", "--out", "{work_dir}/crops.json"),
        outputs=(np_.OutputSpec("crops", CROPS_PATH),), timeout_seconds=HELPER_TIMEOUT_SECONDS,
        timeout_source="native_ladder.HELPER_TIMEOUT_SECONDS", seed=SEED,
        attributes={"part": "crops", "cells": [f"{subject}/{wet}" for subject, wet in CROP_CELLS],
                    "required_pair_ids": pair_ids, "review_pairs_declared": pairs_declared,
                    "watch_files": ["native_ladder", "border_crop_index"]})
    recipes_.append(np_.Recipe(id="border-review", family=FAMILY, issues=issues, jobs=(crops,),
                               description="reviewer border crops and the before/after pairs"))
    return recipes_


# --------------------------------------------------------------------------
# Observation helpers
# --------------------------------------------------------------------------

def _json(raw: bytes | None) -> Any:
    """Strict JSON, or None when the bytes are absent or unreadable."""
    if raw is None:
        return None
    try:
        return np_.loads_strict(raw)
    except (np_.NativeBatchError, ValueError):
        return None


def _flag(name: str, ok: bool, source: str) -> dict:
    return np_.observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                           limit_source=source)


def _count(name: str, value: int, expected: int, source: str, unit: str = "stations") -> dict:
    return np_.observation(name, value, unit, rule="equals", limit=expected, limit_source=source)


_CAUGHT = (ValueError, TypeError, KeyError, IndexError, AttributeError)


def _finite(value: Any) -> bool:
    return type(value) in (int, float) and math.isfinite(value)


# --------------------------------------------------------------------------
# Observation: stations
# --------------------------------------------------------------------------

def _observe_stations(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    preset = job.attributes["preset"]
    source = "far_horizon_manifest.build_manifest"
    raw_manifest, raw_documents = files.get(STATIONS_PATH), files.get(DISCOVERY_PATH)
    if raw_manifest is None or raw_documents is None:
        reason = "station manifest or discovery documents absent"
        names = ("manifest_matches_discovery", "discovery_revision_is_candidate", "discovery_inputs_identity")
        entries = [np_.missing_observation(name, "flag", reason) for name in names]
        entries.append(np_.missing_observation("discovered_stations", "stations", reason))
        return np_.observations_document(job.id, entries)
    manifest, documents = _json(raw_manifest), _json(raw_documents)
    matches = revision = identity = False
    discovered = 0
    evidence: dict[str, Any] = {"preset": preset}
    try:
        if not isinstance(manifest, dict) or not isinstance(documents, list):
            raise ValueError("unreadable")
        oracle.validate_manifest(manifest)
        rebuilt = stations_tool.build_manifest(preset, documents)
        matches = rebuilt == manifest and manifest["world_preset"] == preset and manifest["seed"] == SEED
        revisions = {document["engine_revision"] for document in documents}
        inputs = {document["inputs_sha256"] for document in documents}
        revision = revisions == {job.attributes["candidate"]}
        pin = job.attributes["discovery_inputs_sha256"]
        identity = len(inputs) == 1 and (not pin or inputs == {pin})
        discovered = len(manifest["stations"])
        evidence.update(manifest_stations=[{"name": row["name"], "kind": row["kind"], "pose": row["pose"]}
                                           for row in manifest["stations"]],
                        engine_revision=sorted(revisions)[0] if len(revisions) == 1 else "",
                        inputs_sha256=sorted(inputs)[0] if len(inputs) == 1 else "")
    except _CAUGHT:
        pass
    entries = [_flag("manifest_matches_discovery", matches, source),
               _flag("discovery_revision_is_candidate", revision,
                     "station_discovery_contract.validate on the candidate revision"),
               _flag("discovery_inputs_identity", identity,
                     "station_discovery_contract.validate on the input digest"),
               _count("discovered_stations", discovered, job.attributes["expected_discovered"],
                      "far_horizon_manifest.queries")]
    return np_.observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Observation: horizon capture
# --------------------------------------------------------------------------

def derive_manifest(artifact: Mapping[str, Any]) -> dict:
    """The manifest implied by the artifact rows after the five fixed views."""
    rows = artifact["stations"][len(FIXED):]
    return {"schema": oracle.MANIFEST_SCHEMA, "world_preset": artifact["world_preset"],
            "seed": artifact["world_seed"],
            "stations": [{"name": row["name"], "kind": row["kind"], "pose": row["requested_pose"]}
                         for row in rows]}


def oracle_problem(artifact: Any, preset: str) -> tuple[str, dict]:
    """Why the oracle artifact is refused (empty when valid), and the derived manifest."""
    try:
        if not isinstance(artifact, dict) or not isinstance(artifact.get("stations"), list):
            return "oracle artifact unreadable", {}
        derived = derive_manifest(artifact)
        if artifact["world_preset"] != preset:
            return "wrong world preset", {}
        result = oracle.validate_artifact(artifact, "ladder", manifest=derived)
        if result.get("Mode") != "ladder" or result.get("LadderChecked") is not True:
            return "wrong-mode artifact", {}
        if any(row["snapshot"].get("authority_kind") != "session" for row in artifact["stations"]):
            return "Ladder needs session authority at every station", {}
        return "", derived
    except (*_CAUGHT, oracle.ArtifactError) as error:
        return f"{type(error).__name__}: {str(error)[:160]}", {}


def _ratio(value: Any) -> float | None:
    return float(value) if _finite(value) else None


def visual_checks(visual: Any, artifact: Mapping[str, Any], preset: str) -> dict[str, Any]:
    """The non-timing predicates of Test-FarLodHorizon, scored one by one from the raw rows."""
    result: dict[str, Any] = {name: False for name in _VISUAL_FLAGS}
    result["raw_passed"] = None
    if not isinstance(visual, dict) or visual.get("schema") != VISUAL_SCHEMA:
        return result
    rows, aggregates = visual.get("stations"), visual.get("aggregates")
    thresholds, water, gl = visual.get("thresholds"), visual.get("far_water"), visual.get("gl_debug")
    if not (isinstance(rows, list) and isinstance(aggregates, dict) and isinstance(thresholds, dict)
            and isinstance(water, dict) and isinstance(gl, dict)):
        return result
    result["raw_passed"] = visual.get("passed") if isinstance(visual.get("passed"), bool) else None
    oracle_rows = artifact["stations"]
    count = len(rows)
    ok = (count > 0 and count == len(oracle_rows) and aggregates.get("captured_stations") == count
          and aggregates.get("expected_stations") == count and visual.get("world_preset") == preset)
    for row, retained in zip(rows, oracle_rows):
        camera = row.get("camera") if isinstance(row, dict) else None
        if not (isinstance(camera, dict) and row.get("name") == retained["name"]
                and isinstance(row.get("passed"), bool) and row["passed"]):
            ok = False
            continue
        for axis in ("world_x", "world_y", "world_z"):
            if camera.get(axis) != retained["camera"][axis]:
                ok = False
    result["visual_stations_match"] = ok
    result["thresholds_pinned"] = all(thresholds.get(name) == value for name, value in THRESHOLDS.items())
    result["gl_clean"] = _int(gl.get("errors")) and gl["errors"] == 0
    enforced = thresholds.get("sky_ratio_enforced") is True
    resolved = leaks = voids = 0
    sliver_max = 0
    sliver_ok = True
    for row in rows:
        try:
            band, horizon, sliver = row["boundary_band"], row["horizon"], row["sky_sliver"]
            if band["resolved"] is True:
                resolved += 1
                if enforced and not (_ratio(band["band_sky_ratio"]) is not None
                                     and band["band_sky_ratio"] < THRESHOLDS["max_boundary_band_sky_ratio"]):
                    leaks += 1
                if not (_int(band["void_cluster_count"])
                        and band["void_cluster_count"] <= THRESHOLDS["max_boundary_band_void_clusters"]):
                    voids += 1
            if enforced and not (_ratio(horizon["below_horizon_sky_ratio"]) is not None and
                                 horizon["below_horizon_sky_ratio"] < THRESHOLDS["max_below_horizon_sky_ratio"]):
                leaks += 1
            if horizon["void_cluster_count"] != 0:
                voids += 1
            px = sliver["far_attributable_sliver_px"]
            if not _int(px) or px < 0:
                sliver_ok = False
            else:
                sliver_max = max(sliver_max, px)
        except _CAUGHT:
            leaks += 1
            voids += 1
            sliver_ok = False
    result["bands_resolved"] = resolved > 0 and aggregates.get("bands_resolved") == resolved
    result["no_sky_leak"] = leaks == 0
    result["no_void_cluster"] = voids == 0
    budget = thresholds.get("max_far_attributable_sliver_px")
    result["sliver"] = (sliver_ok and _int(budget) and budget > 0 and sliver_max <= budget
                        and aggregates.get("max_far_attributable_sliver_px") == sliver_max)
    submitted = [row["snapshot"].get("submitted_water_indices") for row in oracle_rows]
    drawn = max((value for value in submitted if _int(value)), default=0)
    result["water_sheet"] = preset not in WATER_PRESETS or drawn > 0
    ratio = _ratio(aggregates.get("max_boundary_band_water_ratio"))
    result["open_sea_water"] = preset not in OPEN_WATER_PRESETS or (
        ratio is not None and ratio >= THRESHOLDS["min_boundary_band_water_ratio_open_sea"])
    elevated = _ratio(water.get("elevated_boundary_band_sand_flat_ratio"))
    result["sand_flat"] = isinstance(water.get("elevated_band_resolved"), bool) and elevated is not None and (
        not water["elevated_band_resolved"] or elevated < THRESHOLDS["max_boundary_band_sand_flat_ratio"])
    result["aggregates_agree"] = (aggregates.get("max_far_attributable_sliver_px") == sliver_max
                                  and _int(aggregates.get("bands_resolved")))
    result["max_water_sheet_draws"] = drawn
    result["max_far_attributable_sliver_px"] = sliver_max
    return result


_VISUAL_FLAGS = ("visual_stations_match", "thresholds_pinned", "gl_clean", "bands_resolved", "no_sky_leak",
                 "no_void_cluster", "water_sheet", "open_sea_water", "sand_flat", "sliver",
                 "aggregates_agree")


def _observe_horizon(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    preset = job.attributes["preset"]
    raw_oracle, raw_visual = files.get(ORACLE_PATH), files.get(VISUAL_PATH)
    if raw_oracle is None or raw_visual is None:
        reason = "oracle or visual artifact absent"
        names = ("oracle_valid", "session_authority", *_VISUAL_FLAGS)
        entries = [np_.missing_observation(name, "flag", reason) for name in names]
        entries += [np_.missing_observation("stations_validated", "stations", reason),
                    np_.missing_observation("fixed_screenshots", "screenshots", reason)]
        return np_.observations_document(job.id, entries)
    artifact, visual = _json(raw_oracle), _json(raw_visual)
    problem, derived = oracle_problem(artifact, preset)
    valid = not problem
    entries = [_flag("oracle_valid", valid, "far_ladder_oracle.validate_artifact renderer ladder + manifest")]
    evidence: dict[str, Any] = {"preset": preset, "oracle_refusal": problem}
    if valid:
        entries.append(_flag("session_authority", True, "snapshot.authority_kind == session"))
        entries.append(_count("stations_validated", len(artifact["stations"]),
                              job.attributes["expected_stations"], "far_horizon_manifest.queries + fixed views"))
        checks = visual_checks(visual, artifact, preset)
        evidence["derived_stations"] = derived["stations"]
        evidence["world_seed"] = derived["seed"]
        evidence["max_water_sheet_draws"] = checks.pop("max_water_sheet_draws", 0)
        evidence["max_far_attributable_sliver_px"] = checks.pop("max_far_attributable_sliver_px", 0)
        evidence["visual_raw_passed"] = checks.pop("raw_passed")
        source = "validate-engine-frontier.ps1 Test-FarLodHorizon non-timing guards"
        entries += [_flag(name, bool(checks[name]), source) for name in _VISUAL_FLAGS]
    else:
        entries.append(np_.missing_observation("session_authority", "flag", "oracle artifact refused"))
        entries.append(_count("stations_validated", 0, job.attributes["expected_stations"],
                              "far_horizon_manifest.queries + fixed views"))
        entries += [np_.missing_observation(name, "flag", "oracle artifact refused") for name in _VISUAL_FLAGS]
    screenshots = {}
    for name in FIXED:
        raw = files.get(f"{SCREENSHOT_DIR}/farlod-horizon-{name}.ppm")
        if raw is not None and raw.startswith(b"P6\n"):
            screenshots[name] = hashlib.sha256(raw).hexdigest()
    evidence["screenshots"] = screenshots
    entries.append(_count("fixed_screenshots", len(screenshots), len(FIXED),
                          "ScenarioRunnerCapture screenshots/farlod-horizon-<station>.ppm", "screenshots"))
    return np_.observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Observation: native tests
# --------------------------------------------------------------------------

def quantisation_problem(raw: bytes | None) -> str:
    """Why a gtest report does not show the planned quantisation tests running clean; empty when clean."""
    if raw is None:
        return "gtest JSON report was not written"
    data = _json(raw)
    if not isinstance(data, dict):
        return "gtest JSON report unreadable"
    if data.get("failures") != 0 or data.get("errors") != 0:
        return "gtest reported a failure"
    executed: dict[str, list[str]] = {}
    for suite in data.get("testsuites") or []:
        if not isinstance(suite, dict):
            return "gtest suite unreadable"
        name = suite.get("name")
        for case in suite.get("testsuite") or []:
            if not isinstance(case, dict):
                return "gtest case unreadable"
            if case.get("failures"):
                return f"{name}.{case.get('name')} failed"
            if case.get("status") == "RUN" and case.get("result") == "COMPLETED":
                executed.setdefault(str(name), []).append(str(case.get("name")))
    allowed = set(QUANT_SUITES) | {QUANT_UPLOAD_TEST[0]}
    if set(executed) - allowed:
        return "an unplanned suite ran"
    for suite in QUANT_SUITES:
        if not executed.get(suite):
            return f"{suite} executed no test"
    if executed.get(QUANT_UPLOAD_TEST[0]) != [QUANT_UPLOAD_TEST[1]]:
        return "the shared-vertex upload traversal test did not run"
    return ""


def _observe_quantisation(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get(GTEST_PATH)
    if raw is None:
        return np_.observations_document(job.id, [np_.missing_observation(
            "quantisation_tests_clean", "flag", "gtest.json absent")])
    problem = quantisation_problem(raw)
    return np_.observations_document(job.id, [_flag("quantisation_tests_clean", not problem,
                                                    "native gtest JSON report")], {"refusal": problem})


# --------------------------------------------------------------------------
# Observation: traversal counts and the historical comparison
# --------------------------------------------------------------------------

def count_summary(frames: Any) -> dict:
    """Per-tier and full-frame byte counts over the frames, from the raw rows only."""
    if not isinstance(frames, list) or not frames:
        raise ValueError("no frames")
    peaks, uploads, kept = [0] * len(TIERS), [0] * len(TIERS), [0] * len(TIERS)
    frame_peak, previous = 0, -1
    for frame in frames:
        if not isinstance(frame, dict) or not _int(frame.get("render_frame")) or frame["render_frame"] <= previous:
            raise ValueError("frames out of order")
        previous = frame["render_frame"]
        tiers = frame.get("tiers")
        if not isinstance(tiers, list) or [row.get("tier") for row in tiers] != list(TIERS):
            raise ValueError("a frame lacks its five tiers")
        total = 0
        for row in tiers:
            memory, work = row["memory"], row["work"]
            values = (memory["total_bytes"], work["upload_bytes"], work["successful_upload_bytes"])
            if not all(_int(value) and value >= 0 for value in values):
                raise ValueError("bad byte counter")
            index = row["tier"] - 1
            peaks[index] = max(peaks[index], values[0])
            uploads[index] += values[1]
            kept[index] += values[2]
            total += values[0]
        frame_peak = max(frame_peak, total)
    return {"frames": len(frames), "frame_range": [frames[0]["render_frame"], frames[-1]["render_frame"]],
            "per_tier_peak_total_bytes": peaks, "frame_sum_peak_total_bytes": frame_peak,
            "per_tier_upload_bytes": uploads, "upload_bytes_sum": sum(uploads),
            "per_tier_successful_upload_bytes": kept, "successful_upload_bytes_sum": sum(kept)}


def compare_baseline(entry: Mapping[str, Any], script: Mapping[str, Any], current: Mapping[str, Any]) -> dict:
    """One declared baseline against the current counts."""
    counts = entry["counts"]
    if (entry["script_sha256"], entry["coverage"], entry["mode"]) != (
            script["sha256"], script["coverage"], script["mode"]):
        return {"state": "incomparable", "reason": "different script, coverage or mode"}
    if counts["frame_range"] != current["frame_range"] or counts["frames"] != current["frames"]:
        return {"state": "incomparable", "reason": "different tick range"}
    if entry.get("approval_sha256") != np_.canonical_digest(counts):
        return {"state": "incomparable", "reason": "baseline is not approved"}
    reduced = (current["frame_sum_peak_total_bytes"] < counts["frame_sum_peak_total_bytes"]
               and all(current[name] <= counts[name] for name in COMPARED_AT_MOST))
    delta = {name: counts[name] - current[name]
             for name in ("frame_sum_peak_total_bytes", *COMPARED_AT_MOST)}
    return {"state": "reduced" if reduced else "regressed", "reason": "", "delta_bytes": delta}


def _observe_counts(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    declared = {entry["kind"]: entry for entry in job.attributes["baselines"]}
    script = job.attributes["count_script"]
    if files.get(COUNTS_PATH) is None:
        entries = [np_.missing_observation(name, "flag", "counts.json absent")
                   for name in ("counts_valid", "counts_origin")]
        for kind, rule in BASELINE_KINDS.items():
            entries.append(_flag(f"{rule['short']}_declared", kind in declared, "plan baselines"))
        return np_.observations_document(job.id, entries)
    document = _json(files.get(COUNTS_PATH))
    current: dict | None = None
    valid = origin = False
    evidence: dict[str, Any] = {"count_script": script}
    try:
        if (not isinstance(document, dict) or document.get("schema") != IMPORT_SCHEMA
                or document.get("kind") != "counts" or not np_.is_sha256(document.get("source_sha256"))
                or not isinstance(document.get("document"), dict)):
            raise ValueError("unreadable counts import")
        envelope = document["document"]
        np_.expect_mapping(envelope, "traversal report",
                           ("far_budget", "script_sha256", "coverage", "mode", "vertex_bytes"),
                           ("far_budget", "script_sha256", "coverage", "mode"))
        current = count_summary(envelope["far_budget"]["frames"])
        valid = True
        origin = (envelope["script_sha256"], envelope["coverage"], envelope["mode"]) == (
            script["sha256"], script["coverage"], script["mode"])
        evidence["reported_script"] = {"sha256": envelope["script_sha256"], "coverage": envelope["coverage"],
                                       "mode": envelope["mode"]}
        evidence["current"] = current
        evidence["current_vertex_bytes"] = envelope.get("vertex_bytes")
        evidence["source_sha256"] = document["source_sha256"]
    except (*_CAUGHT, np_.NativeBatchError):
        current = None
    entries = [_flag("counts_valid", valid, "native_ladder.count_summary over the retained far_budget frames"),
               _flag("counts_origin", valid and origin, "plan count_script pin")]
    claims: dict[str, Any] = {}
    for kind, rule in BASELINE_KINDS.items():
        short = rule["short"]
        entry = declared.get(kind)
        entries.append(_flag(f"{short}_declared", entry is not None, "plan baselines"))
        if entry is None:
            claims[kind] = {"state": "undeclared", "reason": "no archived baseline declared"}
            continue
        if current is None or not origin:
            claims[kind] = {"state": "incomparable", "reason": "current counts are not valid for this script"}
            entries.append(_flag(f"{short}_comparable", False, "native_ladder.compare_baseline"))
            continue
        verdict = compare_baseline(entry, script, current)
        claims[kind] = verdict
        entries.append(_flag(f"{short}_comparable", verdict["state"] != "incomparable",
                             "native_ladder.compare_baseline"))
        if verdict["state"] != "incomparable":
            entries.append(_flag(f"{short}_reduced", verdict["state"] == "reduced",
                                 "native_ladder.compare_baseline"))
    evidence["claims"] = claims
    return np_.observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Observation: border crops
# --------------------------------------------------------------------------

def crop_cells(index: Any) -> tuple[dict, bool]:
    """Valid, distinct reviewer cells by (subject, wetness), and whether the index shape is valid."""
    cells: dict[tuple[str, str], dict] = {}
    if not isinstance(index, dict) or index.get("schema") != CROPS_SCHEMA or not (
            isinstance(index.get("reviewer"), str) and index["reviewer"]) or not isinstance(
            index.get("cells"), list):
        return cells, False
    valid = True
    for cell in index["cells"]:
        try:
            key = (cell["subject"], cell["wetness"])
            rect = cell["crop"]
            findings = cell["findings"]
            good = (key in CROP_CELLS and key not in cells and isinstance(rect, list) and len(rect) == 4
                    and all(_int(item) and item >= 0 for item in rect) and rect[2] > 0 and rect[3] > 0
                    and np_.is_sha256(cell["source_sha256"]) and isinstance(findings, dict)
                    and set(findings) == set(CROP_FINDINGS)
                    and all(isinstance(findings[name], bool) for name in CROP_FINDINGS))
        except _CAUGHT:
            good = False
        if good:
            cells[key] = cell
        else:
            valid = False
    return cells, valid


def _observe_crops(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get(CROPS_PATH)
    if raw is None:
        entries = [np_.missing_observation(name, unit, "crops.json absent") for name, unit in (
            ("crop_index_valid", "flag"), ("crop_cells", "cells"), ("crop_findings", "cells"))]
        return np_.observations_document(job.id, entries)
    document = _json(raw)
    index = document.get("document") if isinstance(document, dict) and document.get("kind") == "crops" else None
    cells, valid = crop_cells(index)
    found = sum(1 for cell in cells.values() if any(cell["findings"].values()))
    source = "reviewer border-crop index"
    entries = [_flag("crop_index_valid", valid, source),
               _count("crop_cells", len(cells), len(CROP_CELLS), source, "cells"),
               _count("crop_findings", found, 0, source, "cells")]
    evidence = {"reviewer": index.get("reviewer", "") if isinstance(index, dict) else "",
                "review_pairs_declared": bool(job.attributes["review_pairs_declared"]),
                "missing_cells": [f"{subject}/{wet}" for subject, wet in CROP_CELLS if (subject, wet) not in cells],
                "static_review_only": True}
    return np_.observations_document(job.id, entries, evidence)


def observe(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    part = job.attributes.get("part")
    if part == "stations":
        return _observe_stations(job, files)
    if part == "horizon":
        return _observe_horizon(job, files)
    if part == "quantisation":
        return _observe_quantisation(job, files)
    if part == "shader":
        return np_.observations_document(job.id, [], {"test": SHADER_TEST})
    if part == "counts":
        return _observe_counts(job, files)
    if part == "crops":
        return _observe_crops(job, files)
    raise np_.PlanError("unknown-ladder-part", job.id)


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

def _by_name(document: Mapping[str, Any]) -> dict[str, dict]:
    return {entry["name"]: entry for entry in document["observations"]}


def _flags_state(document: Mapping[str, Any], flags: tuple, counts: Mapping[str, int]) -> str:
    by_name = _by_name(document)
    states = []
    for name in (*flags, *counts):
        entry = by_name.get(name)
        if entry is None or entry.get("status") == "missing":
            states.append("blocked")
        elif name in counts:
            states.append("pass" if entry["value"] == counts[name] else "fail")
        else:
            states.append("pass" if entry["value"] == 1 else "fail")
    return np_.combine_states(states) if states else "pass"


def claim_state(document: Mapping[str, Any], short: str) -> str:
    """One byte claim: pending until an approved comparable baseline exists; never a pass without one."""
    by_name = _by_name(document)
    declared = by_name.get(f"{short}_declared")
    if declared is None or declared.get("status") == "missing":
        return "blocked"
    if declared["value"] != 1:
        return "pending_review"
    comparable = by_name.get(f"{short}_comparable")
    if comparable is None or comparable.get("status") == "missing" or comparable["value"] != 1:
        return "pending_review"
    reduced = by_name.get(f"{short}_reduced")
    if reduced is None or reduced.get("status") == "missing":
        return "blocked"
    return "pass" if reduced["value"] == 1 else "fail"


def counts_state(document: Mapping[str, Any]) -> str:
    states = [_flags_state(document, ("counts_valid", "counts_origin"), {})]
    states += [claim_state(document, rule["short"]) for rule in BASELINE_KINDS.values()]
    return np_.combine_states(states)


def crops_state(job: np_.Job, document: Mapping[str, Any]) -> str:
    by_name = _by_name(document)
    states = [_flags_state(document, ("crop_index_valid",), {"crop_findings": 0})]
    cells = by_name.get("crop_cells")
    if cells is None or cells.get("status") == "missing" or cells["value"] < len(CROP_CELLS):
        states.append("blocked")
    # The before/after pairs stay pending until every preset declares one; approval flows through pairs.
    states.append("pass" if job.attributes["review_pairs_declared"] else "pending_review")
    return np_.combine_states(states)


_STATION_FLAGS = ("manifest_matches_discovery", "discovery_revision_is_candidate", "discovery_inputs_identity")
_HORIZON_FLAGS = ("oracle_valid", "session_authority", *_VISUAL_FLAGS)


def _stations_agree(horizon_doc: Mapping[str, Any], stations_doc: Mapping[str, Any]) -> bool:
    derived = horizon_doc.get("evidence", {}).get("derived_stations")
    manifest = stations_doc.get("evidence", {}).get("manifest_stations")
    return derived is not None and derived == manifest


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    states: dict[str, str] = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        document = observations.get(job.id)
        part = job.attributes.get("part")
        if document is None:
            states[job.id] = "blocked"
        elif part == "stations":
            states[job.id] = _flags_state(document, _STATION_FLAGS,
                                          {"discovered_stations": job.attributes["expected_discovered"]})
        elif part == "horizon":
            state = _flags_state(document, _HORIZON_FLAGS, {
                "stations_validated": job.attributes["expected_stations"], "fixed_screenshots": len(FIXED)})
            partner = observations.get(job.depends[0]) if job.depends else None
            if state == "pass":
                # The independent manifest, not one rebuilt from the captures, decides the poses.
                if partner is None:
                    state = "blocked"
                elif not _stations_agree(document, partner):
                    state = "fail"
            states[job.id] = state
        elif part == "quantisation":
            states[job.id] = _flags_state(document, ("quantisation_tests_clean",), {})
        elif part == "shader":
            states[job.id] = "pass"
        elif part == "counts":
            states[job.id] = counts_state(document)
        elif part == "crops":
            states[job.id] = crops_state(job, document)
        else:
            states[job.id] = "blocked"
    return {"jobs": states}


# --------------------------------------------------------------------------
# Import helper (runs as a job: republishes a retained input into the job directory)
# --------------------------------------------------------------------------

def import_document(kind: str, source: Path, out: Path) -> None:
    raw = source.read_bytes()
    if len(raw) > MAX_IMPORT_BYTES:
        raise ValueError("source too large")
    document = np_.loads_strict(raw)
    envelope = {"schema": IMPORT_SCHEMA, "kind": kind, "source_sha256": hashlib.sha256(raw).hexdigest(),
                "document": document}
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "xb") as handle:
        handle.write(np_.canonical_bytes(envelope))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    importer = commands.add_parser("import", help="republish a retained input into the job directory")
    importer.add_argument("--kind", choices=("counts", "crops"), required=True)
    importer.add_argument("--source", type=Path, required=True)
    importer.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        import_document(args.kind, args.source, args.out)
    except (OSError, ValueError) as error:
        print(f"import refused: {type(error).__name__}", file=sys.stderr)
        return 1
    return 0


# --------------------------------------------------------------------------
# Synthetic data (dry fixtures and tests; never a native proof)
# --------------------------------------------------------------------------

def _oracle_tests():
    """The oracle's own fixture builders, so synthetic rows track the real validator."""
    import test_far_ladder_oracle
    return test_far_ladder_oracle


def synthetic_discovery(preset: str, revision: str = np_.ZERO_SHA, inputs_sha256: str = "b" * 64) -> list[dict]:
    documents = []
    for query in stations_tool.queries(preset):
        kind = query["kind"]
        if kind == "horizon-16km":
            candidate = {"id": "horizon-16km-control-z-p0-x-p0-i-0", "anchor_mm": [0, 0, 0],
                         "pose": {"x": 0, "y": 80, "z": 0, "yaw": 0, "pitch": 0}}
        elif kind == "deep-interior":
            candidate = {"id": "deep-interior-z-p0-x-p0-i-26", "anchor_mm": [0, -24000, 0],
                         "pose": {"x": 0, "y": -24, "z": 0, "yaw": 0, "pitch": 0}}
        else:
            origin_x, origin_z = query["origin_mm"]
            distance = query["view_distance_m"]
            anchor = origin_x + 4000
            candidate = {"id": f"{kind}-z-p0-x-p0-i-0", "anchor_mm": [anchor, 0, origin_z],
                         "pose": {"x": anchor / 1000 - distance, "y": 1.8, "z": origin_z / 1000, "yaw": 0,
                                  "pitch": math.degrees(math.atan2(-1.8, distance))}}
        documents.append({"schema": discovery.SCHEMA_ID, "engine_revision": revision,
                          "inputs_sha256": inputs_sha256, "algorithm": "sampled-portals.v1",
                          "numeric_profile": "canonical-worldgen.v1", "certified": False, "seed": SEED,
                          "query": query, "candidates": [candidate]})
    return documents


def synthetic_station_files(preset: str, revision: str = np_.ZERO_SHA) -> dict[str, bytes]:
    documents = synthetic_discovery(preset, revision)
    manifest = stations_tool.build_manifest(preset, documents)
    return {STATIONS_PATH: np_.canonical_bytes(manifest), DISCOVERY_PATH: np_.canonical_bytes(documents)}


def _session(row: dict, index: int, wet: bool) -> None:
    snapshot = row["snapshot"]
    snapshot.update(authority_kind="session", serving_serial=3 + index, target_serial=3 + index,
                    latest_target_ready=True, source_error=0, capture_error=0,
                    submitted_water_indices=6 if wet else 0, committed_generation=5,
                    serving_committed_generation=5, manifest_fingerprint=123)
    for position, tile in enumerate(snapshot["tiles"]):
        accepted = 100 + position
        tile["desired"]["content_identity"] = tile["built"]["content_identity"] = accepted
        tile.update(accepted_content_identity=accepted, built_field_identity=accepted,
                    numeric_policy=snapshot["numeric_policy"])
        edge = 16 * 2 ** (tile["desired"]["key"][0] - 1)
        tile["built_span"] = [(-320 // edge) * edge, ((128 + edge - 1) // edge) * edge]


def synthetic_oracle(preset: str, revision: str = np_.ZERO_SHA) -> dict:
    """A passing Ladder oracle artifact with session authority at all of the preset's stations."""
    tests = _oracle_tests()
    wet = preset in WATER_PRESETS
    manifest = stations_tool.build_manifest(preset, synthetic_discovery(preset, revision))
    artifact = tests.wet_fixture() if wet else tests.fixture()
    base = artifact["stations"][0]
    artifact["stations"] = []
    for index, (name, yaw, pitch) in enumerate((("eye_yaw_000", 0, 0), ("eye_yaw_090", 90, 0),
                                               ("eye_yaw_180", 180, 0), ("eye_yaw_270", 270, 0),
                                               ("elevated", 45, -20))):
        row = copy.deepcopy(base)
        row.update(name=name, kind="fixed")
        row["camera"].update(yaw_degrees=yaw, pitch_degrees=pitch)
        if name == "elevated":
            row["camera"]["world_y"] += oracle.ELEVATED_DELTA_METRES
            row["snapshot"]["camera"][1] += oracle.ELEVATED_DELTA_METRES
        row["snapshot"]["frame_id"] = 9 + index
        _session(row, index, wet)
        artifact["stations"].append(row)
    artifact.update(world_preset=preset, world_seed=SEED)
    for index, station in enumerate(manifest["stations"]):
        pose = station["pose"]
        row = tests.fixture(camera=(pose["x"], pose["y"], pose["z"]))["stations"][0]
        row.update(name=station["name"], kind=station["kind"], requested_pose=dict(pose))
        row["camera"].update(yaw_degrees=pose["yaw"], pitch_degrees=pose["pitch"])
        row["snapshot"]["frame_id"] = 14 + index
        if station["kind"] == "horizon-16km":
            snapshot = row["snapshot"]
            endpoint = pose["x"] + oracle.HORIZON_RADIUS_M
            tile = next(item for item in snapshot["tiles"]
                        if item["desired"]["key"][0] == 5
                        and oracle.axis_gap(item["desired"]["key"][2], 8192, pose["z"]) == 0
                        and item["desired"]["key"][1] * 8192 < endpoint <= (item["desired"]["key"][1] + 1) * 8192)
            tile.update(state="Uploaded", terrain_indices=3)
            tier = snapshot["tiers"][4]
            tier.update(draws=1, indices=3, uploaded_pairs=1, empty_pairs=tier["empty_pairs"] - 1)
            snapshot.update(submission_occurred=True, draws=1, indices=3)
            row["horizon_control"] = {
                "radius_m": oracle.HORIZON_RADIUS_M, "below_horizon_pixels": 1000,
                "below_horizon_sky_pixels": 19, "void_cluster_count": 0, "band_resolved": True,
                "band_pixels": 1000, "band_sky_pixels": 19, "band_void_cluster_count": 0,
                "far_attributable_sliver_px": 142}
        _session(row, len(FIXED) + index, False)
        artifact["stations"].append(row)
    artifact["expected_stations"] = len(artifact["stations"])
    return artifact


def synthetic_visual(preset: str, artifact: Mapping[str, Any]) -> dict:
    """The visual analysis of a clean run, aligned row by row with the oracle artifact."""
    rows = []
    for index, row in enumerate(artifact["stations"]):
        rows.append({
            "name": row["name"], "passed": True, "file": f"screenshots/farlod-horizon-{row['name']}.ppm",
            "camera": {axis: row["camera"][axis] for axis in ("world_x", "world_y", "world_z")},
            "horizon": {"below_horizon_sky_ratio": 0.001, "void_cluster_count": 0},
            "boundary_band": {"resolved": True, "band_sky_ratio": 0.001, "void_cluster_count": 0},
            "sky_sliver": {"far_attributable_sliver_px": 4 if index % 2 else 0}})
    open_sea = preset in OPEN_WATER_PRESETS
    return {
        "schema": VISUAL_SCHEMA, "world_preset": preset,
        "thresholds": dict(THRESHOLDS, sky_ratio_enforced=True, max_far_attributable_sliver_px=64),
        "stations": rows,
        "far_water": {"elevated_band_resolved": True, "elevated_boundary_band_sand_flat_ratio": 0.05,
                      "max_water_sheet_draws": 1 if preset in WATER_PRESETS else 0},
        "aggregates": {"captured_stations": len(rows), "expected_stations": len(rows),
                       "bands_resolved": len(rows), "max_far_attributable_sliver_px": 4 if len(rows) > 1 else 0,
                       "max_boundary_band_water_ratio": 0.2 if open_sea else 0.0},
        "gl_debug": {"errors": 0, "warnings": 0},
        "passed": False}


def synthetic_horizon_files(preset: str, revision: str = np_.ZERO_SHA) -> dict[str, bytes]:
    artifact = synthetic_oracle(preset, revision)
    files = {ORACLE_PATH: np_.canonical_bytes(artifact),
             VISUAL_PATH: np_.canonical_bytes(synthetic_visual(preset, artifact))}
    for name in FIXED:
        files[f"{SCREENSHOT_DIR}/farlod-horizon-{name}.ppm"] = b"P6\n1 1\n255\n" + name.encode()[:3]
    return files


def synthetic_gtest(*, failing: str = "", skip_suite: str = "") -> bytes:
    suites = []
    for suite in (*QUANT_SUITES, QUANT_UPLOAD_TEST[0]):
        if suite == skip_suite:
            continue
        name = QUANT_UPLOAD_TEST[1] if suite == QUANT_UPLOAD_TEST[0] else "Case"
        case = {"name": name, "status": "RUN", "result": "COMPLETED"}
        if suite == failing:
            case["failures"] = [{"failure": "mismatch"}]
        suites.append({"name": suite, "testsuite": [case]})
    return np_.canonical_bytes({"tests": len(suites), "failures": 1 if failing else 0, "errors": 0,
                                "testsuites": suites})


def synthetic_traversal(script: Mapping[str, Any], *, tier_bytes: int = 30, upload: int = 20,
                        frames: int = 6, vertex_bytes: int | None = None) -> dict:
    """The far_budget traversal report of one cell, with `tier_bytes` resident per tier per frame."""
    rows = [{"render_frame": number, "tiers": [
        {"tier": tier, "memory": {"limit": 1000, "cpu_bytes": 10, "gpu_bytes": tier_bytes - 10,
                                  "total_bytes": tier_bytes, "peak_bytes": tier_bytes,
                                  "admission_refusals": 0},
         "work": {"upload_bytes": upload, "successful_upload_bytes": upload}} for tier in TIERS]}
            for number in range(1, frames + 1)]
    report = {"far_budget": {"schema": "luminumbra.far_budget.v1", "frames": rows},
              "script_sha256": script["sha256"], "coverage": script["coverage"], "mode": script["mode"]}
    if vertex_bytes is not None:
        report["vertex_bytes"] = vertex_bytes
    return report


def synthetic_import(kind: str, document: Mapping[str, Any]) -> bytes:
    raw = np_.canonical_bytes(document)
    return np_.canonical_bytes({"schema": IMPORT_SCHEMA, "kind": kind,
                                "source_sha256": hashlib.sha256(raw).hexdigest(), "document": document})


def synthetic_crops(*, drop: tuple = (), finding: tuple = ()) -> dict:
    cells = []
    for subject, wet in CROP_CELLS:
        if (subject, wet) in drop:
            continue
        cells.append({"subject": subject, "wetness": wet, "crop": [10, 20, 64, 64],
                      "source_sha256": hashlib.sha256(f"{subject}/{wet}".encode()).hexdigest(),
                      "findings": {name: (subject, wet) == finding and name == "cracks"
                                   for name in CROP_FINDINGS}})
    return {"schema": CROPS_SCHEMA, "reviewer": "reviewer", "cells": cells}


def synthetic_script() -> dict:
    return {"sha256": hashlib.sha256(b"ladder traversal script").hexdigest(), "coverage": "all-tiers-wet-dry",
            "mode": "ladder"}


def synthetic_baseline(kind: str, script: Mapping[str, Any], *, tier_bytes: int, upload: int,
                       approved: bool = True) -> dict:
    """An archived baseline whose counts come from the same summariser as the current ones."""
    counts = count_summary(synthetic_traversal(script, tier_bytes=tier_bytes, upload=upload)["far_budget"]["frames"])
    rule = BASELINE_KINDS[kind]
    entry = {"kind": kind, "commit": rule["commit"] or "a" * 12,
             "vertex_bytes": rule["vertex_bytes"] or 16, "script_sha256": script["sha256"],
             "coverage": script["coverage"], "mode": script["mode"],
             "counts": {name: counts[name] for name in COUNT_FIELDS}}
    if approved:
        entry["approval_sha256"] = np_.canonical_digest(entry["counts"])
    return entry


def synthetic_pairs() -> list[dict]:
    return [{"issue": 1418, "seed": SEED, "scene": f"ladder-{preset}", "station": "eye_yaw_000",
             "pose": [0.0, 80.0, 0.0], "fov": 70.0, "time": 0.25, "weather": "clear", "width": 1920,
             "height": 800, "quality": "high", "platform": "windows"} for preset in PRESETS]


def dry_fixtures() -> dict:
    lane = "dry-win"
    script = synthetic_script()
    baselines = [synthetic_baseline(PARENT_KIND, script, tier_bytes=60, upload=40),
                 synthetic_baseline("compact_pre_followup", script, tier_bytes=45, upload=30)]
    ids = {name: f"{lane}/{FAMILY}/{name}" for name in (
        *(f"horizon-{preset}" for preset in PRESETS), *(f"stations-{preset}" for preset in PRESETS),
        "quantisation-tests", "shader-contract", "traversal-counts", "border-crops")}
    files: dict[str, dict] = {}
    for preset in PRESETS:
        files[ids[f"stations-{preset}"]] = synthetic_station_files(preset)
        files[ids[f"horizon-{preset}"]] = synthetic_horizon_files(preset)
    files[ids["quantisation-tests"]] = {GTEST_PATH: synthetic_gtest()}
    files[ids["shader-contract"]] = {}
    files[ids["traversal-counts"]] = {COUNTS_PATH: synthetic_import("counts", synthetic_traversal(script))}
    files[ids["border-crops"]] = {CROPS_PATH: synthetic_import("crops", synthetic_crops())}
    leaking = synthetic_oracle("default")
    visual = synthetic_visual("default", leaking)
    visual["stations"][2]["boundary_band"]["band_sky_ratio"] = 0.2
    leak_files = dict(synthetic_horizon_files("default"))
    leak_files[VISUAL_PATH] = np_.canonical_bytes(visual)
    foreign = dict(script, sha256=hashlib.sha256(b"another script").hexdigest())
    return {
        "inputs": {
            "lanes": {lane: {"platform": "windows", "roles": {
                "python": {"requirement": "required"}, "client_qa": {"requirement": "required"},
                "gtest": {"requirement": "required"}}}},
            "families": {FAMILY: {"lane": lane, "count_script": script, "baselines": baselines,
                                  "review_pairs": synthetic_pairs()}}},
        "files": files,
        "broken": [
            {"name": "boundary-band-leak", "job": ids["horizon-default"], "files": leak_files},
            {"name": "missing-border-crop", "job": ids["border-crops"],
             "files": {CROPS_PATH: synthetic_import("crops", synthetic_crops(drop=(("tier3", "wet"),)))}},
            {"name": "counts-from-another-script", "job": ids["traversal-counts"],
             "files": {COUNTS_PATH: synthetic_import("counts", synthetic_traversal(foreign))}},
            {"name": "failed-quantisation-test", "job": ids["quantisation-tests"],
             "files": {GTEST_PATH: synthetic_gtest(failing="FarTileVertexCracks")}},
        ],
    }


if __name__ == "__main__":
    raise SystemExit(main())
