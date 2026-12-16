#!/usr/bin/env python3
"""Native evidence family `soak`: the full 600 s traversal, judged by counts only.

One job runs the pinned `soak.traversal` once on the qualified Windows reference
(`NVIDIA GeForce RTX 5070 Ti`, performance profile, 3440x1440, 400 warmup frames,
18,000 measured ticks). `observe` re-derives every verdict from the sealed bytes:

* the script and the approved profile are the pinned bytes,
* the capture passes `validate_render_capture.validate` for the full request,
* `check_soak_drift.check_full` finds every tick, the heap sample of every
  simulation second, Ladder mode and the full far-tier series,
* each non-frame series has an `ok` verdict under the approved limits.

Frame durations are never read here. `extract` still builds the two frame series,
and nothing evaluates them: no percentile, no `make_report`, no sidecar, no
tolerance override and no stitching. The checker functions come from the traversal
soak branch. While that branch is not part of the tree, the job is blocked and the
observations stay missing; they are never turned into a pass.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import math
import shutil
import sys
import tempfile
import types
from pathlib import Path
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as plan_module  # noqa: E402
from native_plan import (Job, OutputSpec, PlanError, Recipe, canonical_bytes,  # noqa: E402
                         canonical_digest)

FAMILY = "soak"
ISSUES = (1422,)
SOAK_ID = "full"
PERF = HERE.parent / "perf"
EXECUTABLE = "{executable}"
RUNTIME_ROOT = "{dir_runtime_root}"
SCRIPT_NAME = "soak_script"
PROFILE_NAME = "soak_profile"
RENDERER = "NVIDIA GeForce RTX 5070 Ti"
PROFILE = "performance"
WIDTH, HEIGHT, WARMUP, FRAMES = 3440, 1440, 400, 18000
SEED = 424242
# No producer limit exists for the soak. It is a deadline for a hung client, not a
# timing gate: three times the 600 s route. A budget can only shorten it.
SOAK_TIMEOUT_SECONDS = 1800
TIMEOUT_SOURCE = "native_soak.SOAK_TIMEOUT_SECONDS (3x the 600 s route; no producer limit)"
MAX_CAPTURE_BYTES = 256 * 1024 * 1024
VALIDATION_SCHEMA = "luminumbra.native_soak_validation.v1"
REPORT_SCHEMA = "luminumbra.native_soak_counts.v1"
API = ("profile", "fixture", "tolerances", "extract", "check_full", "evaluate")
OUTPUTS = {"capture": "capture.json", "script": "soak.traversal",
           "profile": "traversal-soak.json", "validation": "validation.json",
           "report": "report.json"}
FLAGS = ("script_pinned", "profile_pinned", "capture_contract", "soak_complete",
         "validation_sealed", "report_sealed")
# Frame series exist in `extract` output and are never evaluated.
FRAME_SERIES = ("frame_wall_ms", "gpu_frame_ms")
MISSING_API = "soak-branch-not-integrated"


class SoakRefusal(ValueError):
    def __init__(self, reason: str, message: str = "") -> None:
        super().__init__(f"{reason}: {message}" if message else reason)
        self.reason = reason


# --------------------------------------------------------------------------
# Producer access
# --------------------------------------------------------------------------

_MODULES: dict[str, Any] = {}


def _load(name: str) -> Any:
    if name not in _MODULES:
        path = PERF / f"{name}.py"
        if not path.is_file():
            raise SoakRefusal("producer-missing", name)
        if str(PERF) not in sys.path:
            sys.path.insert(0, str(PERF))
        spec = importlib.util.spec_from_file_location(name, path)
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        try:
            spec.loader.exec_module(module)
        except BaseException:
            sys.modules.pop(name, None)
            raise
        _MODULES[name] = module
    return _MODULES[name]


def checker() -> Any:
    """`check_soak_drift` with the full soak API, or a refusal naming what is missing."""
    module = _load("check_soak_drift")
    missing = [name for name in API if not callable(getattr(module, name, None))]
    if missing:
        raise SoakRefusal(MISSING_API, "check_soak_drift lacks " + ", ".join(missing))
    return module


def api_available() -> bool:
    try:
        checker()
        return True
    except SoakRefusal:
        return False


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def digest_file(path: Path) -> str:
    return sha256(path.read_bytes())


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

def _pins() -> tuple[dict[str, str], str]:
    """Pinned input digests and the reason the soak cannot run, if any."""
    script = PERF / "fixtures" / "soak.traversal"
    profile = PERF / "qualification" / "traversal-soak.json"
    pins = {"profile_sha256": digest_file(profile) if profile.is_file() else "",
            "script_sha256": digest_file(script) if script.is_file() else ""}
    try:
        module = checker()
        spec = module.profile("full")
        if spec.get("status") != "approved":
            return pins, "soak-profile-not-approved"
        pins["limits_sha256"] = canonical_digest(module.tolerances([], "full"))
    except SoakRefusal as error:
        return pins, error.reason
    except (ValueError, OSError) as error:
        return pins, "soak-profile-unreadable:" + type(error).__name__
    return pins, ""


def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    plan_module.expect_mapping(config, FAMILY, ("lane", "issues", "synthetic"), ("lane",))
    lane = config["lane"]
    issues = tuple(config.get("issues", ISSUES))
    synthetic = config.get("synthetic", False)
    if not isinstance(synthetic, bool):
        raise PlanError("bad-synthetic-flag")
    if synthetic and inputs["candidate"] != plan_module.ZERO_SHA:
        raise PlanError("synthetic-soak-in-native-plan",
                        "only a dry plan with the placeholder candidate may be synthetic")
    pins, blocked = _pins()
    timeout = plan_module.resolve_timeout(SOAK_TIMEOUT_SECONDS, inputs.get("budgets", {}).get(FAMILY))
    argv = (EXECUTABLE, "--no-audio", "--no-menu-backdrop", "--hidden-window",
            "--runtime-root", RUNTIME_ROOT, "--save-root", "{save_root}",
            "--render-benchmark", "{job_dir}/" + OUTPUTS["capture"],
            "--render-benchmark-schema", "v3",
            "--traversal", "{" + SCRIPT_NAME + "}",
            "--capture-size", f"{WIDTH}x{HEIGHT}", "--perf-profile", PROFILE,
            "--render-benchmark-warmup", str(WARMUP))
    outputs = (OutputSpec("capture", OUTPUTS["capture"]), OutputSpec("script", OUTPUTS["script"]),
               OutputSpec("profile", OUTPUTS["profile"]), OutputSpec("validation", OUTPUTS["validation"]),
               OutputSpec("report", OUTPUTS["report"]))
    attributes: dict[str, Any] = {
        "candidate": inputs["candidate"],
        "expected": {"frames": FRAMES, "height": HEIGHT, "perf_profile": PROFILE,
                     "renderer": RENDERER, "warmup": WARMUP, "width": WIDTH},
        "fresh_paths": ["{save_root}"],
        "pins": pins,
        "watch_files": [SCRIPT_NAME, PROFILE_NAME],
    }
    if synthetic:
        attributes["synthetic"] = True
    job = Job(id=f"{lane}/{FAMILY}/{SOAK_ID}", family=FAMILY, issues=issues, kind="native",
              role="client", argv=argv, outputs=outputs, timeout_seconds=timeout,
              timeout_source=TIMEOUT_SOURCE, seed=SEED, blocked_reason=blocked, attributes=attributes)
    return [Recipe(id="full", family=FAMILY, issues=issues, jobs=(job,),
                   description="one full 600 s traversal soak judged by counts only")]


# --------------------------------------------------------------------------
# Count report
# --------------------------------------------------------------------------

def required_series(module: Any) -> tuple[str, ...]:
    return ("heap_allocated_bytes", "heap_allocated_peak_bytes", "gpu_memory_bytes",
            "gpu_memory_peak_bytes", "chunk_geometry_quarantine",
            *module.FAR_COUNT_NAMES, *module.FAR_MEMORY_NAMES)


def _slim(row: Mapping[str, Any]) -> dict:
    keep = ("verdict", "kind", "sample_count", "usable_samples", "first_bucket_value",
            "last_bucket_value", "relative_growth", "absolute_growth", "monotonic_fraction",
            "monotonic", "drift", "maximum", "buckets", "late_baseline_value", "end_value")
    return {key: row[key] for key in keep if key in row}


def count_report(capture: Mapping[str, Any], candidate: str, pins: Mapping[str, str],
                 capture_sha256: str) -> dict:
    """Counts and bounded-growth verdicts for every non-frame series. No timing."""
    module = checker()
    spec = module.profile("full")
    limits = module.tolerances([], "full")
    entries = module.extract(capture, None)
    module.check_full(capture, entries, spec)
    rows: dict[str, dict] = {}
    for name in required_series(module):
        entry = entries.get(name)
        if entry is None or entry["kind"] == "frame":
            rows[name] = {"verdict": "unavailable"}
        else:
            rows[name] = _slim(module.evaluate(name, entry, limits))
    verdicts = [row["verdict"] for row in rows.values()]
    ticks = capture["workload"]["actual_ticks"]
    return {
        "candidate": candidate, "capture_sha256": capture_sha256,
        "counts": {
            "evaluated": sum(verdict in ("ok", "finding") for verdict in verdicts),
            "findings": sorted(name for name, row in rows.items() if row["verdict"] == "finding"),
            "heap_samples": len(entries["heap_allocated_bytes"]["samples"]),
            "required": len(rows),
            "ticks": ticks,
            "unavailable": sorted(name for name, row in rows.items()
                                  if row["verdict"] not in ("ok", "finding")),
        },
        "limits": limits, "pins": dict(pins), "schema": REPORT_SCHEMA, "series": rows,
    }


def validation_args(job: Job, script_path: Path) -> types.SimpleNamespace:
    """The full request, exactly as the documented validation command spells it."""
    expected = job.attributes["expected"]
    names = ("position", "yaw", "pitch", "tod", "fov", "reference_capture", "workload_manifest",
             "graphics_preset", "qualified_vendor")
    values = {name: None for name in names}
    values.update(traversal=script_path, qualified_renderer=expected["renderer"],
                  profile=expected["perf_profile"], width=expected["width"],
                  height=expected["height"], warmup_frames=expected["warmup"],
                  frames=expected["frames"], workload_kind="traversal", ladder_baseline=False,
                  require_checkpoint=False, require_controller=False,
                  require_distinct_controller=False, require_geometry=False,
                  require_settled=False, require_camera_chunk=False)
    return types.SimpleNamespace(**values)


def validation_document(job: Job, capture: Mapping[str, Any], script: bytes) -> dict:
    """Run `validate_render_capture.validate`; a synthetic job records that it did not."""
    expected = dict(job.attributes["expected"])
    if job.attributes.get("synthetic"):
        return {"arguments": expected, "measurement": None, "schema": VALIDATION_SCHEMA,
                "synthetic": True, "verdict": "PASS"}
    validator = _load("validate_render_capture")
    with tempfile.TemporaryDirectory(prefix="soak-script-") as scratch:
        path = Path(scratch) / SCRIPT_NAME
        path.write_bytes(script)
        result = validator.validate(capture, validation_args(job, path))
    measurement = json.loads(json.dumps(result, allow_nan=False))
    return {"arguments": expected, "measurement": measurement, "schema": VALIDATION_SCHEMA,
            "synthetic": False, "verdict": "PASS"}


def _reject_constant(name: str) -> None:
    raise SoakRefusal("nonfinite-number", name)


def _unique(pairs: list) -> dict:
    result: dict = {}
    for key, value in pairs:
        if key in result:
            raise SoakRefusal("duplicate-key", key)
        result[key] = value
    return result


def load_capture(data: bytes) -> dict:
    """Strict UTF-8 JSON object, bounded like the checker's own reader."""
    if len(data) > MAX_CAPTURE_BYTES:
        raise SoakRefusal("capture-too-large")
    if data.startswith(b"\xef\xbb\xbf"):
        raise SoakRefusal("utf8-bom")
    try:
        value = json.loads(data.decode("utf-8"), object_pairs_hook=_unique,
                           parse_constant=_reject_constant)
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as error:
        raise SoakRefusal("malformed-capture", type(error).__name__) from error
    if not isinstance(value, dict):
        raise SoakRefusal("capture-not-an-object")
    return value


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

class Inspection:
    """Per flag outcome: passed, refused (with a reason) or missing (with a reason)."""

    def __init__(self) -> None:
        self.passed: set[str] = set()
        self.refusals: dict[str, str] = {}
        self.missing: dict[str, str] = {}
        self.report: dict | None = None
        self.values: dict[str, int | None] = {"heap_samples": None, "ticks": None}
        self.digests: dict[str, str] = {}

    def settle(self, flag: str, reason: str = "", *, missing: bool = False) -> None:
        if not reason:
            self.passed.add(flag)
        elif missing:
            self.missing[flag] = reason
        else:
            self.refusals[flag] = reason


def inspect(job: Job, files: Mapping[str, bytes]) -> Inspection:
    result = Inspection()
    pins = job.attributes["pins"]
    for role, flag, pin in (("script", "script_pinned", "script_sha256"),
                            ("profile", "profile_pinned", "profile_sha256")):
        data = files.get(OUTPUTS[role])
        if data is None:
            result.settle(flag, f"no {OUTPUTS[role]}", missing=True)
            continue
        result.digests[OUTPUTS[role]] = sha256(data)
        differs = not pins.get(pin) or sha256(data) != pins[pin]
        result.settle(flag, f"{OUTPUTS[role]} differs from its pin" if differs else "")
    dependent = ("capture_contract", "soak_complete", "validation_sealed", "report_sealed")
    raw = files.get(OUTPUTS["capture"])
    if raw is None:
        for flag in dependent:
            result.settle(flag, "no capture.json", missing=True)
        return result
    result.digests[OUTPUTS["capture"]] = sha256(raw)
    try:
        module = checker()
    except SoakRefusal as error:
        for flag in dependent:
            result.settle(flag, error.reason, missing=True)
        return result
    try:
        capture = load_capture(raw)
    except SoakRefusal as error:
        for flag in dependent:
            result.settle(flag, str(error))
        return result
    workload = capture.get("workload")
    if isinstance(workload, dict) and isinstance(workload.get("actual_ticks"), int):
        result.values["ticks"] = workload["actual_ticks"]
    samples = capture.get("frame_samples")
    result.values["heap_samples"] = sum(
        isinstance(row, dict) and row.get("heap_allocated_bytes") is not None
        for row in samples) if isinstance(samples, list) else 0
    script = files.get(OUTPUTS["script"])
    expected = None
    if script is None:
        result.settle("capture_contract", "no soak.traversal to validate against", missing=True)
    else:
        try:
            expected = validation_document(job, capture, script)
            result.settle("capture_contract")
        except (ValueError, KeyError, TypeError, ZeroDivisionError, OSError) as error:
            result.settle("capture_contract", f"{type(error).__name__}: {error}")
    sealed = files.get(OUTPUTS["validation"])
    if expected is None:
        result.settle("validation_sealed", "nothing valid to compare with", missing=True)
    elif sealed is None:
        result.settle("validation_sealed", "no validation.json", missing=True)
    else:
        result.digests[OUTPUTS["validation"]] = sha256(sealed)
        same = sealed == canonical_bytes(expected)
        result.settle("validation_sealed",
                      "" if same else "sealed validation differs from a recomputation")
    try:
        report = count_report(capture, job.attributes["candidate"], pins, sha256(raw))
    except (module.InvalidInput, ValueError, KeyError, TypeError, ZeroDivisionError) as error:
        result.settle("soak_complete", f"{type(error).__name__}: {error}")
        result.settle("report_sealed", "no counts to compare with", missing=True)
        return result
    result.report = report
    other = script is not None and capture["workload"].get("script") != script.decode("utf-8", "replace")
    result.settle("soak_complete", "capture ran another script than the sealed one" if other else "")
    sealed = files.get(OUTPUTS["report"])
    if sealed is None:
        result.settle("report_sealed", "no report.json", missing=True)
    else:
        result.digests[OUTPUTS["report"]] = sha256(sealed)
        result.settle("report_sealed",
                      "" if sealed == canonical_bytes(report)
                      else "sealed report differs from a recomputation")
    return result


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    result = inspect(job, files)
    entries = []
    source = "approved full soak profile (counts only)"
    for flag in FLAGS:
        if flag in result.missing:
            entries.append(plan_module.missing_observation(flag, "flag", result.missing[flag]))
        else:
            entries.append(plan_module.observation(
                flag, 1 if flag in result.passed else 0, "flag", kind="flag", rule="equals",
                limit=1, limit_source=source))
    for name, unit, limit in (("ticks", "ticks", FRAMES), ("heap_samples", "samples", 600)):
        value = result.values[name]
        if value is None:
            entries.append(plan_module.missing_observation(name, unit, "capture lacks the count"))
        else:
            entries.append(plan_module.observation(
                name, value, unit, rule="equals", limit=limit, limit_source=source))
    if result.report is not None:
        counts = result.report["counts"]
        for name, limit in (("series_evaluated", counts["required"]), ("series_findings", 0),
                            ("series_unavailable", 0)):
            value = {"series_evaluated": counts["evaluated"],
                     "series_findings": len(counts["findings"]),
                     "series_unavailable": len(counts["unavailable"])}[name]
            entries.append(plan_module.observation(
                name, value, "series", rule="equals", limit=limit, limit_source=source))
        for name, row in sorted(result.report["series"].items()):
            entries.append(plan_module.observation(
                "series." + name, 1 if row["verdict"] == "ok" else 0, "flag", kind="flag",
                rule="equals", limit=1, limit_source=source))
    evidence = {"digests": result.digests, "refusals": result.refusals,
                "report": result.report}
    return plan_module.observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Reduce
# --------------------------------------------------------------------------

def _state(document: Mapping[str, Any]) -> str:
    entries = document["observations"]
    if any(entry["status"] == "observed" and entry["limit"] is not None
           and entry["value"] != entry["limit"] for entry in entries):
        return "fail"
    if any(entry["status"] == "missing" for entry in entries):
        return "blocked"
    return "pass"


def reduce(plan: Any, observations: Mapping[str, Mapping[str, Any]]) -> dict:
    return {"jobs": {identity: _state(document) for identity, document in sorted(observations.items())}}


# --------------------------------------------------------------------------
# Executor (lane side)
# --------------------------------------------------------------------------

class SoakExecutor:
    """Run the client once, then seal the pinned inputs, the validation and the counts."""

    def __init__(self, job: Job, script_path: str | Path, profile_path: str | Path,
                 inner: Any = None) -> None:
        self.job = job
        self.script_path = Path(script_path)
        self.profile_path = Path(profile_path)
        if inner is None:
            import native_process
            inner = native_process.SubprocessExecutor()
        self.inner = inner

    def __call__(self, request: Any) -> Any:
        directory = Path(request.job_dir)
        (directory / "work" / "save").mkdir(parents=True, exist_ok=True)
        result = self.inner(request)
        for role, source in (("script", self.script_path), ("profile", self.profile_path)):
            shutil.copyfile(source, directory / OUTPUTS[role])
        capture_path = directory / OUTPUTS["capture"]
        if result.exit_code == 0 and capture_path.is_file():
            self.seal(directory, capture_path.read_bytes())
        return result

    def seal(self, directory: Path, raw: bytes) -> None:
        files = {OUTPUTS["capture"]: raw,
                 OUTPUTS["script"]: (directory / OUTPUTS["script"]).read_bytes()}
        try:
            capture = load_capture(raw)
            validation = validation_document(self.job, capture, files[OUTPUTS["script"]])
        except (ValueError, KeyError, TypeError, ZeroDivisionError, OSError) as error:
            (directory / OUTPUTS["validation"]).write_bytes(canonical_bytes(
                {"reason": f"{type(error).__name__}: {error}", "schema": VALIDATION_SCHEMA,
                 "verdict": "FAIL"}))
            return
        (directory / OUTPUTS["validation"]).write_bytes(canonical_bytes(validation))
        try:
            report = count_report(capture, self.job.attributes["candidate"], self.job.attributes["pins"],
                                  sha256(raw))
        except (ValueError, KeyError, TypeError, ZeroDivisionError):
            return
        (directory / OUTPUTS["report"]).write_bytes(canonical_bytes(report))


# --------------------------------------------------------------------------
# Synthetic evidence for dry plans and tests
# --------------------------------------------------------------------------

MIB = 1024 ** 2
HARDWARE = {"vendor": "NVIDIA", "renderer": RENDERER, "version": "4.6", "software": False}


def synthetic_capture(*, heap=None, quarantine=None, frame_ms=None, drop_heap_second: int | None = None,
                      drop_tier: int | None = None, script: str | None = None,
                      ticks: int | None = None) -> dict:
    """A full-length capture of bounded series. Callbacks shape one defect at a time."""
    module = checker()
    spec = module.profile("full")
    _, text, full_ticks = module.fixture(spec)
    script = text if script is None else script
    ticks = full_ticks if ticks is None else ticks
    route = module.render_contract.traversal_manifest(script)
    rate = route["tick_rate"]
    heap = heap or (lambda second: 200 * MIB + (second % 5) * MIB)
    quarantine = quarantine or (lambda tick: 1)
    frame_ms = frame_ms or (lambda tick: 10.0)
    frames, far = [], []
    peak = 32 * MIB
    for tick in range(1, ticks + 1):
        row: dict[str, Any] = {"frame": tick, "frame_wall_ms": frame_ms(tick),
                               "gpu_frame_ms": frame_ms(tick) * 0.8,
                               "gpu_memory_bytes": 100 * MIB,
                               "chunk_geometry_quarantine": quarantine(tick)}
        if tick % rate == 0 and tick // rate != drop_heap_second:
            row["heap_allocated_bytes"] = heap(tick // rate)
        frames.append(row)
        tiers = [{"tier": index, **dict.fromkeys(module.COUNTS, 20),
                  "memory": {"cpu_bytes": 16 * MIB, "gpu_bytes": 16 * MIB, "total_bytes": 32 * MIB,
                             "peak_bytes": peak}}
                 for index in range(1, 6) if index != drop_tier]
        far.append({"phase": "measured", "elapsed_ms": tick * 1000 / rate, "tiers": tiers})
    return {"schema": module.render_contract.SCHEMA, "gl_renderer": dict(HARDWARE),
            "frame_samples": frames,
            "far_budget": {"frames": far, "storage_complete": True},
            "far_world": {"frames": [{"effective_mode": "ladder"}] * ticks},
            "workload": dict(route, kind="traversal", script=script, actual_ticks=ticks)}


def synthetic_files(job: Job, capture: Mapping[str, Any] | None = None, *,
                    script: bytes | None = None) -> dict[str, bytes]:
    """Sealed bytes for a synthetic job, built the way the executor builds them."""
    capture = synthetic_capture() if capture is None else capture
    raw = json.dumps(capture, separators=(",", ":")).encode("utf-8")
    pins = job.attributes["pins"]
    path = PERF / "fixtures" / "soak.traversal"
    script = path.read_bytes() if script is None else script
    profile = (PERF / "qualification" / "traversal-soak.json").read_bytes()
    files = {OUTPUTS["capture"]: raw, OUTPUTS["script"]: script, OUTPUTS["profile"]: profile}
    try:
        files[OUTPUTS["validation"]] = canonical_bytes(
            validation_document(job, load_capture(raw), script))
        files[OUTPUTS["report"]] = canonical_bytes(
            count_report(load_capture(raw), job.attributes["candidate"], pins, sha256(raw)))
    except (ValueError, KeyError, TypeError):
        pass
    return files


def dry_fixtures() -> dict:
    lane = "dry-win"
    inputs = {"lanes": {lane: {"platform": "windows", "roles": {"client": {"requirement": "required"}}}},
              "families": {FAMILY: {"lane": lane, "synthetic": True}}}
    job = recipes(dict(inputs, candidate=plan_module.ZERO_SHA))[0].jobs[0]
    if job.blocked_reason:
        # Without the soak branch nothing can be derived; one broken case must stay blocked.
        return {"inputs": inputs, "files": {},
                "broken": [{"name": "checker-absent", "job": job.id,
                            "files": {OUTPUTS["capture"]: b"{}"}}]}
    good = synthetic_files(job)
    changed = dict(good)
    changed[OUTPUTS["capture"]] = good[OUTPUTS["capture"]] + b" "
    short = dict(good)
    short[OUTPUTS["script"]] = (PERF / "fixtures" / "soak-smoke.traversal").read_bytes()
    return {"inputs": inputs, "files": {job.id: good}, "broken": [
        {"name": "changed-capture-byte", "job": job.id, "files": changed},
        {"name": "short-fixture", "job": job.id, "files": short},
        {"name": "absent-capture", "job": job.id,
         "files": {path: data for path, data in good.items() if path != OUTPUTS["capture"]}},
    ]}
