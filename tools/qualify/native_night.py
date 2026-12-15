#!/usr/bin/env python3
"""Moon-night evidence family for the native evidence batch.

The family plans one hidden native day capture (97 frames at 3840x1600), the
native moonlit-ground test and nothing else. It recomputes the clear moon-night
and twilight verdicts from the frame records with the release validator's own
recompute functions, checks the capture sidecars against those records, and
reduces to a state:

* `fail` when a recomputation fails, a claimed check disagrees with the frame
  records, a required frame or sidecar is missing, or shutdown was unclean;
* `blocked` when evidence is missing;
* `pending_review` while the daylight before-images are not declared (the
  comparison cell is never a pass without them);
* `pass` only when every machine check passes and the before-images are bound.

A band mean or a ground luma never replaces the per-frame moon-night gate.
Historical release JSON is context only: nothing here reads it.
"""

from __future__ import annotations

import copy
import hashlib
import inspect
import math
import sys
from pathlib import Path, PurePosixPath
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
for _directory in (HERE, ROOT / "tools" / "release"):
    if str(_directory) not in sys.path:
        sys.path.insert(0, str(_directory))

import native_images  # noqa: E402
import native_plan as np_  # noqa: E402

FAMILY = "night"
ISSUES_DEFAULT = (2202,)
SEED = 424242
FRAME_COUNT = 97
CAPTURE_SIZE = (3840, 1600)
KEY_FRAME = 48
REVIEW_FRAMES = (30, 36, 42, 48, 54, 60, 66)
MOON_GTEST = "FarWorldFogGl.ProductionMoonlitGroundIsDimAndKeepsMaterialChroma"
CAPTURE_NAME = "moon-night-capture"
GTEST_NAME = "moon-ground-material"
VERDICT_PATH = "work/verdict.json"
SHUTDOWN_PATH = "work/artifacts/shutdown.json"
GTEST_PATH = "work/gtest.json"
TIMELAPSE_DIR = "work/timelapse"
BINDINGS_ENVIRONMENT = {"LUMIN_MOON": "1"}
GTEST_TIMEOUT_SECONDS = 120
MAX_REFUSAL_TEXT = 240
PPM_HEADER = b"P6\n%d %d\n255\n" % CAPTURE_SIZE


def release_modules():
    """The release validator and the smoke runner, imported lazily from tools/release."""
    import native_smoke
    import validate_release_gates
    return validate_release_gates, native_smoke


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

def frame_name(index: int) -> str:
    return f"frame_{index:04d}"


def capture_argv() -> tuple[tuple[str, ...], int]:
    """The day-capture argv of the release smoke, with logical placeholders, and its step timeout."""
    _, smoke = release_modules()
    timeout = inspect.signature(smoke.run_smoke).parameters["step_timeout_seconds"].default
    base = PurePosixPath("{work_dir}")
    flags = smoke.step_arguments(1, base, base / "session", PurePosixPath("{dir_runtime_root}"), timeout)
    replace = {str(base / "crashes"): "{crash_dir}", str(base / "artifacts"): "{runtime_artifact_dir}",
               str(base / "saves"): "{save_root}"}
    flags = [replace.get(token, token) for token in flags]
    return ("{executable}", *flags), int(timeout)


def capture_outputs() -> tuple[np_.OutputSpec, ...]:
    outputs = [np_.OutputSpec("verdict", VERDICT_PATH), np_.OutputSpec("shutdown", SHUTDOWN_PATH)]
    for index in range(FRAME_COUNT):
        outputs.append(np_.OutputSpec("capture_manifest", f"{TIMELAPSE_DIR}/{frame_name(index)}.manifest.json"))
    for index in REVIEW_FRAMES:
        outputs.append(np_.OutputSpec("review_frame", f"{TIMELAPSE_DIR}/{frame_name(index)}.ppm"))
    return tuple(outputs)


def _config(inputs: Mapping[str, Any]) -> dict:
    config = inputs["families"][FAMILY]
    np_.expect_mapping(config, FAMILY, ("day_references", "engine_version", "issues", "lane",
                                       "review_pairs"), ("engine_version", "lane"))
    return config


def _day_references(config: Mapping[str, Any]) -> list[dict]:
    references = []
    for entry in config.get("day_references", []):
        np_.expect_mapping(entry, "day reference", ("frame", "sha256"), ("frame", "sha256"))
        if entry["frame"] not in REVIEW_FRAMES or not np_.is_sha256(entry["sha256"]):
            raise np_.PlanError("bad-day-reference", str(entry["frame"]))
        references.append({"frame": entry["frame"], "sha256": entry["sha256"]})
    frames = [entry["frame"] for entry in references]
    if len(set(frames)) != len(frames):
        raise np_.PlanError("duplicate-day-reference")
    return sorted(references, key=lambda entry: entry["frame"])


def references_declared(references: list) -> bool:
    """The before-images are declared only when every review frame has a daylight reference."""
    return {entry["frame"] for entry in references} == set(REVIEW_FRAMES)


def recipes(inputs: Mapping[str, Any]) -> list[np_.Recipe]:
    config = _config(inputs)
    lane = config["lane"]
    issues = tuple(config.get("issues", ISSUES_DEFAULT))
    references = _day_references(config)
    pair_ids = sorted(native_images.pair_id(native_images.validate_key(key))
                      for key in config.get("review_pairs", []))
    argv, timeout = capture_argv()
    capture = np_.Job(
        id=f"{lane}/{FAMILY}/{CAPTURE_NAME}", family=FAMILY, issues=issues, kind="native",
        role="client", argv=argv, outputs=capture_outputs(), timeout_seconds=timeout,
        timeout_source="native_smoke.run_smoke step_timeout_seconds", seed=SEED,
        attributes={
            "part": "capture", "candidate": inputs["candidate"],
            "engine_version": config["engine_version"], "frames": FRAME_COUNT,
            "capture_size": list(CAPTURE_SIZE), "review_frames": list(REVIEW_FRAMES),
            "key_frame": KEY_FRAME, "day_references": references,
            "day_references_declared": references_declared(references),
            "required_pair_ids": pair_ids, "bindings_environment": dict(BINDINGS_ENVIRONMENT)})
    gtest = np_.Job(
        id=f"{lane}/{FAMILY}/{GTEST_NAME}", family=FAMILY, issues=issues, kind="native",
        role="gtest",
        argv=("{executable}", f"--gtest_filter={MOON_GTEST}", f"--gtest_output=json:{{work_dir}}/gtest.json"),
        outputs=(np_.OutputSpec("gtest", GTEST_PATH),), timeout_seconds=GTEST_TIMEOUT_SECONDS,
        timeout_source="native_night.GTEST_TIMEOUT_SECONDS", seed=SEED,
        attributes={"part": "gtest", "test": MOON_GTEST})
    return [np_.Recipe(id="moon-night", family=FAMILY, issues=issues, jobs=(capture, gtest),
                       description="moon-night verdict recomputed from a hidden day capture")]


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

def _flag(name: str, ok: bool, source: str) -> dict:
    return np_.observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                           limit_source=source)


def _ppm_ok(raw: bytes) -> bool:
    return (raw.startswith(PPM_HEADER)
            and len(raw) == len(PPM_HEADER) + CAPTURE_SIZE[0] * CAPTURE_SIZE[1] * 3)


def _sidecars(files: Mapping[str, bytes]) -> dict[int, dict | None]:
    found: dict[int, dict | None] = {}
    for index in range(FRAME_COUNT):
        raw = files.get(f"{TIMELAPSE_DIR}/{frame_name(index)}.manifest.json")
        if raw is None:
            continue
        try:
            document = np_.loads_strict(raw)
        except (np_.NativeBatchError, ValueError):
            document = None
        found[index] = document if isinstance(document, dict) else None
    return found


def _finite(value: Any) -> bool:
    return type(value) in (int, float) and math.isfinite(value)


def _sidecar_geometry(document: Mapping[str, Any] | None) -> bool:
    if document is None or document.get("schema") != 1 or document.get("status") != "complete":
        return False
    resolution = document.get("resolution")
    camera = document.get("camera")
    position = camera.get("position") if isinstance(camera, dict) else None
    return (isinstance(resolution, dict)
            and (resolution.get("width"), resolution.get("height")) == CAPTURE_SIZE
            and str(document.get("world_seed")) == str(SEED)
            and type(document.get("simulation_tick")) is int
            and isinstance(position, list) and len(position) == 3 and all(_finite(v) for v in position))


def capture_checks(sidecars: Mapping[int, dict | None], records: list | None) -> dict[str, bool]:
    """Sidecar-level checks: complete, right size and seed, ticks and build line up with the records."""
    present = [sidecars[i] for i in range(FRAME_COUNT) if i in sidecars]
    complete = len(sidecars) == FRAME_COUNT and all(item is not None for item in present)
    geometry = complete and all(_sidecar_geometry(item) for item in present)
    ticks = [item["simulation_tick"] for item in present] if geometry else []
    builds = {item.get("build_id") for item in present} if geometry else set()
    progression = geometry and all(a < b for a, b in zip(ticks, ticks[1:]))
    matches = bool(records) and geometry and len(records) == FRAME_COUNT and all(
        sidecars[i]["simulation_tick"] == records[i]["simulation_tick"] for i in range(FRAME_COUNT))
    key = sidecars.get(KEY_FRAME)
    return {"complete": complete, "geometry": geometry, "progression": progression,
            "build": geometry and len(builds) == 1 and None not in builds and all(
                isinstance(b, str) and b for b in builds),
            "matches_records": matches,
            "key_frame": bool(records) and key is not None and _sidecar_geometry(key)
            and len(records) > KEY_FRAME and key["simulation_tick"] == records[KEY_FRAME]["simulation_tick"]}


def _claim_matches(gates, report: Mapping[str, Any], check_id: str, expected: Mapping[str, Any]) -> bool:
    """A claimed check must repeat the recomputed status and every recomputed field."""
    for check in report.get("checks", []):
        if isinstance(check, dict) and check.get("id") == check_id:
            if check.get("status") != expected["status"]:
                return False
            return all(field in check and gates.matches_recomputed(check[field], value)
                       for field, value in expected.items())
    return False


def _refusal(error: Exception) -> str:
    return str(error)[:MAX_REFUSAL_TEXT]


def _verdict_observations(job: np_.Job, files: Mapping[str, bytes]) -> tuple[list[dict], dict, list | None]:
    gates, _ = release_modules()
    names = ("verdict_accepted", "frame_count", "moon_night_min_luma", "moon_night_pass",
             "moon_claim_matches", "twilight_pass", "twilight_claim_matches")
    raw = files.get(VERDICT_PATH)
    evidence: dict[str, Any] = {"verdict_sha256": hashlib.sha256(raw).hexdigest() if raw else "",
                                "refusal": ""}
    units = {"verdict_accepted": "flag", "frame_count": "frames", "moon_night_min_luma": "luma",
             "moon_night_pass": "flag", "moon_claim_matches": "flag", "twilight_pass": "flag",
             "twilight_claim_matches": "flag"}

    def all_missing(reason: str) -> tuple[list[dict], dict, None]:
        return [np_.missing_observation(name, units[name], reason) for name in names], evidence, None

    if raw is None:
        return all_missing("verdict.json absent")
    attributes = job.attributes
    try:
        gates.validate_verdict(raw, "moon-night", attributes["engine_version"], (attributes["candidate"],))
        accepted = True
    except gates.GateError as error:
        accepted = False
        evidence["refusal"] = _refusal(error)
    try:
        report = gates.parse_json(raw, gates.VERDICT_LIMIT)
        records = report["frame_records"]
        anomalous = gates.validate_frame_records(records, report["mode"], "moon-night")
        gates.validate_verdict_capture_size(records, "moon-night")
    except (gates.GateError, KeyError, TypeError) as error:
        evidence["refusal"] = evidence["refusal"] or _refusal(error)
        entries = [np_.observation("verdict_accepted", 0, "flag", kind="flag", rule="equals", limit=1,
                                   limit_source="validate_release_gates.validate_verdict")]
        entries += [np_.missing_observation(name, units[name], "frame records unreadable")
                    for name in names if name != "verdict_accepted"]
        return entries, evidence, None
    del anomalous
    moon = gates.recompute_moon_night(records)
    twilight = gates.recompute_twilight(records)
    source = "validate_release_gates recomputation over the frame records"
    entries = [
        np_.observation("verdict_accepted", 1 if accepted else 0, "flag", kind="flag", rule="equals",
                        limit=1, limit_source="validate_release_gates.validate_verdict"),
        np_.observation("frame_count", len(records), "frames", rule="equals", limit=FRAME_COUNT,
                        limit_source="native_smoke.step_arguments(1) timelapse frames"),
        _flag("moon_claim_matches", _claim_matches(gates, report, "clear_moon_night_underexposed", moon), source),
        _flag("twilight_claim_matches", _claim_matches(gates, report, "twilight_cliff", twilight), source),
    ]
    if moon["measured"] is None:
        entries.append(np_.missing_observation("moon_night_min_luma", "luma", "no qualifying night frame"))
        entries.append(np_.missing_observation("moon_night_pass", "flag", "no qualifying night frame"))
    else:
        entries.append(np_.observation("moon_night_min_luma", float(moon["measured"]), "luma",
                                       rule="at_least", limit=gates.MOON_NIGHT_LIMIT, limit_source=source))
        entries.append(_flag("moon_night_pass", moon["status"] == "pass", source))
    if twilight["status"] == "unmeasured":
        entries.append(np_.missing_observation("twilight_pass", "flag", "twilight unmeasured"))
    else:
        entries.append(_flag("twilight_pass", twilight["status"] == "pass", source))
    evidence["moon"] = {key: moon[key] for key in ("measured", "sky_band_min_luma", "ground_band_min_luma",
                                                   "status")}
    evidence["twilight_status"] = twilight["status"]
    return entries, evidence, records


def _observe_capture(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    entries, evidence, records = _verdict_observations(job, files)
    sidecars = _sidecars(files)
    checks = capture_checks(sidecars, records)
    capture_source = "native_night sidecar checks"
    entries.append(np_.observation(
        "sidecars_present", len(sidecars), "frames", rule="equals", limit=FRAME_COUNT,
        limit_source="native_smoke.step_arguments(1) timelapse frames"))
    for name in ("complete", "geometry", "progression", "build"):
        entries.append(_flag("capture_" + name, checks[name], capture_source))
    if records is None:
        for name in ("capture_matches_records", "frame_48_matches_record"):
            entries.append(np_.missing_observation(name, "flag", "frame records unreadable"))
    else:
        entries.append(_flag("capture_matches_records", checks["matches_records"], capture_source))
        entries.append(_flag("frame_48_matches_record", checks["key_frame"], capture_source))
    reviewed = {}
    for index in REVIEW_FRAMES:
        raw = files.get(f"{TIMELAPSE_DIR}/{frame_name(index)}.ppm")
        if raw is not None and _ppm_ok(raw):
            reviewed[str(index)] = hashlib.sha256(raw).hexdigest()
    evidence["review_frames"] = reviewed
    evidence["day_references_declared"] = bool(job.attributes["day_references_declared"])
    entries.append(np_.observation("review_frames_valid", len(reviewed), "frames", rule="equals",
                                   limit=len(REVIEW_FRAMES), limit_source="native_night.REVIEW_FRAMES"))
    shutdown_raw = files.get(SHUTDOWN_PATH)
    shutdown = None
    if shutdown_raw is not None:
        try:
            shutdown = np_.loads_strict(shutdown_raw)
        except (np_.NativeBatchError, ValueError):
            shutdown = None
    if not isinstance(shutdown, dict):
        for name in ("shutdown_clean", "jobs_drained"):
            entries.append(np_.missing_observation(name, "flag", "shutdown.json absent or unreadable"))
    else:
        source = "native_smoke.observe shutdown contract"
        entries.append(_flag("shutdown_clean", shutdown.get("schema") == "luminumbra.shutdown.v1"
                             and shutdown.get("complete") is True, source))
        entries.append(_flag("jobs_drained", shutdown.get("jobs_drained") is True, source))
    return np_.observations_document(job.id, entries, evidence)


def gtest_problem(raw: bytes | None, test: str) -> str:
    """Why a gtest JSON report does not show exactly one clean run of `test`; empty when clean."""
    if raw is None:
        return "gtest JSON report was not written"
    try:
        data = np_.loads_strict(raw)
    except (np_.NativeBatchError, ValueError):
        return "gtest JSON report unreadable"
    if not isinstance(data, dict):
        return "gtest JSON report is not an object"
    cases = []
    for suite in data.get("testsuites") or []:
        if isinstance(suite, dict):
            cases.extend(case for case in suite.get("testsuite") or [] if isinstance(case, dict))
    if data.get("tests") != 1 or len(cases) != 1:
        return f"expected one executed test, saw {data.get('tests')} with {len(cases)} entries"
    case = cases[0]
    suite_name = next((s.get("name") for s in data["testsuites"] if isinstance(s, dict)), "")
    if f"{suite_name}.{case.get('name')}" != test:
        return "the executed test is not the planned test"
    if data.get("failures") != 0 or data.get("errors") != 0:
        return "gtest reported a failure"
    if case.get("result") != "COMPLETED" or case.get("status") != "RUN":
        return "the test was skipped"
    return ""


def _observe_gtest(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get(GTEST_PATH)
    if raw is None:
        entries = [np_.missing_observation("gtest_clean_run", "flag", "gtest.json absent")]
        return np_.observations_document(job.id, entries)
    problem = gtest_problem(raw, job.attributes["test"])
    entries = [_flag("gtest_clean_run", not problem, "native gtest JSON report")]
    return np_.observations_document(job.id, entries, {"refusal": problem})


def observe(job: np_.Job, files: Mapping[str, bytes]) -> dict:
    if job.attributes.get("part") == "gtest":
        return _observe_gtest(job, files)
    return _observe_capture(job, files)


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

_HARD_ZERO = ("verdict_accepted", "moon_claim_matches", "twilight_claim_matches", "moon_night_pass",
              "twilight_pass", "capture_complete", "capture_geometry", "capture_progression",
              "capture_build", "capture_matches_records", "frame_48_matches_record", "shutdown_clean",
              "jobs_drained")
_HARD_COUNT = {"frame_count": FRAME_COUNT, "sidecars_present": FRAME_COUNT,
               "review_frames_valid": len(REVIEW_FRAMES)}
_REQUIRED = _HARD_ZERO + tuple(_HARD_COUNT) + ("moon_night_min_luma",)


def comparison_state(declared: bool) -> str:
    """The day/night comparison cell: pending until the before-images are declared, never a pass."""
    return "pass" if declared else "pending_review"


def capture_state(job: np_.Job, document: Mapping[str, Any]) -> str:
    by_name = {entry["name"]: entry for entry in document["observations"]}
    states = []
    readable = by_name.get("frame_count", {"status": "missing"})["status"] == "observed"
    unmeasured = readable and any(by_name[name]["status"] == "missing"
                                  for name in ("moon_night_min_luma", "twilight_pass"))
    for name in _REQUIRED:
        entry = by_name.get(name)
        if entry is None or entry["status"] == "missing" or (
                name == "verdict_accepted" and unmeasured and entry["value"] == 0):
            # The release validator cannot accept an unmeasured verdict; that is missing evidence.
            states.append("blocked")
        elif name in _HARD_COUNT:
            states.append("pass" if entry["value"] == _HARD_COUNT[name] else "fail")
        elif name in _HARD_ZERO:
            states.append("pass" if entry["value"] == 1 else "fail")
    states.append(comparison_state(bool(job.attributes["day_references_declared"])))
    return np_.combine_states(states)


def gtest_state(document: Mapping[str, Any]) -> str:
    entry = document["observations"][0]
    if entry["status"] == "missing":
        return "blocked"
    return "pass" if entry["value"] == 1 else "fail"


def reduce(plan: np_.Plan, observations: Mapping[str, dict]) -> dict:
    states = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        document = observations.get(job.id)
        if document is None:
            states[job.id] = "blocked"
        elif job.attributes.get("part") == "gtest":
            states[job.id] = gtest_state(document)
        else:
            states[job.id] = capture_state(job, document)
    return {"jobs": states}


# --------------------------------------------------------------------------
# Synthetic data (dry fixtures and tests; never a native proof)
# --------------------------------------------------------------------------

def _frame_template() -> dict:
    return {
        "simulation_tick": 1, "sun_elevation_degrees": 10.0, "moon_illumination": 1.0,
        "cloud_coverage": 0.0, "storm_intensity": 0.0, "rain_intensity": 0.0, "wind_strength": 0.0,
        "wind_direction_degrees": 0.0, "weather_intensity": 0.0, "mean_display_luma": 60.0,
        "ground_band_luma": None, "sky_band_luma": None, "horizon_row_step_excess": None,
        "horizon_bright_band_excess": None, "horizon_band_unsupported": False,
        "horizon_band_unjudged": False,
        "horizon_glow": {"judged": True, "excess_rgb": [0.0, 0.0, 0.0], "excess_luma": 0.0,
                         "chroma_ratio": 0.0, "peak_column_fraction": 0.0},
        "water_mesh_horizon": None, "frame_health": "healthy",
        "frame_health_flags": {"anomalous": False, "likely_black_frame": False, "likely_unlit": False,
                               "likely_blown": False, "likely_edge_black_wedge": False,
                               "likely_bright_specks": False},
        "analysis_width": 1920, "analysis_height": 800,
        "edge_black": {"pixels": 0, "fraction": 0.0, "bbox": [0, 0, 0, 0], "ring_luma": 0.0,
                       "touches": {"left": False, "right": False, "top": False, "bottom": False}},
        "bright_specks": {"count": 0, "per_megapixel": 0.0, "brightest_luma": 0.0,
                          "precipitation_particles": 0, "evaluated": True}}


def synthetic_frames(night_luma: float = 50.0, day_luma: float = 60.0) -> list[dict]:
    """97 frame records of a clear day sweep: noon at frame 0, midnight at frame 48."""
    frames = []
    for index in range(FRAME_COUNT):
        frame = _frame_template()
        frame["simulation_tick"] = 60 * index + 1
        elevation = round(60.0 * math.cos(2.0 * math.pi * index / 96.0), 6)
        frame["sun_elevation_degrees"] = elevation
        frame["mean_display_luma"] = night_luma if elevation < -18.0 else day_luma
        frames.append(frame)
    return frames


def claimed_checks(frames: list, weather_pin: str = "clear") -> list[dict]:
    """Checks the way the engine would claim them: copied from the recomputation of the frames."""
    gates, _ = release_modules()
    twilight = gates.recompute_twilight(frames)
    moon = gates.recompute_moon_night(frames)
    churn = gates.recompute_churn(frames)
    defects = gates.recompute_defect_checks(frames)

    def check(name: str, measured: Any, limit: Any, status: str, detail: str, **extra: Any) -> dict:
        return {"id": name, "measured": measured, "limit": limit, "status": status,
                "detail": detail, **extra}

    twilight_fields = {key: value for key, value in twilight.items() if key not in ("measured", "status")}
    checks = [
        check("twilight_cliff", twilight["measured"], gates.TWILIGHT_LIMIT, twilight["status"],
              "within limit", weather_pin=weather_pin, **twilight_fields),
        check("clear_moon_night_underexposed", moon["measured"], gates.MOON_NIGHT_LIMIT, moon["status"],
              "within limit", sky_band_min_luma=moon["sky_band_min_luma"],
              ground_band_min_luma=moon["ground_band_min_luma"]),
        check("weather_churn", churn["measured"], dict(gates.CHURN_LIMITS), churn["status"], "within limit"),
        check("frame_health", 0, gates.FRAME_HEALTH_LIMIT, "pass", "within limit"),
    ]
    for name in gates.DEFECT_CHECK_IDS:
        item = defects[name]
        checks.append(check(name, item["measured"], item["limit"], item["status"], "no flagged frames"))
    for name, item in gates.recompute_band_checks(frames).items():
        checks.append({"id": name, "detail": "within limit", **item})
    return checks


def synthetic_verdict(frames: list | None = None, *, version: str = "9.8.7",
                      commit: str = np_.ZERO_SHA, verdict: str = "pass",
                      weather_pin: str = "clear") -> dict:
    frames = copy.deepcopy(frames) if frames is not None else synthetic_frames()
    return {"schema": "luminumbra.verdict.v1", "engine_version": version, "git_sha": commit[:12],
            "rules_revision": 0, "mode": "timelapse", "weather_pin": weather_pin,
            "frames": len(frames), "frame_records": frames, "verdict": verdict,
            "checks": claimed_checks(frames, weather_pin)}


def synthetic_capture_files(report: Mapping[str, Any], *, build_id: str = "fixture-build") -> dict[str, bytes]:
    """The job outputs of a clean capture whose records are `report["frame_records"]`."""
    files = {VERDICT_PATH: np_.canonical_bytes(report),
             SHUTDOWN_PATH: np_.canonical_bytes({"schema": "luminumbra.shutdown.v1", "complete": True,
                                                 "jobs_drained": True})}
    for index, record in enumerate(report["frame_records"]):
        files[f"{TIMELAPSE_DIR}/{frame_name(index)}.manifest.json"] = np_.canonical_bytes({
            "schema": 1, "status": "complete", "build_id": build_id, "world_seed": str(SEED),
            "simulation_tick": record["simulation_tick"],
            "camera": {"position": [0.0, 70.0, 0.0]},
            "resolution": {"width": CAPTURE_SIZE[0], "height": CAPTURE_SIZE[1]}})
    frame = PPM_HEADER + bytes(CAPTURE_SIZE[0] * CAPTURE_SIZE[1] * 3)
    for index in REVIEW_FRAMES:
        files[f"{TIMELAPSE_DIR}/{frame_name(index)}.ppm"] = frame
    return files


def synthetic_gtest(test: str = MOON_GTEST, *, failures: int = 0) -> bytes:
    suite, name = test.split(".", 1)
    return np_.canonical_bytes({"tests": 1, "failures": failures, "errors": 0, "testsuites": [{
        "name": suite, "testsuite": [{"name": name, "status": "RUN", "result": "COMPLETED"}]}]})


def synthetic_references() -> list[dict]:
    return [{"frame": index, "sha256": hashlib.sha256(b"daylight %d" % index).hexdigest()}
            for index in REVIEW_FRAMES]


def dry_fixtures() -> dict:
    lane = "dry-win"
    capture = f"{lane}/{FAMILY}/{CAPTURE_NAME}"
    gtest = f"{lane}/{FAMILY}/{GTEST_NAME}"
    report = synthetic_verdict()
    good = synthetic_capture_files(report)
    gone = dict(good)
    del gone[f"{TIMELAPSE_DIR}/{frame_name(KEY_FRAME)}.manifest.json"]
    dim = synthetic_verdict(synthetic_frames(night_luma=23.0))
    return {
        "inputs": {
            "lanes": {lane: {"platform": "windows", "roles": {
                "client": {"requirement": "required"}, "gtest": {"requirement": "required"}}}},
            "families": {FAMILY: {"lane": lane, "engine_version": "9.8.7",
                                  "day_references": synthetic_references()}}},
        "files": {capture: good, gtest: {GTEST_PATH: synthetic_gtest()}},
        "broken": [
            {"name": "underexposed-moon-night", "job": capture, "files": synthetic_capture_files(dim)},
            {"name": "missing-frame-48", "job": capture, "files": gone},
            {"name": "failed-moonlit-ground-test", "job": gtest,
             "files": {GTEST_PATH: synthetic_gtest(failures=1)}},
        ],
    }
