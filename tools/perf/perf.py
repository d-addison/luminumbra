#!/usr/bin/env python3
"""Cross-platform performance sampling, comparison, and bisect verdicts."""

from __future__ import annotations

import argparse
import hashlib
import itertools
import json
import math
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Sequence

from fixture_paths import read_text
from gl_renderer import require_hardware_gl_renderer


SCHEMA = "luminumbra.perf_run.v2"
COMPARISON_SCHEMA = "luminumbra.perf_comparison.v1"
REBASELINE_SCHEMA = "luminumbra.performance_rebaseline.v1"
REBASELINE_PATH = Path(__file__).with_name("baselines") / "rebaseline.json"
UNEVALUATED = 125
MIN_GATING_SAMPLES = 20
MIN_EFFECT_PERCENT = 5.0
P_VALUE_MAX = 0.05
LAYERS = (
    "algorithms",
    "simulation",
    "world-streaming",
    "networking",
    "rendering-cpu",
    "rendering-gpu",
    "end-to-end",
    "tooling",
)
RENDERERS = ("none", "software-opengl", "opengl", "vulkan", "d3d12", "metal")
# Opt-in metrics sampled FROM the workload's evidence artifact (one scalar per
# iteration, summarized exactly like wall_time). Each entry names the JSON path
# inside the evidence document. Declared per-run via --evidence-metric; they fold
# into metric_schema (and therefore the comparability key), so base and candidate
# must request the identical set.
EVIDENCE_METRICS: dict[str, dict[str, Any]] = {
    "water_phase_p95_ms": {
        "unit": "ms",
        "direction": "lower",
        "path": ("water_phase_ms", "total", "p95"),
    },
}
# Diagnostic only. Historical binaries have no timing rows. Keep these outside
# metric_schema so their presence and idle zeroes cannot change the wall-time gate.
TICK_SUBSYSTEMS = (
    "physics", "simulation", "body_step", "terrain", "water", "activation",
    "replication", "autosave", "other", "replay_checkpoint",
)
BUILD_CONFIGURATION_FIELDS = {
    "build_type",
    "effective_flags_sha256",
    "asan",
    "coverage",
    "diligent",
    "frame_pointers",
    "tracy",
    "warnings_as_errors",
}


def percentile(values: Sequence[float], fraction: float) -> float:
    ordered = sorted(values)
    if not ordered:
        raise ValueError("percentile requires samples")
    position = (len(ordered) - 1) * fraction
    lower = math.floor(position)
    upper = math.ceil(position)
    if lower == upper:
        return float(ordered[lower])
    weight = position - lower
    return float(ordered[lower] * (1.0 - weight) + ordered[upper] * weight)


def summarize(
    samples: Sequence[float], unit: str, direction: str = "lower"
) -> dict[str, Any]:
    if not samples or any(not math.isfinite(value) or value < 0 for value in samples):
        raise ValueError("samples must be non-empty, finite, and non-negative")
    if direction not in {"lower", "higher"}:
        raise ValueError("direction must be lower or higher")
    median = statistics.median(samples)
    deviations = [abs(value - median) for value in samples]
    return {
        "unit": unit,
        "direction": direction,
        "samples": list(samples),
        "sample_count": len(samples),
        "p50": median,
        "p95": percentile(samples, 0.95),
        "p99": percentile(samples, 0.99),
        "max": max(samples),
        "mad": statistics.median(deviations),
    }


def cpu_description() -> str:
    if sys.platform.startswith("linux"):
        try:
            for line in Path("/proc/cpuinfo").read_text(encoding="utf-8").splitlines():
                if line.lower().startswith("model name"):
                    return line.split(":", 1)[1].strip()
        except OSError:
            pass
    if sys.platform == "darwin":
        try:
            return subprocess.check_output(
                ["sysctl", "-n", "machdep.cpu.brand_string"], text=True
            ).strip()
        except (OSError, subprocess.SubprocessError):
            pass
    return os.environ.get("PROCESSOR_IDENTIFIER") or platform.processor() or "unknown"


def git_commit() -> str:
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "HEAD"], text=True, stderr=subprocess.DEVNULL
        ).strip()
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def executable_path(command: str) -> Path | None:
    candidate = Path(command)
    if candidate.is_file():
        return candidate.resolve()
    found = shutil.which(command)
    return Path(found).resolve() if found else None


def file_hash(path: Path | None) -> str:
    if path is None:
        return "unknown"
    digest = hashlib.sha256()
    try:
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(block)
    except OSError:
        return "unknown"
    return digest.hexdigest()


def stable_hash(value: Any) -> str:
    encoded = json.dumps(value, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(encoded).hexdigest()


def write_json(path: Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def load_build_manifest(path: Path) -> dict[str, Any]:
    document = json.loads(read_text(path.parent, path))
    compiler = document.get("compiler") if isinstance(document, dict) else None
    configuration = document.get("configuration") if isinstance(document, dict) else None
    if document.get("schema") != "luminumbra.performance_build.v1" or not isinstance(
        compiler, dict
    ):
        raise ValueError("build manifest schema is invalid")
    fields = {name: compiler.get(name) for name in ("id", "version", "target")}
    if any(
        not isinstance(value, str) or not value or value == "unknown"
        for value in fields.values()
    ):
        raise ValueError("build manifest compiler identity is incomplete")
    if any("/" in value or "\\" in value for value in fields.values()):
        raise ValueError("build manifest compiler identity contains a path")
    if (
        not isinstance(configuration, dict)
        or set(configuration) != BUILD_CONFIGURATION_FIELDS
        or not re.fullmatch(
            r"[0-9a-f]{64}", str(configuration.get("effective_flags_sha256", ""))
        )
        or any(
            not isinstance(value, str) or "/" in value or "\\" in value
            for value in configuration.values()
        )
    ):
        raise ValueError("build manifest configuration is incomplete")
    return {"compiler": fields, "configuration": configuration}


def parse_parameters(values: Sequence[str]) -> dict[str, Any]:
    parameters: dict[str, Any] = {}
    for value in values:
        name, separator, raw = value.partition("=")
        if not separator or not re.fullmatch(r"[a-z][a-z0-9_]*", name):
            raise ValueError(f"invalid parameter {value!r}")
        try:
            parsed = json.loads(raw)
        except json.JSONDecodeError:
            parsed = raw
        if isinstance(parsed, float) and not math.isfinite(parsed):
            raise ValueError(f"parameter {name} is not finite")
        if not isinstance(parsed, (str, int, float, bool)):
            raise ValueError(f"parameter {name} must be a scalar")
        if isinstance(parsed, str) and (
            len(parsed) > 64 or not re.fullmatch(r"[A-Za-z0-9_.-]+", parsed)
        ):
            raise ValueError(f"parameter {name} contains unsafe text")
        parameters[name] = parsed
    return dict(sorted(parameters.items()))


def normalized_metadata(value: str, name: str) -> str:
    normalized = " ".join(value.strip().split())
    if (
        not normalized
        or len(normalized) > 128
        or "/" in normalized
        or "\\" in normalized
        or not re.fullmatch(r"[A-Za-z0-9 ._()+,:-]+", normalized)
    ):
        raise ValueError(f"{name} identity is unsafe")
    return normalized


def canonical_identity(document: dict[str, Any]) -> dict[str, Any]:
    workload = document["workload"]
    build = document["build"]
    return {
        "workload_id": workload["id"],
        "workload_version": workload["version"],
        "layer": workload["layer"],
        "parameters": workload["parameters"],
        "evidence_contract": workload["evidence_contract"],
        "fixture_hash": workload["fixture_hash"],
        "preset": build["preset"],
        "compiler": build["compiler"],
        "configuration": build["configuration"],
        "renderer": build["renderer"],
        **({"gl_renderer": document["gl_renderer"]} if "gl_renderer" in document else {}),
        "platform": document["platform"],
        "sample_policy": document["sample_policy"],
        "metric_schema": document["metric_schema"],
    }


def valid_duration(value: Any) -> bool:
    return type(value) in (float, int) and 0 <= value <= sys.float_info.max


def smoke_tick_timings(runs: list[dict[str, Any]]) -> dict[str, float] | None:
    if all("tick_subsystem_ms" not in run for run in runs):
        return None
    rows = [run.get("tick_subsystem_ms") for run in runs]
    for row in rows:
        if (not isinstance(row, dict) or set(row) != set(TICK_SUBSYSTEMS)
                or not all(valid_duration(value) for value in row.values())):
            raise ValueError("invalid server tick subsystem timings")
    # Both passes have the same tick count. One process produces one observation.
    return {name: rows[0][name] / 2 + rows[1][name] / 2 for name in TICK_SUBSYSTEMS}


def validate_server_smoke_evidence(
    path: Path, parameters: dict[str, Any]
) -> dict[str, float] | None:
    try:
        evidence = json.loads(read_text(path.parent, path))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"server smoke evidence is missing or invalid: {exc}") from exc
    expected = {
        "ticks_requested": parameters.get("ticks"),
        "surface_radius": parameters.get("surface_radius"),
        "collision_radius": parameters.get("collision_radius"),
        "seed": str(parameters.get("seed")),
        "preset": parameters.get("world_preset"),
    }
    if evidence.get("schema") != "luminumbra.server_tick.v1":
        raise ValueError("server smoke evidence schema is invalid")
    if not evidence.get("passed") or not evidence.get("deterministic"):
        raise ValueError("server smoke did not prove deterministic completed work")
    if any(evidence.get(name) != value for name, value in expected.items()):
        raise ValueError("server smoke evidence parameters do not match the workload")
    runs = evidence.get("runs")
    ticks = parameters.get("ticks")
    if not isinstance(runs, list) or len(runs) != 2 or any(
        not isinstance(run, dict)
        or not run.get("ok")
        or run.get("ticks_executed") != ticks
        or run.get("chunks_streamed", 0) <= 0
        for run in runs
    ):
        raise ValueError("server smoke evidence has incomplete engine work")
    world_hash = evidence.get("world_hash")
    if not world_hash or world_hash != evidence.get("world_hash_replay"):
        raise ValueError("server smoke evidence has no stable state hash")
    return smoke_tick_timings(runs)


def read_evidence_metric(path: Path, name: str) -> float:
    spec = EVIDENCE_METRICS[name]
    try:
        evidence = json.loads(read_text(path.parent, path))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"evidence for metric {name} is missing or invalid: {exc}") from exc
    value: Any = evidence
    for key in spec["path"]:
        if not isinstance(value, dict) or key not in value:
            raise ValueError(f"evidence metric {name} is missing from the artifact")
        value = value[key]
    if (
        isinstance(value, bool)
        or not isinstance(value, (int, float))
        or not math.isfinite(float(value))
        or float(value) < 0
    ):
        raise ValueError(f"evidence metric {name} is not a finite non-negative number")
    return float(value)


def _far_uint64_identity(value: Any) -> bool:
    return (isinstance(value, str) and re.fullmatch(r"[0-9]{1,20}", value) is not None
            and int(value) < 2**64)


def _validate_far_authority(row: dict[str, Any], ladder_baseline: bool) -> None:
    identity = row.get("content_identity")
    if not _far_uint64_identity(identity):
        raise ValueError("invalid far-world content identity")
    metadata = ("world_epoch", "committed_generation", "serving_committed_generation",
                "serving_serial", "target_serial", "manifest_fingerprint", "latest_target_ready",
                "source_error", "capture_error", "refresh_work")
    # Older fixture captures remain valid. Partial new evidence never becomes an old fixture.
    kind = row.get("authority_kind", "fixture")
    if kind not in ("fixture", "session"):
        raise ValueError("invalid far-world authority kind")
    if "authority_kind" in row or any(key in row for key in metadata):
        if "authority_kind" not in row or any(key not in row for key in metadata):
            raise ValueError("missing far-world authority metadata")
        for key in metadata[:5]:
            if type(row[key]) is not int or not 0 <= row[key] < 2**64:
                raise ValueError(f"invalid far-world authority {key}")
        if (not _far_uint64_identity(row["manifest_fingerprint"])
                or type(row["latest_target_ready"]) is not bool):
            raise ValueError("invalid far-world manifest identity or readiness")
        for key, maximum in (("source_error", 10), ("capture_error", 10)):
            if type(row[key]) is not int or not 0 <= row[key] <= maximum:
                raise ValueError(f"invalid far-world {key}")
        work = row["refresh_work"]
        if work is not None:
            counters = ("source_read_bytes", "source_copied_bytes", "source_decode_work",
                        "capture_work", "admission_work", "admission_height_observations")
            if (not isinstance(work, dict) or any(type(work.get(key)) is not int
                    or not 0 <= work[key] < 2**64 for key in counters)
                    or ("admission_records" in work and (type(work["admission_records"]) is not int
                        or not 0 <= work["admission_records"] < 2**64))):
                raise ValueError("invalid far-world refresh work")
            duration = work.get("source_ms")
            if (type(duration) not in (int, float) or not 0 <= duration <= sys.float_info.max
                    or not math.isfinite(duration)):
                raise ValueError("invalid far-world source duration")
    if kind == "session":
        if int(identity) != 0:
            raise ValueError("session authority must preserve unavailable fixture content identity")
        if ladder_baseline and (int(row["manifest_fingerprint"]) == 0 or row["world_epoch"] == 0
                or row["target_serial"] == 0 or row["serving_serial"] != row["target_serial"]
                or row["serving_committed_generation"] != row["committed_generation"]
                or not row["latest_target_ready"] or row["source_error"] or row["capture_error"]):
            raise ValueError(f"Ladder baseline refused at measured frame {row['frame']}: "
                             "session authority is missing, stale or refused")
    elif ladder_baseline and int(identity) == 0:
        raise ValueError(f"Ladder baseline refused at measured frame {row['frame']}: "
                         "far-world content identity is unavailable (zero)")


def _check_ladder_progress(document: dict[str, Any], rows: list[dict[str, Any]]) -> None:
    """Check the full measured interval, including builds dispatched during warmup."""
    if not all(isinstance(row, dict) and row.get("effective_mode") == "ladder" for row in rows):
        return
    # Older captures have tier evidence only in far_budget. Its cold renders
    # must never count as progress in the measured window.
    budget = document.get("far_budget")
    if isinstance(budget, dict) and isinstance(budget.get("frames"), list):
        measured = [r for r in budget["frames"] if isinstance(r, dict) and r.get("phase") == "measured"]
        if [r.get("timing_frame") for r in measured] == [r.get("frame") for r in rows]:
            rows = measured
    if not any("tiers" in row for row in rows):
        return  # Historical captures without tier observations.
    stalled = set(range(1, 6))
    previous = {}
    for row in rows:
        tiers = row.get("tiers")
        if not isinstance(tiers, list) or len(tiers) != 5:
            raise ValueError("missing measured Ladder tier evidence")
        for number, tier in enumerate(tiers, 1):
            if not isinstance(tier, dict) or type(tier.get("tier")) is not int or tier["tier"] != number:
                raise ValueError("invalid measured Ladder tier order")
            work = tier.get("work", tier)
            if (not isinstance(work, dict)
                    or any(type(tier.get(k)) is not int or tier[k] < 0 for k in ("building", "settled", "covering"))
                    or any(type(work.get(k)) is not int or work[k] < 0
                           for k in ("completed", "uploaded", "rejected"))):
                raise ValueError("invalid measured Ladder build evidence")
            # Dispatch refusals return completed handles. A loop of rejected
            # retries must not look like successful work.
            counts = (tier["settled"], tier["covering"])
            old = previous.get(number, counts)
            if (not tier["building"] or work["completed"] > work["rejected"] or work["uploaded"]
                    or counts[0] > old[0] or counts[1] > old[1]):
                stalled.discard(number)
            previous[number] = counts
    if stalled:
        names = ", ".join(f"T{tier}" for tier in sorted(stalled))
        raise ValueError(f"Ladder {names} building with no progress across {len(rows)} measured frames")


def validate_far_world_reporting(document: Any, ladder_baseline: bool = False) -> None:
    """Validate measured-frame evidence; a Ladder label never waives missing coverage."""
    if not isinstance(document, dict):
        raise ValueError("far-world capture must be an object")
    if ladder_baseline:
        require_hardware_gl_renderer(document)
    overrides = document.get("debug_overrides")
    active = overrides.get("active") if isinstance(overrides, dict) else None
    block = document.get("far_world")
    # v2 captures carry no debug_overrides, so the binding outcome, which every schema
    # records, also marks the request: a default binding has no flag, attempt or error.
    recorded = block.get("diagnostics_binding") if isinstance(block, dict) else None
    diagnostics = ((isinstance(active, dict)
                    and isinstance(active.get("cli:--far-ladder-diagnostics"), str))
                   or (isinstance(recorded, dict)
                       and (any(recorded.get(key) is True for key in (
                           "enabled", "attempted", "attached", "refused"))
                            or bool(recorded.get("error")))))
    if block is None and diagnostics:
        raise ValueError(
            f"far-ladder diagnostics requested but no Ladder effective mode in "
            f"{document.get('frames')} measured frames; effective_mode={{}}, refusal={{}}; "
            "binding outcome not recorded (far_world absent)")
    if not isinstance(block, dict):
        raise ValueError("render benchmark requires far-world frame evidence")
    for name in ("diagnostics_binding", "session_binding"):
        if name not in block:
            continue
        binding = block[name]
        keys = {"enabled", "attempted", "attached", "refused", "refusal", "error", "epoch"}
        if (not isinstance(binding, dict) or set(binding) != keys
                or any(type(binding[key]) is not bool
                       for key in ("enabled", "attempted", "attached", "refused"))
                or any(not isinstance(binding[key], str) for key in ("refusal", "error"))
                or type(binding["epoch"]) is not int or not 0 <= binding["epoch"] < 2**64
                or (binding["attached"] and binding["refused"])
                # Mirror the engine lifecycle: only an enabled binding is attempted, and
                # only an attempted binding attaches or refuses.
                or (binding["attempted"] and not binding["enabled"])
                or ((binding["attached"] or binding["refused"]) and not binding["attempted"])):
            raise ValueError(f"invalid far-world {name.replace('_', ' ')} outcome")
    if diagnostics and "session_binding" in block:
        raise ValueError("diagnostics and production session bindings are mutually exclusive")
    binding = recorded
    count, warmup = document.get("frames"), document.get("warmup_frames")
    if type(count) is not int or not 1 <= count <= 18000 or type(warmup) is not int or warmup < 0:
        raise ValueError("invalid far-world measured window")
    rows = block.get("frames")
    if not isinstance(rows, list) or len(rows) != count:
        raise ValueError("incomplete far-world frame evidence")
    _check_ladder_progress(document, rows)
    summary: dict[str, Any] = {key: {} for key in (
        "requested_mode", "effective_mode", "refusal", "submission_refusal")}
    summary.update(suppressed_frames=0, unsettled_frames=0)
    reasons = {"None", "ImmutableAuthorityUnavailable", "MissingLimits", "BackendUnavailable",
               "AdmissionFailed", "InvalidRequests", "SpanRejected", "PreviewOverride",
               "OffscreenSuppressed", "SpanHistoryExhausted", "ShaderProgramUnavailable",
               "InvalidCavePolicy", "CavePolicyMismatch", "WaterUnavailable", "WaterSpanRefused",
               "HostAttachFailed"}
    submission_reasons = {"None", "LiveOwnershipIncomplete", "LogicalStoreAdmission",
                          "BackendUnavailable", "DrawRejected", "IsolationSuppressed"}
    for index, row in enumerate(rows):
        if not isinstance(row, dict) or type(row.get("frame")) is not int or row["frame"] != warmup + index:
            raise ValueError("far-world frame evidence is not contiguous")
        for key, allowed in (("requested_mode", {"legacy", "ladder"}),
                             ("effective_mode", {"legacy", "ladder"}),
                             ("refusal", reasons), ("submission_refusal", submission_reasons)):
            value = row.get(key)
            if not isinstance(value, str) or value not in allowed:
                raise ValueError(f"invalid far-world {key}")
            summary[key][value] = summary[key].get(value, 0) + 1
        if row["requested_mode"] != row["effective_mode"] and row["refusal"] == "None":
            raise ValueError(f"far-world mode mismatch requires a refusal at frame {row['frame']}")
        if type(row.get("suppressed")) is not bool or type(row.get("coverage_settled")) is not bool:
            raise ValueError("invalid far-world suppression/coverage evidence")
        if row["submission_refusal"] != "None" and not row["suppressed"]:
            raise ValueError("far-world submission refusal must report suppression")
        summary["suppressed_frames"] += row["suppressed"]
        streaming = row.get("streaming")
        if not isinstance(streaming, dict) or any(type(streaming.get(key)) is not int
                or streaming[key] < 0 for key in ("generation_pending", "meshing_pending", "terrain_uploads_pending")):
            raise ValueError("missing or invalid measured streaming coverage")
        if any(type(streaming.get(key)) is not bool
               for key in ("generation_outstanding", "meshing_outstanding")):
            raise ValueError("missing or invalid outstanding streaming coverage")
        unsettled = not row["coverage_settled"] or any(streaming[key] != 0 for key in (
            "generation_pending", "meshing_pending", "terrain_uploads_pending",
            "generation_outstanding", "meshing_outstanding"))
        summary["unsettled_frames"] += unsettled
        settings = row.get("settings")
        if not isinstance(settings, dict) or any(type(settings.get(key)) is not bool
                for key in ("gns_compiled", "active_regions")):
            raise ValueError("missing resolved far-world settings")
        water = settings.get("water_cells_per_side")
        if type(water) is not int or water < 0 or (ladder_baseline and water == 0):
            raise ValueError("invalid resolved water resolution")
        if "grass_density_scale" not in settings:
            raise ValueError("missing resolved grass density")
        density = settings["grass_density_scale"]
        if density is not None and (isinstance(density, bool) or not isinstance(density, (int, float))
                                    or not math.isfinite(density) or density < 0):
            raise ValueError("invalid resolved grass density")
        _validate_far_authority(row, ladder_baseline)
        if ladder_baseline and (row["requested_mode"] != "ladder" or row["effective_mode"] != "ladder"
                or row["refusal"] != "None" or row["suppressed"]
                or row["submission_refusal"] != "None" or unsettled):
            raise ValueError(f"Ladder baseline refused at measured frame {row['frame']}")
    actual = block.get("summary")
    if not isinstance(actual, dict) or set(actual) != set(summary):
        raise ValueError("missing far-world summary counts")
    for key, expected in summary.items():
        value = actual[key]
        if isinstance(expected, dict):
            valid = (isinstance(value, dict) and set(value) == set(expected)
                     and all(type(n) is int and n == expected[k] for k, n in value.items()))
        else:
            valid = type(value) is int and value == expected
        if not valid:
            raise ValueError("inconsistent far-world summary counts")
    if diagnostics and not summary["effective_mode"].get("ladder", 0):
        outcome = (f"binding refusal {binding['refusal']}: {binding['error']}"
                   if binding is not None else "binding outcome not recorded")
        raise ValueError(
            f"far-ladder diagnostics requested but no Ladder effective mode in {count} measured "
            f"frames; effective_mode={summary['effective_mode']}, "
            f"refusal={summary['refusal']}; {outcome}")


def validate_workload_evidence(
    contract: str, path: Path | None, parameters: dict[str, Any]
) -> dict[str, float] | None:
    if contract == "server-smoke" and path is not None:
        return validate_server_smoke_evidence(path, parameters)
    raise ValueError(f"unsupported or missing workload evidence contract: {contract}")


def needs_gl_renderer(layer: str, build: dict[str, Any]) -> bool:
    # End-to-end runs can leave --renderer at its default even for the GL client.
    binary = str(build.get("binary", "")).lower().removesuffix(".exe")
    if binary in ("luminumbra_client_app", "luminumbra_client_qa_app"):
        return True
    renderer = build.get("renderer")
    return renderer in ("opengl", "software-opengl") or (
        renderer == "none" and layer in ("rendering-cpu", "rendering-gpu")
    )


def run_command(args: argparse.Namespace) -> int:
    command = list(args.command)
    if command and command[0] == "--":
        command.pop(0)
    if not command:
        raise ValueError("run requires a command after --")

    parameters = parse_parameters(args.parameter)
    build_manifest = load_build_manifest(args.build_manifest)
    evidence_metrics = sorted(dict.fromkeys(args.evidence_metric or []))
    if evidence_metrics and args.evidence is None:
        raise ValueError("evidence metrics require an evidence path")
    if args.mode == "gating":
        if args.samples < MIN_GATING_SAMPLES:
            raise ValueError(f"gating runs require at least {MIN_GATING_SAMPLES} samples")
        if not args.evidence_contract or args.evidence is None or not args.fixture_hash:
            raise ValueError(
                "gating runs require evidence contract, evidence path, and fixture hash"
            )

    binary = executable_path(command[0])
    binary_sha256 = file_hash(binary)
    gpu = normalized_metadata(
        args.gpu or os.environ.get("LUMINUMBRA_PERF_GPU", "unknown"), "GPU"
    )
    driver = normalized_metadata(
        args.driver or os.environ.get("LUMINUMBRA_PERF_DRIVER", "unknown"), "driver"
    )
    platform_data = {
        "os": platform.system().lower(),
        "os_release": platform.release(),
        "architecture": platform.machine().lower(),
        "cpu": cpu_description(),
        "gpu": "not-required" if args.layer != "rendering-gpu" else gpu,
        "driver": "not-required" if args.layer != "rendering-gpu" else driver,
    }
    result: dict[str, Any] = {
        "schema": SCHEMA,
        "status": "failed",
        "enforcement": args.mode,
        "reasons": [],
        "workload": {
            "id": args.workload,
            "version": args.workload_version,
            "layer": args.layer,
            "parameters": parameters,
            "evidence_contract": args.evidence_contract or "process-exit",
            "fixture_hash": args.fixture_hash or "not-required",
        },
        "build": {
            "commit": args.commit or git_commit(),
            "preset": args.preset,
            "compiler": build_manifest["compiler"],
            "configuration": build_manifest["configuration"],
            "renderer": args.renderer,
            "binary": binary.name if binary else Path(command[0]).name,
            "binary_sha256": binary_sha256,
        },
        "platform": platform_data,
        "sample_policy": {"warmup": args.warmup, "samples": args.samples},
        "metric_schema": {
            "wall_time": {"unit": "ms", "direction": "lower"},
            **{
                name: {
                    "unit": EVIDENCE_METRICS[name]["unit"],
                    "direction": EVIDENCE_METRICS[name]["direction"],
                }
                for name in evidence_metrics
            },
        },
        "comparability_key": "pending",
        "metrics": {},
    }
    result["comparability_key"] = stable_hash(canonical_identity(result))

    if args.layer == "rendering-gpu" and (gpu == "unknown" or driver == "unknown"):
        result["status"] = "unevaluated"
        result["reasons"] = ["GPU and driver identity are required for GPU measurements"]
        write_json(args.output, result)
        return UNEVALUATED

    gl_timing = needs_gl_renderer(args.layer, result["build"])
    if args.renderer == "software-opengl":
        raise ValueError("software GL renderer cannot provide hardware timings")
    if gl_timing and args.evidence is None:
        raise ValueError("native GL timings require --evidence with gl_renderer")

    samples: list[float] = []
    evidence_samples: dict[str, list[float]] = {name: [] for name in evidence_metrics}
    tick_samples: list[dict[str, float]] = []
    for iteration in range(args.warmup + args.samples):
        if args.evidence is not None:
            args.evidence.unlink(missing_ok=True)
        started = time.perf_counter_ns()
        try:
            completed = subprocess.run(
                command,
                timeout=args.timeout,
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            result["reasons"] = [f"command could not complete: {exc}"]
            write_json(args.output, result)
            return 1
        elapsed_ms = (time.perf_counter_ns() - started) / 1_000_000.0
        if completed.returncode != 0:
            result["reasons"] = [
                f"command returned {completed.returncode} on iteration {iteration + 1}"
            ]
            write_json(args.output, result)
            return 1
        if gl_timing:
            try:
                evidence = json.loads(read_text(args.evidence.parent, args.evidence))
                device = require_hardware_gl_renderer(evidence)
                if result.setdefault("gl_renderer", device) != device:
                    raise ValueError("gl_renderer changed between timing samples")
                result["comparability_key"] = stable_hash(canonical_identity(result))
            except (OSError, ValueError) as exc:
                result["reasons"] = [str(exc)]
                write_json(args.output, result)
                return 1
        if args.evidence_contract:
            try:
                row = validate_workload_evidence(args.evidence_contract, args.evidence, parameters)
                if iteration >= args.warmup:
                    if samples and bool(tick_samples) != (row is not None):
                        raise ValueError("server tick timings changed availability between samples")
                    if row is not None:
                        tick_samples.append(row)
            except ValueError as exc:
                result["reasons"] = [str(exc)]
                write_json(args.output, result)
                return 1
        if iteration >= args.warmup:
            samples.append(elapsed_ms)
            for name in evidence_metrics:
                try:
                    evidence_samples[name].append(read_evidence_metric(args.evidence, name))
                except ValueError as exc:
                    result["reasons"] = [str(exc)]
                    write_json(args.output, result)
                    return 1

    result["status"] = "evaluated"
    result["metrics"] = {"wall_time": summarize(samples, "ms", "lower")}
    if tick_samples:
        result["tick_subsystem_ms"] = {
            name: summarize([row[name] for row in tick_samples], "ms/tick")
            for name in TICK_SUBSYSTEMS
        }
    for name in evidence_metrics:
        result["metrics"][name] = summarize(
            evidence_samples[name],
            EVIDENCE_METRICS[name]["unit"],
            EVIDENCE_METRICS[name]["direction"],
        )
    write_json(args.output, result)
    print(f"evaluated {args.workload}: p50={result['metrics']['wall_time']['p50']:.3f} ms")
    return 0


def validate_run(document: Any) -> list[str]:
    errors: list[str] = []
    if not isinstance(document, dict) or document.get("schema") != SCHEMA:
        return [f"schema must be {SCHEMA}"]
    if document.get("status") not in {"evaluated", "unevaluated", "failed"}:
        errors.append("status is invalid")
    if not isinstance(document.get("comparability_key"), str):
        errors.append("comparability_key is missing")
    metrics = document.get("metrics")
    if document.get("status") == "evaluated" and (
        not isinstance(metrics, dict) or not metrics
    ):
        errors.append("evaluated result has no metrics")
    workload = document.get("workload")
    build = document.get("build")
    platform_data = document.get("platform")
    if (
        not isinstance(workload, dict)
        or not re.fullmatch(r"[a-z][a-z0-9-]{0,63}", str(workload.get("id", "")))
        or not re.fullmatch(r"[A-Za-z0-9_.-]{1,32}", str(workload.get("version", "")))
        or workload.get("layer") not in LAYERS
        or not isinstance(workload.get("parameters"), dict)
        or not workload.get("evidence_contract")
        or not workload.get("fixture_hash")
    ):
        errors.append("workload identity is missing")
    if isinstance(build, dict) and isinstance(workload, dict):
        if build.get("renderer") == "software-opengl":
            errors.append("software GL renderer cannot provide hardware timings")
        elif "gl_renderer" in document or needs_gl_renderer(workload.get("layer"), build):
            try:
                require_hardware_gl_renderer(document)
            except ValueError as exc:
                errors.append(str(exc))
    compiler = build.get("compiler") if isinstance(build, dict) else None
    configuration = build.get("configuration") if isinstance(build, dict) else None
    if (
        not isinstance(build, dict)
        or not re.fullmatch(r"[0-9a-f]{40,64}", str(build.get("commit", "")))
        or not re.fullmatch(r"[A-Za-z0-9_.-]{1,32}", str(build.get("preset", "")))
        or build.get("renderer") not in RENDERERS
        or not re.fullmatch(r"[A-Za-z0-9_.+-]{1,128}", str(build.get("binary", "")))
        or not re.fullmatch(r"[0-9a-f]{64}", str(build.get("binary_sha256", "")))
        or not isinstance(compiler, dict)
        or any(
            not compiler.get(field) or compiler.get(field) == "unknown"
            for field in ("id", "version", "target")
        )
        or not isinstance(configuration, dict)
        or set(configuration) != BUILD_CONFIGURATION_FIELDS
        or not re.fullmatch(
            r"[0-9a-f]{64}", str(configuration.get("effective_flags_sha256", ""))
        )
        or any(
            not isinstance(value, str) or "/" in value or "\\" in value
            for value in configuration.values()
        )
        or any(
            "/" in str(compiler.get(field, "")) or "\\" in str(compiler.get(field, ""))
            for field in ("id", "version", "target")
        )
    ):
        errors.append("build identity is missing")
    if (
        not isinstance(platform_data, dict)
        or not platform_data.get("os")
        or not platform_data.get("os_release")
        or not platform_data.get("architecture")
        or platform_data.get("cpu") in {None, "", "unknown"}
    ):
        errors.append("platform identity is missing")
    if isinstance(workload, dict) and isinstance(workload.get("parameters"), dict):
        try:
            reparsed_parameters = parse_parameters(
                [
                    f"{name}={json.dumps(value, separators=(',', ':'))}"
                    for name, value in workload["parameters"].items()
                ]
            )
        except ValueError:
            errors.append("workload parameters are unsafe")
        else:
            if reparsed_parameters != workload["parameters"]:
                errors.append("workload parameters are not canonical")
    sample_policy = document.get("sample_policy")
    if (
        not isinstance(sample_policy, dict)
        or not isinstance(sample_policy.get("warmup"), int)
        or sample_policy.get("warmup", -1) < 0
        or not isinstance(sample_policy.get("samples"), int)
        or sample_policy.get("samples", 0) < 1
    ):
        errors.append("sample policy is invalid")
    if document.get("enforcement") not in {"observation", "gating"}:
        errors.append("enforcement mode is invalid")
    if document.get("enforcement") == "gating" and (
        not isinstance(workload, dict)
        or workload.get("evidence_contract") != "server-smoke"
        or not re.fullmatch(r"[0-9a-f]{40,64}", str(workload.get("fixture_hash", "")))
    ):
        errors.append("gating workload evidence identity is invalid")
    if "tick_subsystem_ms" in document:
        timings = document["tick_subsystem_ms"]
        if not isinstance(timings, dict) or set(timings) != set(TICK_SUBSYSTEMS):
            errors.append("invalid server tick subsystem table")
        elif isinstance(sample_policy, dict):
            for name, timing in timings.items():
                values = timing.get("samples") if isinstance(timing, dict) else None
                if (not isinstance(values, list) or not values
                        or len(values) != sample_policy.get("samples")
                        or not all(valid_duration(value) for value in values)
                        or timing != summarize(values, "ms/tick")):
                    errors.append(f"invalid server tick samples for {name}")
    metric_schema = document.get("metric_schema")
    if not isinstance(metric_schema, dict) or set(metric_schema) != set(metrics or {}):
        errors.append("metric schema does not match metrics")
    if (
        document.get("status") == "evaluated"
        and isinstance(workload, dict)
        and workload.get("layer") == "rendering-gpu"
        and (
            not isinstance(platform_data, dict)
            or platform_data.get("gpu") in {None, "unknown", "not-required"}
            or platform_data.get("driver") in {None, "unknown", "not-required"}
        )
    ):
        errors.append("evaluated GPU result has no GPU or driver identity")
    if isinstance(metrics, dict):
        for name, metric in metrics.items():
            if not isinstance(metric, dict):
                errors.append(f"metric {name} is not an object")
                continue
            if not isinstance(metric.get("unit"), str) or not metric["unit"]:
                errors.append(f"metric {name} has no unit")
                continue
            if metric.get("direction") not in {"lower", "higher"}:
                errors.append(f"metric {name} has invalid direction")
                continue
            if isinstance(metric_schema, dict) and metric_schema.get(name) != {
                "unit": metric.get("unit"),
                "direction": metric.get("direction"),
            }:
                errors.append(f"metric {name} does not match its schema")
            try:
                expected = summarize(
                    metric.get("samples", []),
                    metric.get("unit", ""),
                    metric.get("direction", ""),
                )
            except (TypeError, ValueError):
                errors.append(f"metric {name} has invalid samples")
                continue
            for field in ("sample_count", "p50", "p95", "p99", "max", "mad"):
                if not math.isclose(float(metric.get(field, math.nan)), float(expected[field])):
                    errors.append(f"metric {name} has inconsistent {field}")
    if not errors:
        try:
            expected_key = stable_hash(canonical_identity(document))
        except (KeyError, TypeError):
            errors.append("comparability identity is incomplete")
        else:
            if document.get("comparability_key") != expected_key:
                errors.append("comparability_key does not match the result identity")
    return errors


def load_run(path: Path) -> dict[str, Any]:
    document = json.loads(read_text(path.parent, path))
    errors = validate_run(document)
    if errors:
        raise ValueError("; ".join(errors))
    return document


def validate_rebaseline(document: Any) -> dict[str, str]:
    """Validate the tracked, single-use comparability-key transition."""
    required = {
        "schema",
        "retired_comparability_key",
        "replacement_comparability_key",
        "reason",
    }
    if not isinstance(document, dict) or set(document) != required:
        raise ValueError("re-baseline declaration fields are invalid")
    if document.get("schema") != REBASELINE_SCHEMA:
        raise ValueError(f"re-baseline schema must be {REBASELINE_SCHEMA}")
    retired = document.get("retired_comparability_key")
    replacement = document.get("replacement_comparability_key")
    if not isinstance(retired, str) or not re.fullmatch(r"[0-9a-f]{64}", retired):
        raise ValueError("retired comparability key must be a SHA-256 digest")
    if not isinstance(replacement, str) or not re.fullmatch(
        r"[0-9a-f]{64}", replacement
    ):
        raise ValueError("replacement comparability key must be a SHA-256 digest")
    if retired == replacement:
        raise ValueError("retired and replacement comparability keys must differ")
    reason = document.get("reason")
    if not isinstance(reason, str) or not reason.strip() or len(reason.strip()) > 1000:
        raise ValueError("re-baseline reason must be non-empty prose of at most 1000 characters")
    return {
        "schema": REBASELINE_SCHEMA,
        "retired_comparability_key": retired,
        "replacement_comparability_key": replacement,
        "reason": " ".join(reason.split()),
    }


def load_rebaseline(path: Path | None = None) -> dict[str, str] | None:
    """Load the tracked declaration; absence means the strict default applies."""
    path = REBASELINE_PATH if path is None else path
    try:
        document = json.loads(read_text(path.parent, path))
    except FileNotFoundError:
        return None
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"re-baseline declaration is invalid: {exc}") from exc
    return validate_rebaseline(document)


def mann_whitney_p(left: Sequence[float], right: Sequence[float]) -> float:
    values = list(left) + list(right)
    ordered_indices = sorted(range(len(values)), key=values.__getitem__)
    ranks = [0.0] * len(values)
    tie_counts: list[int] = []
    index = 0
    while index < len(ordered_indices):
        end = index + 1
        while (
            end < len(ordered_indices)
            and values[ordered_indices[end]] == values[ordered_indices[index]]
        ):
            end += 1
        average_rank = (index + 1 + end) / 2.0
        for ordered_index in ordered_indices[index:end]:
            ranks[ordered_index] = average_rank
        tie_counts.append(end - index)
        index = end
    n_left = len(left)
    n_right = len(right)
    rank_sum_left = sum(ranks[:n_left])
    u_left = rank_sum_left - n_left * (n_left + 1) / 2.0
    mean = n_left * n_right / 2.0
    total = n_left + n_right
    if total <= 20:
        observed_distance = abs(u_left - mean)
        extreme = 0
        combinations = 0
        rank_offset = n_left * (n_left + 1) / 2.0
        for selection in itertools.combinations(range(total), n_left):
            permuted_u = sum(ranks[position] for position in selection) - rank_offset
            combinations += 1
            if abs(permuted_u - mean) + 1e-12 >= observed_distance:
                extreme += 1
        return extreme / combinations
    tie_term = sum(count**3 - count for count in tie_counts)
    variance = n_left * n_right / 12.0 * (
        total + 1 - tie_term / (total * (total - 1)) if total > 1 else 0
    )
    if variance <= 0:
        return 1.0
    z = max(0.0, abs(u_left - mean) - 0.5) / math.sqrt(variance)
    return math.erfc(z / math.sqrt(2.0))


def paired_sign_p(base: Sequence[float], candidate: Sequence[float]) -> float:
    """Two-sided exact sign-test p value for ordered base/candidate observations."""
    if len(base) != len(candidate) or not base:
        raise ValueError("paired samples must be non-empty and equal in length")
    deltas = [candidate_value - base_value
              for base_value, candidate_value in zip(base, candidate)]
    positive = sum(delta > 0 for delta in deltas)
    negative = sum(delta < 0 for delta in deltas)
    count = positive + negative
    if count == 0:
        return 1.0
    tail = min(positive, negative)
    probability = 2.0 * sum(math.comb(count, value) for value in range(tail + 1)) / (2**count)
    return min(1.0, probability)


def combine_command(args: argparse.Namespace) -> int:
    try:
        runs = [load_run(path) for path in args.runs]
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"performance fragments are invalid: {exc}", file=sys.stderr)
        return UNEVALUATED
    first = runs[0]
    if any(
        run["status"] != "evaluated"
        or run["comparability_key"] != first["comparability_key"]
        or run["build"] != first["build"]
        or set(run["metrics"]) != set(first["metrics"])
        or ("tick_subsystem_ms" in run) != ("tick_subsystem_ms" in first)
        for run in runs
    ):
        print("performance fragments are not equivalent", file=sys.stderr)
        return UNEVALUATED

    combined = json.loads(json.dumps(first))
    combined["enforcement"] = "gating"
    combined["sample_policy"] = {
        "warmup": sum(run["sample_policy"]["warmup"] for run in runs),
        "samples": sum(run["sample_policy"]["samples"] for run in runs),
    }
    if combined["sample_policy"]["samples"] < MIN_GATING_SAMPLES:
        print("performance fragments are underpowered", file=sys.stderr)
        return UNEVALUATED
    for name, metric in combined["metrics"].items():
        samples = [
            sample
            for run in runs
            for sample in run["metrics"][name]["samples"]
        ]
        combined["metrics"][name] = summarize(
            samples, metric["unit"], metric["direction"]
        )
    if "tick_subsystem_ms" in combined:
        for name in TICK_SUBSYSTEMS:
            samples = [value for run in runs for value in run["tick_subsystem_ms"][name]["samples"]]
            combined["tick_subsystem_ms"][name] = summarize(samples, "ms/tick")
    combined["comparability_key"] = stable_hash(canonical_identity(combined))
    errors = validate_run(combined)
    if errors:
        print(f"combined performance run is invalid: {'; '.join(errors)}", file=sys.stderr)
        return UNEVALUATED
    write_json(args.output, combined)
    print(f"combined {len(runs)} fragments into {args.output}")
    return 0


def compare_runs(
    base: dict[str, Any],
    candidate: dict[str, Any],
    limit: float,
    min_samples: int = MIN_GATING_SAMPLES,
    rebaseline: dict[str, Any] | None = None,
) -> dict[str, Any]:
    declaration = validate_rebaseline(rebaseline) if rebaseline is not None else None
    result: dict[str, Any] = {
        "schema": COMPARISON_SCHEMA,
        "status": "unevaluated",
        "verdict": "unevaluated",
        "policy": {
            "version": "relative-paired-v2",
            "requested_limit_percent": limit,
            "effect_floor_percent": MIN_EFFECT_PERCENT,
            "limit_percent": max(limit, MIN_EFFECT_PERCENT),
            "minimum_samples": min_samples,
            "p_value_max": P_VALUE_MAX,
            "pooled_mad_multiplier": 3.0,
            "test": "paired two-sided sign test",
        },
        "base": {
            "commit": base.get("build", {}).get("commit"),
            "comparability_key": base.get("comparability_key"),
        },
        "candidate": {
            "commit": candidate.get("build", {}).get("commit"),
            "comparability_key": candidate.get("comparability_key"),
        },
        "reasons": [],
        "metrics": {},
    }
    if declaration is not None:
        result["rebaseline"] = {
            "applied": False,
            "retired_comparability_key": declaration["retired_comparability_key"],
            "replacement_comparability_key": declaration[
                "replacement_comparability_key"
            ],
            "reason": declaration["reason"],
            "warning": "declaration does not match this base/candidate transition",
        }
    if not math.isfinite(limit) or limit <= 0 or min_samples < 2:
        result["reasons"] = ["comparison policy is invalid"]
        return result
    if base["status"] != "evaluated" or candidate["status"] != "evaluated":
        result["reasons"] = ["base and candidate must both be evaluated"]
        return result
    if base.get("enforcement") != "gating" or candidate.get("enforcement") != "gating":
        result["reasons"] = ["only gating runs can produce a comparison verdict"]
        return result
    if base["comparability_key"] != candidate["comparability_key"]:
        if declaration is not None and (
            base["comparability_key"]
            == declaration["retired_comparability_key"]
            and candidate["comparability_key"]
            == declaration["replacement_comparability_key"]
        ):
            result["status"] = "evaluated"
            result["verdict"] = "rebaseline"
            result["reasons"] = [
                f"comparability mismatch explicitly re-baselined: {declaration['reason']}"
            ]
            result["rebaseline"]["applied"] = True
            result["rebaseline"].pop("warning")
            return result
        result["reasons"] = ["comparability keys differ"]
        return result

    if set(base["metrics"]) != set(candidate["metrics"]) or not base["metrics"]:
        result["reasons"] = ["metric sets differ or are empty"]
        return result
    if "tick_subsystem_ms" in base or "tick_subsystem_ms" in candidate:
        table = {}
        for name in TICK_SUBSYSTEMS:
            before = base.get("tick_subsystem_ms", {}).get(name, {}).get("p50")
            after = candidate.get("tick_subsystem_ms", {}).get(name, {}).get("p50")
            delta = None if before is None or after is None else after - before
            table[name] = {"base_p50": before, "candidate_p50": after, "delta_ms": delta}
        result["tick_subsystem_ms"] = table
        increases = {
            name: row["delta_ms"] for name, row in table.items()
            if row["delta_ms"] is not None and row["delta_ms"] > 0
        }
        if increases:
            result["largest_tick_increase"] = max(increases, key=increases.get)
    shared = sorted(base["metrics"])
    verdict = "stable"
    for name in shared:
        base_metric = base["metrics"][name]
        candidate_metric = candidate["metrics"][name]
        if (
            base_metric["unit"] != candidate_metric["unit"]
            or base_metric["direction"] != candidate_metric["direction"]
        ):
            result["reasons"] = [f"metric {name} schema differs"]
            return result
        if len(base_metric["samples"]) != len(candidate_metric["samples"]):
            result["reasons"] = [f"metric {name} does not contain paired samples"]
            return result
        if len(base_metric["samples"]) < min_samples:
            result["status"] = "evaluated"
            result["verdict"] = "warning"
            result["reasons"] = [
                f"metric {name} is underpowered: {len(base_metric['samples'])} paired "
                f"observations, {min_samples} required"
            ]
            return result
        base_median = float(base_metric["p50"])
        candidate_median = float(candidate_metric["p50"])
        if base_median <= 0:
            result["reasons"] = [f"metric {name} base median is not positive"]
            return result
        delta = candidate_median - base_median
        delta_percent = delta / base_median * 100.0
        p_value = paired_sign_p(base_metric["samples"], candidate_metric["samples"])
        pooled_mad = math.hypot(float(base_metric["mad"]), float(candidate_metric["mad"]))
        significant = p_value <= P_VALUE_MAX and abs(delta) > 3.0 * pooled_mad
        metric_verdict = "stable"
        direction = base_metric["direction"]
        effective_limit = max(limit, MIN_EFFECT_PERCENT)
        regression = (
            delta_percent >= effective_limit
            if direction == "lower"
            else delta_percent <= -effective_limit
        )
        improvement = (
            delta_percent <= -effective_limit
            if direction == "lower"
            else delta_percent >= effective_limit
        )
        if significant and regression:
            metric_verdict = "regression"
            verdict = "regression"
        elif significant and improvement:
            metric_verdict = "improvement"
            if verdict == "stable":
                verdict = "improvement"
        result["metrics"][name] = {
            "unit": base_metric["unit"],
            "direction": direction,
            "base_sample_count": len(base_metric["samples"]),
            "candidate_sample_count": len(candidate_metric["samples"]),
            "base_p50": base_median,
            "candidate_p50": candidate_median,
            "delta_percent": delta_percent,
            "p_value": p_value,
            "pooled_mad": pooled_mad,
            "verdict": metric_verdict,
        }
    result["status"] = "evaluated"
    result["verdict"] = verdict
    return result


def compare_command(args: argparse.Namespace) -> int:
    try:
        comparison = compare_runs(
            load_run(args.base),
            load_run(args.candidate),
            args.limit,
            args.min_samples,
            load_rebaseline(),
        )
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"performance comparison is invalid: {exc}", file=sys.stderr)
        return UNEVALUATED
    comparison["policy"]["enforcement"] = (
        "observation" if args.report_only else "gating"
    )
    if args.output:
        write_json(args.output, comparison)
    print(json.dumps(comparison, indent=2, sort_keys=True))
    if comparison["status"] != "evaluated":
        return UNEVALUATED
    return 1 if comparison["verdict"] == "regression" and not args.report_only else 0


def validate_command(args: argparse.Namespace) -> int:
    try:
        if args.ladder_baseline:
            document = json.loads(args.run.read_text(encoding="utf-8-sig"))
            if not isinstance(document, dict) or document.get("schema") not in (
                    "luminumbra.render_benchmark.v2", "luminumbra.render_benchmark.v3",
                    "luminumbra.render_benchmark.v4"):
                raise ValueError("Ladder baseline requires a render benchmark capture")
            validate_far_world_reporting(document, ladder_baseline=True)
        else:
            load_run(args.run)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"performance run is invalid: {exc}", file=sys.stderr)
        return 1
    label = "valid Ladder frame evidence" if args.ladder_baseline else "valid performance run"
    print(f"{label}: {args.run}")
    return 0


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(
        epilog=(
            "Fixture re-baselines require a reviewed tools/perf/baselines/rebaseline.json "
            "with schema luminumbra.performance_rebaseline.v1, the exact retired and "
            "replacement comparability keys, and a prose reason. Treat it like a fixture "
            "change: reviewers must verify both identities and the justification, then "
            "remove the declaration after the stored base advances. A stale declaration "
            "only emits evidence metadata and never waives another transition."
        )
    )
    commands = root.add_subparsers(dest="action", required=True)

    run = commands.add_parser("run", help="sample a command and write a performance run")
    run.add_argument("--workload", required=True)
    run.add_argument("--workload-version", default="1")
    run.add_argument("--layer", required=True, choices=LAYERS)
    run.add_argument("--preset", default="perf")
    run.add_argument("--build-manifest", type=Path, required=True)
    run.add_argument("--commit")
    run.add_argument("--renderer", choices=RENDERERS, default="none")
    run.add_argument("--gpu")
    run.add_argument("--driver")
    run.add_argument("--mode", choices=("observation", "gating"), default="observation")
    run.add_argument("--parameter", action="append", default=[])
    run.add_argument("--fixture-hash")
    run.add_argument("--evidence-contract", choices=("server-smoke",))
    run.add_argument("--evidence", type=Path)
    run.add_argument(
        "--evidence-metric",
        action="append",
        default=[],
        choices=sorted(EVIDENCE_METRICS),
        help="also sample this scalar from the evidence artifact each iteration",
    )
    run.add_argument("--warmup", type=int, default=2)
    run.add_argument("--samples", type=int, default=10)
    run.add_argument("--timeout", type=float, default=300.0)
    run.add_argument("--output", type=Path, required=True)
    run.add_argument("command", nargs=argparse.REMAINDER)
    run.set_defaults(handler=run_command)

    for name in ("compare", "bisect-eval"):
        compare = commands.add_parser(name, help="compare base and candidate runs")
        compare.add_argument("--base", type=Path, required=True)
        compare.add_argument("--candidate", type=Path, required=True)
        compare.add_argument("--limit", type=float, default=MIN_EFFECT_PERCENT)
        compare.add_argument("--min-samples", type=int, default=MIN_GATING_SAMPLES)
        compare.add_argument("--report-only", action="store_true")
        compare.add_argument("--output", type=Path)
        compare.set_defaults(handler=compare_command)

    combine = commands.add_parser("combine", help="combine equivalent sampled fragments")
    combine.add_argument("--runs", type=Path, nargs="+", required=True)
    combine.add_argument("--output", type=Path, required=True)
    combine.set_defaults(handler=combine_command)

    validate = commands.add_parser("validate", help="validate a run document")
    validate.add_argument("run", type=Path)
    validate.add_argument("--ladder-baseline", action="store_true",
                          help="validate every measured far-mode frame in a render capture")
    validate.set_defaults(handler=validate_command)
    return root


def main(argv: Sequence[str] | None = None) -> int:
    args = parser().parse_args(argv)
    if getattr(args, "warmup", 0) < 0 or getattr(args, "samples", 1) < 1:
        raise ValueError("warmup must be non-negative and samples must be positive")
    if hasattr(args, "timeout") and (not math.isfinite(args.timeout) or args.timeout <= 0):
        raise ValueError("timeout must be finite and positive")
    if hasattr(args, "limit") and (not math.isfinite(args.limit) or args.limit <= 0):
        raise ValueError("limit must be finite and positive")
    if hasattr(args, "min_samples") and args.min_samples < 2:
        raise ValueError("minimum samples must be at least two")
    return args.handler(args)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(2)
