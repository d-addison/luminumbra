#!/usr/bin/env python3
"""Strict validator, digest pin, and headless capture planner for frozen reference workloads.

Covers the four canonical environments (forest, coast, falls, cave) with pinned
machine/renderer identity, settings, routes, camera viewpoints, deterministic
seed, oblique foliage overdraw coverage, source-frame GPU timings, and
reproducible hidden-window capture recipes (--hidden-window --no-audio).

Pure file-only tooling: never launches the client executable.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import sys
from typing import Any

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from gl_renderer import is_mesa_d3d12_renderer, require_hardware_gl_renderer
import render_contract


SCHEMA = "luminumbra.reference_workloads.v1"
PLAN_SCHEMA = "luminumbra.reference_workload_plan.v1"
DEFAULT_MANIFEST = HERE / "qualification" / "reference-workloads.v1.json"
DEFAULT_SCHEMA = REPO_ROOT / "docs" / "schemas" / "reference-workloads.v1.schema.json"
PINNED_DIGEST = "b44381a9638609a9dca0057b3c09fd468870800ab2c978c26ba2f12090dd8a83"

MAX_MANIFEST_BYTES = 1024 * 1024
IMPLIED_SEED = 424242
PRESET_REVISION = 9
GRAPHICS_PRESET_REVISION = 5
SETTINGS_SCHEMA_VERSION = 2
OVERDRAW_DIAGNOSTIC_VIEW_MODE = 37
CLIENT_BINARY = "luminumbra_client_app" + (".exe" if os.name == "nt" else "")

CANONICAL_WORKLOADS = ("forest", "coast", "falls", "cave")
REQUIRED_POSES = ("ground", "elevated", "high", "cave_air", "waterfall_0")
REQUIRED_WEATHER = ("clear", "rain")
REQUIRED_HEADLESS_FLAGS = (
    "--hidden-window",
    "--no-audio",
    "--no-ui",
    "--no-menu-backdrop",
)
REQUIRED_OVERDRAW_TARGETS = ("ground_cover", "instanced_trees")
REQUIRED_OVERDRAW_FIELDS = (
    "event_id",
    "target",
    "pose",
    "overlay_legend",
    "screenshot",
    "method",
    "units",
)
REQUIRED_RENDERER_IDENTITY_FIELDS = ("vendor", "renderer", "version", "software")
REQUIRED_GPU_FRAME_FIELDS = (
    "frame",
    "gpu_frame",
    "frame_wall_ms",
    "cpu_submit_ms",
    "present_ms",
    "gpu_frame_ms",
    "gpu_pass_sum_ms",
    "passes",
)
WEATHER_TYPES = ("none", "rain", "snow", "fog", "storm")
PRESET_RE = re.compile(r"^[a-z0-9_-]+$")
FLAG_RE = re.compile(r"^--[a-z0-9-]+$")
SOFTWARE_RENDERER_TOKENS = ("llvmpipe", "softpipe", "swrast", "swiftshader", "microsoft basic render")

TOP_KEYS = frozenset((
    "schema",
    "issue",
    "parent_issue",
    "milestone",
    "purpose",
    "machine",
    "renderer",
    "settings",
    "capture_recipe",
    "gpu_timings",
    "oblique_foliage_overdraw",
    "poses",
    "weather",
    "workloads",
))
MACHINE_KEYS = frozenset((
    "source",
    "os",
    "cpu",
    "gpu",
    "driver",
    "renderer_backend",
    "compiler",
    "build_type",
))
RENDERER_KEYS = frozenset((
    "qualified_renderer",
    "context",
    "require_hardware_gl",
    "disallow_software_gl",
    "disallow_mesa_d3d12",
    "disallow_synchronous_readback",
    "required_identity_fields",
))
SETTINGS_KEYS = frozenset((
    "settings_schema_version",
    "graphics",
    "perf_profile",
    "render_scale",
    "framebuffer",
    "isolation_layers",
    "wireframe",
    "vsync",
    "frame_cap",
    "hidden_window",
    "audio",
    "ui",
    "no_menu_backdrop",
))
GRAPHICS_KEYS = frozenset(("base_preset", "preset_revision", "overrides"))
CAPTURE_RECIPE_KEYS = frozenset((
    "visual_routes_source",
    "scene_matrix_source",
    "seed",
    "deterministic_seed_required",
    "fresh_world_per_endpoint",
    "benchmark_schema",
    "paired_runs",
    "alternating_order",
    "warmup_frames",
    "measured_frames",
    "required_flags",
    "benchmark_arguments",
    "pass_timing_arguments",
    "survey_arguments",
    "required_outputs",
))
GPU_TIMINGS_KEYS = frozenset((
    "benchmark_schema",
    "source_frame_join",
    "require_gpu_timers_supported",
    "disallow_missing_samples",
    "disallow_zero_only_passes",
    "warmup_frames",
    "measured_frames",
    "frame_budget_ms",
    "required_frame_fields",
    "required_passes",
    "required_gpu_stages",
    "required_statistics",
    "pass_attribution",
    "benchmark_validator",
))
FRAME_BUDGET_KEYS = frozenset(("p95_max", "p99_max", "max_regression_pct"))
PASS_ATTRIBUTION_KEYS = frozenset(("files", "validator"))
OVERDRAW_KEYS = frozenset((
    "workload",
    "endpoint_index",
    "pose",
    "method",
    "targets",
    "diagnostic_view_mode",
    "separate_from_timing_run",
    "recipe_doc",
    "required_fields",
))
EXPLICIT_POSE_KEYS = frozenset(("kind", "pos", "yaw", "pitch", "fov"))
SURVEY_POSE_KEYS = frozenset((
    "kind",
    "source",
    "survey_label",
    "selector",
    "rank",
    "target",
    "downstream_m",
    "up_m",
    "fov",
))
WORKLOAD_KEYS = frozenset((
    "preset",
    "preset_revision",
    "seed",
    "time_of_day",
    "source_frame_gpu_timings",
    "oblique_foliage_overdraw",
    "endpoints",
))
ENDPOINT_BASE_KEYS = frozenset(("pose", "weather", "role"))
ENDPOINT_OPTIONAL_KEYS = frozenset(("overdraw", "overdraw_targets"))


class ReferenceWorkloadError(ValueError):
    """Raised when a reference workload manifest, plan, or receipt violates the contract."""


def _reject_constant(name: str) -> Any:
    raise ReferenceWorkloadError(f"non-standard JSON constant {name!r}")


def _no_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ReferenceWorkloadError(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def _require_exact_keys(obj: Any, expected: frozenset[str], label: str) -> dict[str, Any]:
    if not isinstance(obj, dict):
        raise ReferenceWorkloadError(f"{label}: must be a JSON object")
    keys = set(obj)
    if keys != expected:
        missing = sorted(expected - keys)
        unexpected = sorted(keys - expected)
        raise ReferenceWorkloadError(
            f"{label}: missing keys {missing}, unexpected keys {unexpected}"
        )
    return obj


def _require_nonempty_str(value: Any, label: str) -> str:
    if not isinstance(value, str) or not value or value != value.strip():
        raise ReferenceWorkloadError(
            f"{label}: must be a non-empty string without leading or trailing whitespace"
        )
    return value


def _require_int(value: Any, label: str, *, minimum: int | None = None, maximum: int | None = None) -> int:
    if type(value) is not int:
        raise ReferenceWorkloadError(f"{label}: must be an integer, got {value!r}")
    if minimum is not None and value < minimum:
        raise ReferenceWorkloadError(f"{label}: {value} below minimum {minimum}")
    if maximum is not None and value > maximum:
        raise ReferenceWorkloadError(f"{label}: {value} above maximum {maximum}")
    return value


def _require_number(
    value: Any,
    label: str,
    *,
    minimum: float | None = None,
    maximum: float | None = None,
    min_open: bool = False,
    max_open: bool = False,
) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise ReferenceWorkloadError(f"{label}: must be a finite number, got {value!r}")
    if minimum is not None and (value <= minimum if min_open else value < minimum):
        raise ReferenceWorkloadError(f"{label}: {value} below bound {minimum}")
    if maximum is not None and (value >= maximum if max_open else value > maximum):
        raise ReferenceWorkloadError(f"{label}: {value} above bound {maximum}")
    return float(value)


def _require_bool(value: Any, label: str, expected: bool | None = None) -> bool:
    if type(value) is not bool:
        raise ReferenceWorkloadError(f"{label}: must be a boolean, got {value!r}")
    if expected is not None and value is not expected:
        raise ReferenceWorkloadError(f"{label}: must be {expected}, got {value}")
    return value


def _require_string_list(value: Any, label: str, *, unique: bool = True, min_len: int = 1) -> list[str]:
    if not isinstance(value, list) or len(value) < min_len:
        raise ReferenceWorkloadError(f"{label}: must be a list of at least {min_len} strings")
    items = [_require_nonempty_str(item, f"{label}[{idx}]") for idx, item in enumerate(value)]
    if unique and len(set(items)) != len(items):
        raise ReferenceWorkloadError(f"{label}: contains duplicate entries")
    return items


def canonical_bytes(data: dict[str, Any]) -> bytes:
    """Serialize data to canonical compact key-sorted UTF-8 JSON bytes."""
    return json.dumps(
        data,
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=False,
        allow_nan=False,
    ).encode("utf-8")


def recipe_digest(data: dict[str, Any]) -> str:
    """Compute the deterministic lowercase SHA-256 digest of a manifest."""
    return hashlib.sha256(canonical_bytes(data)).hexdigest()


def load_reference_workloads(
    path: Path = DEFAULT_MANIFEST,
    *,
    repo_root: Path | None = None,
) -> dict[str, Any]:
    """Read, parse strictly, and validate a reference workloads manifest."""
    target = Path(path)
    try:
        raw = target.read_bytes()
    except OSError as error:
        raise ReferenceWorkloadError(f"cannot read {target}: {error}") from error
    if len(raw) > MAX_MANIFEST_BYTES:
        raise ReferenceWorkloadError(f"{target}: exceeds {MAX_MANIFEST_BYTES} byte limit")
    try:
        text = raw.decode("utf-8")
        data = json.loads(
            text,
            object_pairs_hook=_no_duplicate_keys,
            parse_constant=_reject_constant,
        )
    except ReferenceWorkloadError:
        raise
    except (UnicodeDecodeError, ValueError) as error:
        raise ReferenceWorkloadError(f"{target}: invalid JSON: {error}") from error
    validate_reference_workloads(data, repo_root=repo_root)
    return data


def _validate_machine(machine: Any, repo_root: Path | None) -> dict[str, Any]:
    obj = _require_exact_keys(machine, MACHINE_KEYS, "machine")
    for key in MACHINE_KEYS:
        _require_nonempty_str(obj[key], f"machine.{key}")
    if obj["renderer_backend"] != "OpenGL":
        raise ReferenceWorkloadError("machine.renderer_backend must be 'OpenGL'")
    if obj["build_type"] != "Release":
        raise ReferenceWorkloadError("machine.build_type must be 'Release'")
    if repo_root is not None:
        source_path = repo_root / obj["source"]
        if not source_path.is_file():
            raise ReferenceWorkloadError(f"machine.source not found: {obj['source']}")
        profile = json.loads(source_path.read_text(encoding="utf-8")).get("profile", {})
        for key in ("os", "cpu", "gpu", "driver", "renderer_backend", "compiler", "build_type"):
            if profile.get(key) != obj[key]:
                raise ReferenceWorkloadError(
                    f"machine.{key} disagrees with baseline profile in {obj['source']}"
                )
    return obj


def _validate_renderer(renderer: Any, machine: dict[str, Any]) -> dict[str, Any]:
    obj = _require_exact_keys(renderer, RENDERER_KEYS, "renderer")
    qualified = _require_nonempty_str(obj["qualified_renderer"], "renderer.qualified_renderer")
    lower = qualified.lower()
    if is_mesa_d3d12_renderer(qualified) or any(tok in lower for tok in SOFTWARE_RENDERER_TOKENS):
        raise ReferenceWorkloadError(
            f"renderer.qualified_renderer must pin a native hardware GPU, got {qualified!r}"
        )
    if qualified != machine["gpu"]:
        raise ReferenceWorkloadError(
            "renderer.qualified_renderer must match machine.gpu"
        )
    if obj["context"] != "OpenGL 4.5 core":
        raise ReferenceWorkloadError("renderer.context must be 'OpenGL 4.5 core'")
    _require_bool(obj["require_hardware_gl"], "renderer.require_hardware_gl", True)
    _require_bool(obj["disallow_software_gl"], "renderer.disallow_software_gl", True)
    _require_bool(obj["disallow_mesa_d3d12"], "renderer.disallow_mesa_d3d12", True)
    _require_bool(obj["disallow_synchronous_readback"], "renderer.disallow_synchronous_readback", True)
    fields = _require_string_list(obj["required_identity_fields"], "renderer.required_identity_fields")
    if tuple(fields) != REQUIRED_RENDERER_IDENTITY_FIELDS:
        raise ReferenceWorkloadError(
            f"renderer.required_identity_fields must equal {list(REQUIRED_RENDERER_IDENTITY_FIELDS)}"
        )
    return obj


def _validate_settings(settings: Any) -> dict[str, Any]:
    obj = _require_exact_keys(settings, SETTINGS_KEYS, "settings")
    if _require_int(obj["settings_schema_version"], "settings.settings_schema_version") != SETTINGS_SCHEMA_VERSION:
        raise ReferenceWorkloadError(
            f"settings.settings_schema_version must be {SETTINGS_SCHEMA_VERSION}"
        )
    graphics = _require_exact_keys(obj["graphics"], GRAPHICS_KEYS, "settings.graphics")
    if graphics["base_preset"] != "high":
        raise ReferenceWorkloadError("settings.graphics.base_preset must be 'high'")
    if _require_int(graphics["preset_revision"], "settings.graphics.preset_revision") != GRAPHICS_PRESET_REVISION:
        raise ReferenceWorkloadError(
            f"settings.graphics.preset_revision must be {GRAPHICS_PRESET_REVISION}"
        )
    if not isinstance(graphics["overrides"], dict) or graphics["overrides"]:
        raise ReferenceWorkloadError("settings.graphics.overrides must be an empty object")
    if obj["perf_profile"] != "quality":
        raise ReferenceWorkloadError("settings.perf_profile must be 'quality'")
    scale = _require_number(obj["render_scale"], "settings.render_scale", minimum=0.5, maximum=1.0)
    if scale != 1.0:
        raise ReferenceWorkloadError("settings.render_scale must be 1.0 for quality profile")
    fb = obj["framebuffer"]
    if not isinstance(fb, list) or len(fb) != 2:
        raise ReferenceWorkloadError("settings.framebuffer must be [width, height]")
    width = _require_int(fb[0], "settings.framebuffer[0]", minimum=1, maximum=16384)
    height = _require_int(fb[1], "settings.framebuffer[1]", minimum=1, maximum=16384)
    if [width, height] != [1920, 1080]:
        raise ReferenceWorkloadError("settings.framebuffer must be pinned to [1920, 1080]")
    if obj["isolation_layers"] is not None:
        raise ReferenceWorkloadError("settings.isolation_layers must be null (full layers)")
    _require_bool(obj["wireframe"], "settings.wireframe", False)
    _require_bool(obj["vsync"], "settings.vsync", False)
    if _require_int(obj["frame_cap"], "settings.frame_cap", minimum=0) != 0:
        raise ReferenceWorkloadError("settings.frame_cap must be 0 (uncapped)")
    _require_bool(obj["hidden_window"], "settings.hidden_window", True)
    _require_bool(obj["audio"], "settings.audio", False)
    _require_bool(obj["ui"], "settings.ui", False)
    _require_bool(obj["no_menu_backdrop"], "settings.no_menu_backdrop", True)
    return obj


def _option_value(args: list[str], flag: str, label: str) -> str:
    if flag not in args:
        raise ReferenceWorkloadError(f"{label}: missing required option {flag}")
    idx = args.index(flag)
    if idx + 1 >= len(args) or not args[idx + 1] or args[idx + 1].startswith("--"):
        raise ReferenceWorkloadError(f"{label}: option {flag} requires a value")
    return args[idx + 1]


def _validate_capture_recipe(recipe: Any, settings: dict[str, Any], repo_root: Path | None) -> dict[str, Any]:
    obj = _require_exact_keys(recipe, CAPTURE_RECIPE_KEYS, "capture_recipe")
    routes_src = _require_nonempty_str(obj["visual_routes_source"], "capture_recipe.visual_routes_source")
    matrix_src = _require_nonempty_str(obj["scene_matrix_source"], "capture_recipe.scene_matrix_source")
    if repo_root is not None:
        for rel, lbl in ((routes_src, "visual_routes_source"), (matrix_src, "scene_matrix_source")):
            if not (repo_root / rel).is_file():
                raise ReferenceWorkloadError(f"capture_recipe.{lbl} not found: {rel}")
    seed = _require_int(obj["seed"], "capture_recipe.seed", minimum=1, maximum=2**31 - 1)
    if seed != IMPLIED_SEED:
        raise ReferenceWorkloadError(
            f"capture_recipe.seed must be deterministic implied seed {IMPLIED_SEED}, got {seed}"
        )
    _require_bool(obj["deterministic_seed_required"], "capture_recipe.deterministic_seed_required", True)
    _require_bool(obj["fresh_world_per_endpoint"], "capture_recipe.fresh_world_per_endpoint", True)
    if obj["benchmark_schema"] != "v3":
        raise ReferenceWorkloadError("capture_recipe.benchmark_schema must be 'v3'")
    _require_int(obj["paired_runs"], "capture_recipe.paired_runs", minimum=3)
    _require_bool(obj["alternating_order"], "capture_recipe.alternating_order", True)
    warmup = _require_int(obj["warmup_frames"], "capture_recipe.warmup_frames", minimum=1, maximum=18000)
    measured = _require_int(obj["measured_frames"], "capture_recipe.measured_frames", minimum=1, maximum=18000)
    if warmup != 120 or measured != 600:
        raise ReferenceWorkloadError(
            "capture_recipe must pin warmup_frames=120 and measured_frames=600"
        )
    req_flags = _require_string_list(obj["required_flags"], "capture_recipe.required_flags")
    for flag in req_flags:
        if not FLAG_RE.match(flag):
            raise ReferenceWorkloadError(f"capture_recipe.required_flags: invalid flag {flag!r}")
    for flag in REQUIRED_HEADLESS_FLAGS:
        if flag not in req_flags:
            raise ReferenceWorkloadError(f"capture_recipe.required_flags missing {flag}")
    size_str = f"{settings['framebuffer'][0]}x{settings['framebuffer'][1]}"
    for arg_key in ("benchmark_arguments", "pass_timing_arguments", "survey_arguments"):
        args = _require_string_list(obj[arg_key], f"capture_recipe.{arg_key}", unique=False)
        if "--world-seed" in args:
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key} must not pass --world-seed")
        for flag in req_flags:
            if flag not in args:
                raise ReferenceWorkloadError(
                    f"capture_recipe.{arg_key} missing required headless flag {flag}"
                )
        _option_value(args, "--world-preset", f"capture_recipe.{arg_key}")
    for arg_key in ("benchmark_arguments", "pass_timing_arguments"):
        args = obj[arg_key]
        if _option_value(args, "--capture-size", f"capture_recipe.{arg_key}") != size_str:
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key}: --capture-size must be {size_str}")
        if _option_value(args, "--perf-profile", f"capture_recipe.{arg_key}") != settings["perf_profile"]:
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key}: --perf-profile mismatch")
        if _option_value(args, "--render-benchmark-schema", f"capture_recipe.{arg_key}") != "v3":
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key}: --render-benchmark-schema must be v3")
        if _option_value(args, "--render-benchmark-warmup", f"capture_recipe.{arg_key}") != str(warmup):
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key}: --render-benchmark-warmup mismatch")
        if _option_value(args, "--render-benchmark-frames", f"capture_recipe.{arg_key}") != str(measured):
            raise ReferenceWorkloadError(f"capture_recipe.{arg_key}: --render-benchmark-frames mismatch")
        _option_value(args, "--render-benchmark", f"capture_recipe.{arg_key}")
        _option_value(args, "--scene-config", f"capture_recipe.{arg_key}")
        _option_value(args, "--declare-render-overrides", f"capture_recipe.{arg_key}")
    if "--gpu-pass-timing" not in obj["pass_timing_arguments"]:
        raise ReferenceWorkloadError("capture_recipe.pass_timing_arguments missing --gpu-pass-timing")
    if "--frame-attribution-csv" not in obj["pass_timing_arguments"]:
        raise ReferenceWorkloadError("capture_recipe.pass_timing_arguments missing --frame-attribution-csv")
    _option_value(obj["survey_arguments"], "--survey", "capture_recipe.survey_arguments")
    outputs = _require_string_list(obj["required_outputs"], "capture_recipe.required_outputs")
    for expected in ("scene.json", "render-overrides.json", "benchmark.json", "original.ppm"):
        if expected not in outputs:
            raise ReferenceWorkloadError(f"capture_recipe.required_outputs missing {expected}")
    return obj


def _validate_gpu_timings(
    gpu_timings: Any,
    capture_recipe: dict[str, Any],
    repo_root: Path | None,
) -> dict[str, Any]:
    obj = _require_exact_keys(gpu_timings, GPU_TIMINGS_KEYS, "gpu_timings")
    if obj["benchmark_schema"] != render_contract.SCHEMA:
        raise ReferenceWorkloadError(
            f"gpu_timings.benchmark_schema must be {render_contract.SCHEMA!r}"
        )
    _require_bool(obj["source_frame_join"], "gpu_timings.source_frame_join", True)
    _require_bool(obj["require_gpu_timers_supported"], "gpu_timings.require_gpu_timers_supported", True)
    _require_bool(obj["disallow_missing_samples"], "gpu_timings.disallow_missing_samples", True)
    _require_bool(obj["disallow_zero_only_passes"], "gpu_timings.disallow_zero_only_passes", True)
    warmup = _require_int(obj["warmup_frames"], "gpu_timings.warmup_frames", minimum=1, maximum=18000)
    measured = _require_int(obj["measured_frames"], "gpu_timings.measured_frames", minimum=1, maximum=18000)
    if warmup != capture_recipe["warmup_frames"] or measured != capture_recipe["measured_frames"]:
        raise ReferenceWorkloadError(
            "gpu_timings warmup_frames/measured_frames must match capture_recipe"
        )
    budget = _require_exact_keys(obj["frame_budget_ms"], FRAME_BUDGET_KEYS, "gpu_timings.frame_budget_ms")
    p95 = _require_number(budget["p95_max"], "gpu_timings.frame_budget_ms.p95_max", minimum=0.0, min_open=True)
    p99 = _require_number(budget["p99_max"], "gpu_timings.frame_budget_ms.p99_max", minimum=0.0, min_open=True)
    _require_number(
        budget["max_regression_pct"],
        "gpu_timings.frame_budget_ms.max_regression_pct",
        minimum=0.0,
        min_open=True,
    )
    if p95 > p99:
        raise ReferenceWorkloadError("gpu_timings.frame_budget_ms: p95_max must not exceed p99_max")
    frame_fields = _require_string_list(obj["required_frame_fields"], "gpu_timings.required_frame_fields")
    for field in REQUIRED_GPU_FRAME_FIELDS:
        if field not in frame_fields:
            raise ReferenceWorkloadError(f"gpu_timings.required_frame_fields missing {field!r}")
    passes = _require_string_list(obj["required_passes"], "gpu_timings.required_passes")
    if tuple(passes) != render_contract.PASSES:
        raise ReferenceWorkloadError("gpu_timings.required_passes must match render_contract.PASSES")
    stages = _require_string_list(obj["required_gpu_stages"], "gpu_timings.required_gpu_stages")
    if tuple(stages) != render_contract.GPU_STAGES:
        raise ReferenceWorkloadError("gpu_timings.required_gpu_stages must match render_contract.GPU_STAGES")
    stats = _require_string_list(obj["required_statistics"], "gpu_timings.required_statistics")
    if tuple(stats) != render_contract.STATS:
        raise ReferenceWorkloadError("gpu_timings.required_statistics must match render_contract.STATS")
    pa = _require_exact_keys(obj["pass_attribution"], PASS_ATTRIBUTION_KEYS, "gpu_timings.pass_attribution")
    pa_files = _require_string_list(pa["files"], "gpu_timings.pass_attribution.files")
    for expected in (
        "logs/pass-attribution.csv",
        "logs/pass-attribution-summary.csv",
        "logs/gpu-pass-timing.csv",
        "logs/gpu-pass-timing-summary.csv",
        "logs/gpu-pass-timing.json",
    ):
        if expected not in pa_files:
            raise ReferenceWorkloadError(f"gpu_timings.pass_attribution.files missing {expected}")
    pa_validator = _require_nonempty_str(pa["validator"], "gpu_timings.pass_attribution.validator")
    bench_validator = _require_nonempty_str(obj["benchmark_validator"], "gpu_timings.benchmark_validator")
    if repo_root is not None:
        for rel, lbl in (
            (pa_validator, "gpu_timings.pass_attribution.validator"),
            (bench_validator, "gpu_timings.benchmark_validator"),
        ):
            if not (repo_root / rel).is_file():
                raise ReferenceWorkloadError(f"{lbl} not found: {rel}")
    return obj


def _validate_poses(poses: Any, repo_root: Path | None) -> dict[str, Any]:
    obj = _require_exact_keys(poses, frozenset(REQUIRED_POSES), "poses")
    for name in ("ground", "elevated", "high", "cave_air"):
        pose = _require_exact_keys(obj[name], EXPLICIT_POSE_KEYS, f"poses.{name}")
        if pose["kind"] != "explicit":
            raise ReferenceWorkloadError(f"poses.{name}.kind must be 'explicit'")
        pos = pose["pos"]
        if not isinstance(pos, list) or len(pos) != 3:
            raise ReferenceWorkloadError(f"poses.{name}.pos must have 3 coordinates")
        for axis, coord in zip("xyz", pos):
            _require_number(coord, f"poses.{name}.pos.{axis}")
        _require_number(pose["yaw"], f"poses.{name}.yaw")
        _require_number(pose["pitch"], f"poses.{name}.pitch", minimum=-90.0, maximum=90.0)
        _require_number(pose["fov"], f"poses.{name}.fov", minimum=0.0, maximum=180.0, min_open=True, max_open=True)
    wf = _require_exact_keys(obj["waterfall_0"], SURVEY_POSE_KEYS, "poses.waterfall_0")
    if wf["kind"] != "survey_derived":
        raise ReferenceWorkloadError("poses.waterfall_0.kind must be 'survey_derived'")
    source = _require_nonempty_str(wf["source"], "poses.waterfall_0.source")
    if repo_root is not None and not (repo_root / source).is_file():
        raise ReferenceWorkloadError(f"poses.waterfall_0.source not found: {source}")
    _require_nonempty_str(wf["survey_label"], "poses.waterfall_0.survey_label")
    _require_nonempty_str(wf["selector"], "poses.waterfall_0.selector")
    _require_int(wf["rank"], "poses.waterfall_0.rank", minimum=0)
    _require_nonempty_str(wf["target"], "poses.waterfall_0.target")
    ds = _require_exact_keys(wf["downstream_m"], frozenset(("base", "per_drop_m")), "poses.waterfall_0.downstream_m")
    _require_number(ds["base"], "poses.waterfall_0.downstream_m.base", minimum=0.0, min_open=True)
    _require_number(ds["per_drop_m"], "poses.waterfall_0.downstream_m.per_drop_m", minimum=0.0)
    up = _require_exact_keys(
        wf["up_m"],
        frozenset(("base", "per_drop_m", "minimum_ground_clearance")),
        "poses.waterfall_0.up_m",
    )
    _require_number(up["base"], "poses.waterfall_0.up_m.base", minimum=0.0, min_open=True)
    _require_number(up["per_drop_m"], "poses.waterfall_0.up_m.per_drop_m", minimum=0.0)
    _require_number(up["minimum_ground_clearance"], "poses.waterfall_0.up_m.minimum_ground_clearance", minimum=0.0)
    _require_number(wf["fov"], "poses.waterfall_0.fov", minimum=0.0, maximum=180.0, min_open=True, max_open=True)
    return obj


def _validate_weather(weather: Any) -> dict[str, Any]:
    obj = _require_exact_keys(weather, frozenset(REQUIRED_WEATHER), "weather")
    for name in REQUIRED_WEATHER:
        entry = _require_exact_keys(obj[name], frozenset(("type", "intensity")), f"weather.{name}")
        if entry["type"] not in WEATHER_TYPES:
            raise ReferenceWorkloadError(f"weather.{name}.type must be one of {WEATHER_TYPES}")
        _require_number(entry["intensity"], f"weather.{name}.intensity", minimum=0.0, maximum=1.0)
    return obj


def _validate_overdraw(
    overdraw: Any,
    poses: dict[str, Any],
    workloads: dict[str, Any],
    repo_root: Path | None,
) -> dict[str, Any]:
    obj = _require_exact_keys(overdraw, OVERDRAW_KEYS, "oblique_foliage_overdraw")
    workload_name = _require_nonempty_str(obj["workload"], "oblique_foliage_overdraw.workload")
    if workload_name != "forest":
        raise ReferenceWorkloadError("oblique_foliage_overdraw.workload must be 'forest'")
    pose_name = _require_nonempty_str(obj["pose"], "oblique_foliage_overdraw.pose")
    if pose_name not in poses or poses[pose_name]["kind"] != "explicit":
        raise ReferenceWorkloadError(f"oblique_foliage_overdraw.pose must reference an explicit pose, got {pose_name!r}")
    method = _require_nonempty_str(obj["method"], "oblique_foliage_overdraw.method")
    targets = _require_string_list(obj["targets"], "oblique_foliage_overdraw.targets")
    if set(targets) != set(REQUIRED_OVERDRAW_TARGETS):
        raise ReferenceWorkloadError(
            f"oblique_foliage_overdraw.targets must cover {list(REQUIRED_OVERDRAW_TARGETS)}"
        )
    if _require_int(obj["diagnostic_view_mode"], "oblique_foliage_overdraw.diagnostic_view_mode") != OVERDRAW_DIAGNOSTIC_VIEW_MODE:
        raise ReferenceWorkloadError(
            f"oblique_foliage_overdraw.diagnostic_view_mode must be {OVERDRAW_DIAGNOSTIC_VIEW_MODE}"
        )
    _require_bool(obj["separate_from_timing_run"], "oblique_foliage_overdraw.separate_from_timing_run", True)
    recipe_doc = _require_nonempty_str(obj["recipe_doc"], "oblique_foliage_overdraw.recipe_doc")
    if repo_root is not None and not (repo_root / recipe_doc).is_file():
        raise ReferenceWorkloadError(f"oblique_foliage_overdraw.recipe_doc not found: {recipe_doc}")
    fields = _require_string_list(obj["required_fields"], "oblique_foliage_overdraw.required_fields")
    for field in REQUIRED_OVERDRAW_FIELDS:
        if field not in fields:
            raise ReferenceWorkloadError(f"oblique_foliage_overdraw.required_fields missing {field!r}")
    forest = workloads[workload_name]
    if forest["oblique_foliage_overdraw"] is not True:
        raise ReferenceWorkloadError("workloads.forest.oblique_foliage_overdraw must be true")
    idx = _require_int(
        obj["endpoint_index"],
        "oblique_foliage_overdraw.endpoint_index",
        minimum=0,
        maximum=len(forest["endpoints"]) - 1,
    )
    endpoint = forest["endpoints"][idx]
    if endpoint["pose"] != pose_name:
        raise ReferenceWorkloadError(
            "oblique_foliage_overdraw.pose disagrees with forest endpoint pose"
        )
    if endpoint.get("overdraw") != method:
        raise ReferenceWorkloadError(
            "forest oblique endpoint must declare matching overdraw method"
        )
    if endpoint.get("overdraw_targets") != targets:
        raise ReferenceWorkloadError(
            "forest oblique endpoint must declare matching overdraw_targets"
        )
    return obj


def _validate_workloads(
    workloads: Any,
    poses: dict[str, Any],
    weather: dict[str, Any],
    capture_recipe: dict[str, Any],
    repo_root: Path | None,
) -> dict[str, Any]:
    obj = _require_exact_keys(workloads, frozenset(CANONICAL_WORKLOADS), "workloads")
    expected_seed = capture_recipe["seed"]
    for name in CANONICAL_WORKLOADS:
        wl = _require_exact_keys(obj[name], WORKLOAD_KEYS, f"workloads.{name}")
        preset = _require_nonempty_str(wl["preset"], f"workloads.{name}.preset")
        if not PRESET_RE.match(preset):
            raise ReferenceWorkloadError(f"workloads.{name}.preset: invalid identifier {preset!r}")
        rev = _require_int(wl["preset_revision"], f"workloads.{name}.preset_revision")
        if rev != PRESET_REVISION:
            raise ReferenceWorkloadError(
                f"workloads.{name}.preset_revision must be {PRESET_REVISION}, got {rev}"
            )
        if repo_root is not None:
            preset_file = repo_root / "worlds" / "atlas" / "presets" / f"{preset}.json"
            if not preset_file.is_file():
                raise ReferenceWorkloadError(f"workloads.{name}: preset file missing: {preset_file.name}")
            preset_json = json.loads(preset_file.read_text(encoding="utf-8"))
            if preset_json.get("schema_rev") != rev:
                raise ReferenceWorkloadError(
                    f"workloads.{name}: preset schema_rev disagrees with preset_revision {rev}"
                )
        seed = _require_int(wl["seed"], f"workloads.{name}.seed", minimum=1, maximum=2**31 - 1)
        if seed != expected_seed:
            raise ReferenceWorkloadError(
                f"workloads.{name}.seed must equal deterministic capture seed {expected_seed}, got {seed}"
            )
        _require_number(wl["time_of_day"], f"workloads.{name}.time_of_day", minimum=0.0, maximum=1.0, max_open=True)
        _require_bool(wl["source_frame_gpu_timings"], f"workloads.{name}.source_frame_gpu_timings", True)
        _require_bool(wl["oblique_foliage_overdraw"], f"workloads.{name}.oblique_foliage_overdraw")
        endpoints = wl["endpoints"]
        if not isinstance(endpoints, list) or len(endpoints) < 3:
            raise ReferenceWorkloadError(f"workloads.{name}.endpoints must have at least 3 endpoints")
        for idx, ep in enumerate(endpoints):
            label = f"workloads.{name}.endpoints[{idx}]"
            if not isinstance(ep, dict):
                raise ReferenceWorkloadError(f"{label}: must be an object")
            ep_keys = set(ep)
            if not ENDPOINT_BASE_KEYS.issubset(ep_keys) or not ep_keys.issubset(ENDPOINT_BASE_KEYS | ENDPOINT_OPTIONAL_KEYS):
                raise ReferenceWorkloadError(f"{label}: invalid endpoint keys {sorted(ep_keys)}")
            pose_id = _require_nonempty_str(ep["pose"], f"{label}.pose")
            if pose_id not in poses:
                raise ReferenceWorkloadError(f"{label}.pose: unknown pose {pose_id!r}")
            weather_id = _require_nonempty_str(ep["weather"], f"{label}.weather")
            if weather_id not in weather:
                raise ReferenceWorkloadError(f"{label}.weather: unknown weather {weather_id!r}")
            _require_nonempty_str(ep["role"], f"{label}.role")
            if ("overdraw" in ep) != ("overdraw_targets" in ep):
                raise ReferenceWorkloadError(f"{label}: overdraw and overdraw_targets must appear together")
            if "overdraw" in ep:
                _require_nonempty_str(ep["overdraw"], f"{label}.overdraw")
                _require_string_list(ep["overdraw_targets"], f"{label}.overdraw_targets")
    # Environment-specific coverage invariants
    forest_poses = [ep["pose"] for ep in obj["forest"]["endpoints"]]
    if "ground" not in forest_poses or "elevated" not in forest_poses:
        raise ReferenceWorkloadError("workloads.forest must include both ground and elevated poses")
    coast_poses = [ep["pose"] for ep in obj["coast"]["endpoints"]]
    if "elevated" not in coast_poses or "high" not in coast_poses:
        raise ReferenceWorkloadError("workloads.coast must include both elevated and aerial high poses")
    falls_weathers = {ep["weather"] for ep in obj["falls"]["endpoints"]}
    falls_poses = {ep["pose"] for ep in obj["falls"]["endpoints"]}
    if falls_poses != {"waterfall_0"} or not {"clear", "rain"}.issubset(falls_weathers):
        raise ReferenceWorkloadError("workloads.falls must cover waterfall_0 in both clear and rain weather")
    cave_poses = [ep["pose"] for ep in obj["cave"]["endpoints"]]
    if "ground" not in cave_poses or "cave_air" not in cave_poses:
        raise ReferenceWorkloadError("workloads.cave must include both ground and cave_air poses")
    if obj["cave"]["time_of_day"] != 0.5:
        raise ReferenceWorkloadError("workloads.cave must pin night time_of_day=0.5")
    return obj


def validate_reference_workloads(
    data: Any,
    *,
    repo_root: Path | None = None,
) -> dict[str, Any]:
    """Strictly validate a parsed reference workloads manifest."""
    doc = _require_exact_keys(data, TOP_KEYS, "manifest")
    if doc["schema"] != SCHEMA:
        raise ReferenceWorkloadError(f"schema must be {SCHEMA!r}, got {doc['schema']!r}")
    if _require_int(doc["issue"], "issue") != 2659:
        raise ReferenceWorkloadError("issue must be 2659")
    if _require_int(doc["parent_issue"], "parent_issue") != 2246:
        raise ReferenceWorkloadError("parent_issue must be 2246")
    if doc["milestone"] != "v0.8.0":
        raise ReferenceWorkloadError("milestone must be 'v0.8.0'")
    _require_nonempty_str(doc["purpose"], "purpose")
    machine = _validate_machine(doc["machine"], repo_root)
    _validate_renderer(doc["renderer"], machine)
    settings = _validate_settings(doc["settings"])
    capture_recipe = _validate_capture_recipe(doc["capture_recipe"], settings, repo_root)
    _validate_gpu_timings(doc["gpu_timings"], capture_recipe, repo_root)
    poses = _validate_poses(doc["poses"], repo_root)
    weather = _validate_weather(doc["weather"])
    workloads = _validate_workloads(doc["workloads"], poses, weather, capture_recipe, repo_root)
    _validate_overdraw(doc["oblique_foliage_overdraw"], poses, workloads, repo_root)
    return doc


def validate_overdraw_receipt(receipt: Any, contract: dict[str, Any]) -> dict[str, Any]:
    """Validate an oblique foliage overdraw capture receipt against the frozen contract."""
    if not isinstance(receipt, dict):
        raise ReferenceWorkloadError("overdraw receipt must be a JSON object")
    spec = contract["oblique_foliage_overdraw"]
    if receipt.get("workload") != spec["workload"]:
        raise ReferenceWorkloadError(f"overdraw receipt workload must be {spec['workload']!r}")
    if receipt.get("pose_name") != spec["pose"]:
        raise ReferenceWorkloadError(f"overdraw receipt pose_name must be {spec['pose']!r}")
    if receipt.get("separate_from_timing_run") is not True:
        raise ReferenceWorkloadError("overdraw capture must be separate_from_timing_run")
    expected_pose = contract["poses"][spec["pose"]]
    expected_camera = {
        "pos": expected_pose["pos"],
        "yaw": expected_pose["yaw"],
        "pitch": expected_pose["pitch"],
        "fov": expected_pose["fov"],
    }
    captures = receipt.get("captures")
    if not isinstance(captures, list) or not captures:
        raise ReferenceWorkloadError("overdraw receipt requires a non-empty captures list")
    seen_targets: set[str] = set()
    for idx, entry in enumerate(captures):
        label = f"overdraw.captures[{idx}]"
        if not isinstance(entry, dict):
            raise ReferenceWorkloadError(f"{label}: must be an object")
        for field in spec["required_fields"]:
            if field not in entry:
                raise ReferenceWorkloadError(f"{label}: missing required field {field!r}")
        _require_int(entry["event_id"], f"{label}.event_id", minimum=1)
        target = _require_nonempty_str(entry["target"], f"{label}.target")
        if target not in spec["targets"]:
            raise ReferenceWorkloadError(f"{label}.target: unexpected target {target!r}")
        if target in seen_targets:
            raise ReferenceWorkloadError(f"{label}.target: duplicate target {target!r}")
        seen_targets.add(target)
        if entry["pose"] != expected_camera:
            raise ReferenceWorkloadError(f"{label}.pose does not match pinned oblique pose")
        if entry["method"] != spec["method"]:
            raise ReferenceWorkloadError(f"{label}.method must be {spec['method']!r}")
        _require_nonempty_str(entry["overlay_legend"], f"{label}.overlay_legend")
        _require_nonempty_str(entry["screenshot"], f"{label}.screenshot")
        _require_nonempty_str(entry["units"], f"{label}.units")
    missing_targets = sorted(set(spec["targets"]) - seen_targets)
    if missing_targets:
        raise ReferenceWorkloadError(f"overdraw receipt missing targets: {missing_targets}")
    return receipt


def validate_source_frame_gpu_timings(report: Any, contract: dict[str, Any]) -> dict[str, Any]:
    """Validate source-frame GPU timings in a render_benchmark.v3 artifact against the contract."""
    if not isinstance(report, dict):
        raise ReferenceWorkloadError("timing report must be a JSON object")
    timings = contract["gpu_timings"]
    if report.get("schema") != timings["benchmark_schema"]:
        raise ReferenceWorkloadError(
            f"timing report schema must be {timings['benchmark_schema']!r}"
        )
    try:
        device = require_hardware_gl_renderer(report)
    except ValueError as error:
        raise ReferenceWorkloadError(str(error)) from error
    expected_renderer = contract["renderer"]["qualified_renderer"]
    if device["renderer"] != expected_renderer:
        raise ReferenceWorkloadError(
            f"gl_renderer.renderer {device['renderer']!r} != pinned {expected_renderer!r}"
        )
    if report.get("gpu_timers_supported") is not True:
        raise ReferenceWorkloadError("gpu_timers_supported must be true")
    warmup = timings["warmup_frames"]
    measured = timings["measured_frames"]
    if report.get("warmup_frames") != warmup or report.get("frames") != measured:
        raise ReferenceWorkloadError(
            f"timing report must have warmup_frames={warmup} and frames={measured}"
        )
    width, height = contract["settings"]["framebuffer"]
    if report.get("width") != width or report.get("height") != height:
        raise ReferenceWorkloadError(f"timing report resolution must be {width}x{height}")
    if report.get("render_scale") != contract["settings"]["render_scale"]:
        raise ReferenceWorkloadError("timing report render_scale mismatch")
    rows = report.get("frame_samples")
    if not isinstance(rows, list) or len(rows) != measured:
        raise ReferenceWorkloadError(f"frame_samples must contain exactly {measured} rows")
    required_passes = set(timings["required_passes"])
    for idx, row in enumerate(rows):
        if not isinstance(row, dict):
            raise ReferenceWorkloadError(f"frame_samples[{idx}] must be an object")
        for field in timings["required_frame_fields"]:
            if field not in row:
                raise ReferenceWorkloadError(f"frame_samples[{idx}] missing required field {field!r}")
        expected_frame = warmup + idx
        if type(row["frame"]) is not int or type(row["gpu_frame"]) is not int:
            raise ReferenceWorkloadError(f"frame_samples[{idx}] frame/gpu_frame must be integers")
        if row["frame"] != expected_frame or row["gpu_frame"] != expected_frame:
            raise ReferenceWorkloadError(
                f"frame_samples[{idx}] source-frame GPU join mismatch: "
                f"frame={row['frame']}, gpu_frame={row['gpu_frame']}, expected={expected_frame}"
            )
        for metric in ("frame_wall_ms", "cpu_submit_ms", "present_ms", "gpu_frame_ms", "gpu_pass_sum_ms"):
            _require_number(row[metric], f"frame_samples[{idx}].{metric}", minimum=0.0)
        if row["gpu_frame_ms"] + render_contract.GPU_EPSILON_MS < row["gpu_pass_sum_ms"]:
            raise ReferenceWorkloadError(
                f"frame_samples[{idx}] gpu_frame_ms is shorter than gpu_pass_sum_ms"
            )
        passes = row["passes"]
        if not isinstance(passes, dict) or not required_passes.issubset(passes):
            raise ReferenceWorkloadError(f"frame_samples[{idx}] missing required passes")
        for pass_name in required_passes:
            timer = passes[pass_name]
            if not isinstance(timer, dict) or type(timer.get("issued")) is not bool:
                raise ReferenceWorkloadError(f"frame_samples[{idx}].passes.{pass_name} invalid")
            if timer["issued"]:
                _require_number(timer.get("ms"), f"frame_samples[{idx}].passes.{pass_name}.ms", minimum=0.0)
            elif timer.get("ms") is not None:
                raise ReferenceWorkloadError(
                    f"frame_samples[{idx}].passes.{pass_name} unissued timer must be null"
                )
    dist = report.get("distribution")
    if not isinstance(dist, dict):
        raise ReferenceWorkloadError("timing report missing distribution")
    for metric in render_contract.METRICS:
        block = dist.get(metric)
        if not isinstance(block, dict):
            raise ReferenceWorkloadError(f"distribution missing {metric}")
        if block.get("sample_count") != measured or block.get("unavailable_count") != 0:
            raise ReferenceWorkloadError(f"distribution.{metric} incomplete or has unavailable samples")
        for stat_name in timings["required_statistics"]:
            _require_number(block.get(stat_name), f"distribution.{metric}.{stat_name}", minimum=0.0)
    return report


def _scene_config_for(
    pose: dict[str, Any],
    time_of_day: float,
    weather: dict[str, Any],
    screenshot: str,
) -> dict[str, Any]:
    """Build a --scene-config payload without world_seed (implied 424242 in benchmark mode)."""
    return {
        "camera": {
            "pos": list(pose["pos"]),
            "yaw": pose["yaw"],
            "pitch": pose["pitch"],
            "fov": pose["fov"],
        },
        "time_of_day": time_of_day,
        "weather": dict(weather),
        "screenshot": screenshot,
    }


def _substitute_args(template: list[str], mapping: dict[str, str]) -> list[str]:
    result: list[str] = []
    for token in template:
        value = token
        for key, replacement in mapping.items():
            value = value.replace("{" + key + "}", replacement)
        result.append(value)
    return result


def build_capture_plan(
    contract: dict[str, Any],
    *,
    client: str,
    out_dir: Path,
    runtime_root: Path = REPO_ROOT,
    waterfall_pose: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Build a deterministic headless capture plan for all 4 reference workloads."""
    validate_reference_workloads(contract)
    out = Path(out_dir)
    root = Path(runtime_root)
    recipe = contract["capture_recipe"]
    digest = recipe_digest(contract)
    planned_workloads: dict[str, Any] = {}

    if waterfall_pose is not None:
        wf = _require_exact_keys(
            {"kind": "explicit", **waterfall_pose},
            EXPLICIT_POSE_KEYS,
            "waterfall_pose",
        )
        if not isinstance(wf["pos"], list) or len(wf["pos"]) != 3:
            raise ReferenceWorkloadError("waterfall_pose.pos must have 3 finite coordinates")
        for axis, coord in zip("xyz", wf["pos"]):
            _require_number(coord, f"waterfall_pose.pos.{axis}")
        _require_number(wf["yaw"], "waterfall_pose.yaw")
        _require_number(wf["pitch"], "waterfall_pose.pitch", minimum=-90.0, maximum=90.0)
        _require_number(wf["fov"], "waterfall_pose.fov", minimum=0.0, maximum=180.0, min_open=True, max_open=True)
    else:
        wf = None

    for name in CANONICAL_WORKLOADS:
        wl = contract["workloads"][name]
        preset = wl["preset"]
        wl_dir = out / name
        survey_step = None
        if any(contract["poses"][ep["pose"]]["kind"] == "survey_derived" for ep in wl["endpoints"]):
            survey_dir = wl_dir / "survey"
            survey_save = wl_dir / "survey-saves"
            survey_argv = [client] + _substitute_args(
                recipe["survey_arguments"],
                {
                    "preset": preset,
                    "survey_dir": survey_dir.as_posix(),
                    "save_root": survey_save.as_posix(),
                    "runtime_root": root.as_posix(),
                },
            )
            survey_step = {
                "preset": preset,
                "survey_dir": survey_dir.as_posix(),
                "command": survey_argv,
            }

        planned_endpoints = []
        for idx, ep in enumerate(wl["endpoints"]):
            ep_dir = wl_dir / f"{idx:02d}_{ep['role']}"
            pose_spec = contract["poses"][ep["pose"]]
            weather_spec = contract["weather"][ep["weather"]]
            scene_path = ep_dir / "scene.json"
            bench_path = ep_dir / "benchmark.json"
            pass_bench_path = ep_dir / "pass-timing-benchmark.json"
            screenshot_path = ep_dir / "original.ppm"
            overrides_path = ep_dir / "render-overrides.json"
            pass_overrides_path = ep_dir / "pass-timing-overrides.json"
            save_root = ep_dir / "saves"
            pass_save_root = ep_dir / "pass-timing-saves"

            resolved_pose = pose_spec if pose_spec["kind"] == "explicit" else wf
            if resolved_pose is None:
                planned_endpoints.append({
                    "index": idx,
                    "role": ep["role"],
                    "pose": ep["pose"],
                    "weather": ep["weather"],
                    "state": "pending_survey_pose",
                    "scene_config": None,
                    "benchmark_command": None,
                    "pass_timing_command": None,
                    "overdraw": ep.get("overdraw"),
                    "overdraw_targets": ep.get("overdraw_targets"),
                })
                continue

            scene_cfg = _scene_config_for(
                resolved_pose,
                wl["time_of_day"],
                weather_spec,
                screenshot_path.as_posix(),
            )
            bench_overrides = {
                "cli:--no-ui": "true",
                "cli:--scene-config": scene_path.as_posix(),
            }
            pass_overrides = {
                "cli:--no-ui": "true",
                "cli:--scene-config": scene_path.as_posix(),
                "cli:--gpu-pass-timing": "true",
                "cli:--frame-attribution-csv": "true",
            }
            bench_argv = [client] + _substitute_args(
                recipe["benchmark_arguments"],
                {
                    "preset": preset,
                    "benchmark": bench_path.as_posix(),
                    "screenshot": screenshot_path.as_posix(),
                    "scene": scene_path.as_posix(),
                    "overrides": overrides_path.as_posix(),
                    "save_root": save_root.as_posix(),
                    "runtime_root": root.as_posix(),
                },
            )
            pass_argv = [client] + _substitute_args(
                recipe["pass_timing_arguments"],
                {
                    "preset": preset,
                    "benchmark": pass_bench_path.as_posix(),
                    "scene": scene_path.as_posix(),
                    "overrides": pass_overrides_path.as_posix(),
                    "save_root": pass_save_root.as_posix(),
                    "runtime_root": root.as_posix(),
                },
            )
            planned_endpoints.append({
                "index": idx,
                "role": ep["role"],
                "pose": ep["pose"],
                "weather": ep["weather"],
                "state": "ready",
                "scene_path": scene_path.as_posix(),
                "scene_config": scene_cfg,
                "benchmark_overrides_path": overrides_path.as_posix(),
                "benchmark_overrides": bench_overrides,
                "pass_timing_overrides_path": pass_overrides_path.as_posix(),
                "pass_timing_overrides": pass_overrides,
                "benchmark_command": bench_argv,
                "pass_timing_command": pass_argv,
                "overdraw": ep.get("overdraw"),
                "overdraw_targets": ep.get("overdraw_targets"),
            })

        planned_workloads[name] = {
            "preset": preset,
            "preset_revision": wl["preset_revision"],
            "seed": wl["seed"],
            "time_of_day": wl["time_of_day"],
            "source_frame_gpu_timings": wl["source_frame_gpu_timings"],
            "oblique_foliage_overdraw": wl["oblique_foliage_overdraw"],
            "survey_step": survey_step,
            "endpoints": planned_endpoints,
        }

    return {
        "schema": PLAN_SCHEMA,
        "manifest_schema": contract["schema"],
        "manifest_digest": digest,
        "qualified_renderer": contract["renderer"]["qualified_renderer"],
        "settings": contract["settings"],
        "paired_runs": recipe["paired_runs"],
        "alternating_order": recipe["alternating_order"],
        "warmup_frames": recipe["warmup_frames"],
        "measured_frames": recipe["measured_frames"],
        "oblique_foliage_overdraw": contract["oblique_foliage_overdraw"],
        "workloads": planned_workloads,
    }


def _join_command(argv: list[str]) -> str:
    return " ".join(shlex.quote(arg) for arg in argv)


def emit_capture_plan(plan: dict[str, Any], out_dir: Path) -> Path:
    """Write the plan manifest, per-endpoint scene/override JSON files, and commands.txt."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    command_lines: list[str] = []
    for name in CANONICAL_WORKLOADS:
        wl = plan["workloads"][name]
        if wl["survey_step"] is not None:
            command_lines.append(f"# {name}: prerequisite waterfall_0 survey (NEEDS-NATIVE-RUN)")
            command_lines.append(_join_command(wl["survey_step"]["command"]))
            command_lines.append("")
        for ep in wl["endpoints"]:
            if ep["state"] != "ready":
                command_lines.append(
                    f"# {name}[{ep['index']}] {ep['role']}: pending survey pose ({ep['pose']})"
                )
                command_lines.append("")
                continue
            scene_path = Path(ep["scene_path"])
            scene_path.parent.mkdir(parents=True, exist_ok=True)
            scene_path.write_text(
                json.dumps(ep["scene_config"], indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )
            Path(ep["benchmark_overrides_path"]).write_text(
                json.dumps(ep["benchmark_overrides"], indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )
            Path(ep["pass_timing_overrides_path"]).write_text(
                json.dumps(ep["pass_timing_overrides"], indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )
            command_lines.append(
                f"# {name}[{ep['index']}] {ep['role']}: benchmark + source-frame GPU timings (NEEDS-NATIVE-RUN)"
            )
            command_lines.append(_join_command(ep["benchmark_command"]))
            command_lines.append(
                f"# {name}[{ep['index']}] {ep['role']}: pass-attribution timing run (NEEDS-NATIVE-RUN)"
            )
            command_lines.append(_join_command(ep["pass_timing_command"]))
            command_lines.append("")
    (out / "commands.txt").write_text("\n".join(command_lines), encoding="utf-8")
    plan_path = out / "reference-workloads-plan.json"
    plan_path.write_text(json.dumps(plan, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return plan_path


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--manifest",
        type=Path,
        default=DEFAULT_MANIFEST,
        help="Path to reference-workloads.v1.json",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=REPO_ROOT,
        help="Repository root used for cross-file checks",
    )
    sub = parser.add_subparsers(dest="command")

    val = sub.add_parser("validate", help="Validate the reference workloads manifest")
    val.add_argument(
        "--expected-digest",
        default=PINNED_DIGEST,
        help="Expected canonical SHA-256 digest (pass '' to skip digest check)",
    )

    sub.add_parser("digest", help="Print the canonical UTF-8 SHA-256 digest")

    plan_cmd = sub.add_parser("plan", help="Emit reproducible headless capture recipes")
    plan_cmd.add_argument("--client", required=True, help="Path to luminumbra_client_app executable")
    plan_cmd.add_argument("--out", required=True, type=Path, help="Output directory for generated files")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    cmd = args.command or "validate"
    try:
        data = load_reference_workloads(args.manifest, repo_root=args.repo_root)
        digest = recipe_digest(data)
        if cmd == "digest":
            print(digest)
            return 0
        if cmd == "validate":
            expected = getattr(args, "expected_digest", PINNED_DIGEST)
            if expected and digest != expected:
                raise ReferenceWorkloadError(
                    f"manifest digest mismatch: computed {digest}, expected {expected}"
                )
            print(json.dumps({
                "schema": SCHEMA,
                "status": "valid",
                "digest": digest,
                "workloads": list(CANONICAL_WORKLOADS),
            }, sort_keys=True))
            return 0
        if cmd == "plan":
            plan = build_capture_plan(
                data,
                client=args.client,
                out_dir=args.out,
                runtime_root=args.repo_root,
            )
            plan_path = emit_capture_plan(plan, args.out)
            print(f"wrote headless reference workload plan to {plan_path}")
            return 0
        raise ReferenceWorkloadError(f"unknown command {cmd!r}")
    except ReferenceWorkloadError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
