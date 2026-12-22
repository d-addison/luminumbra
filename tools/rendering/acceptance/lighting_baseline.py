#!/usr/bin/env python3
"""Lighting visual baseline suite, detectors, and reviewed baseline-update workflow.

Implements the v0.9.0 lighting visual baseline contract (issues #2459, #2252):
  - Machine-readable 10-scene suite validation (luminumbra.lighting_visual_baseline.v1)
  - Capture plan emission for hidden-window software-GL (llvmpipe) and native runs
  - Per-scene perceptual diff gating via tools/flip_diff.py
  - Tint-regression detector asserting a luminance-decoupled colour-delta bound
    outside explicitly approved scenes (flag: TINT_REGRESSION)
  - Night-readability metric asserting luminance and authored-emission floors at
    moonless night (flag: NIGHT_READABILITY_FLOOR)
  - Reviewed baseline-update workflow refusing silent overwrites or unreadable
    night captures

Usage:
  python3 tools/rendering/acceptance/lighting_baseline.py validate [--manifest PATH]
  python3 tools/rendering/acceptance/lighting_baseline.py emit-plan --out DIR [--profile software_gl|native]
  python3 tools/rendering/acceptance/lighting_baseline.py evaluate --candidates DIR --baselines DIR
          [--profile software_gl|native] [--backend auto|flip|ssim|luma|stdlib]
          [--approved-tint-scenes s1,s2] [--heatmaps DIR] [--json OUT] [--markdown OUT]
  python3 tools/rendering/acceptance/lighting_baseline.py update-baseline --candidates DIR --baselines DIR
          --profile software_gl|native --approved-by REVIEWER [--scenes s1,s2] [--force] [--diff]
          [--out-manifest PATH]

Exit codes: 0 = pass / completed, 1 = gate failure or update refusal, 2 = invalid manifest / I/O error.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
import re
import shlex
import sys
from pathlib import Path
from typing import Any

try:
    import numpy as _np
except Exception:  # pragma: no cover - stdlib fallback exercised directly in tests
    _np = None

TOOLS_DIR = Path(__file__).resolve().parents[2]
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
import flip_diff  # noqa: E402


SCHEMA = "luminumbra.lighting_visual_baseline.v1"
REPORT_SCHEMA = "luminumbra.lighting_baseline_report.v1"
CAPTURE_PLAN_SCHEMA = "luminumbra.lighting_capture_plan.v1"
DEFAULT_MANIFEST = Path(__file__).resolve().with_name("lighting_baseline_scenes.json")
REPO_ROOT = Path(__file__).resolve().parents[3]
PRESETS_DIR = REPO_ROOT / "worlds" / "atlas" / "presets"

REQUIRED_SCENE_IDS = (
    "dawn",
    "noon",
    "dusk",
    "night",
    "overcast_storm",
    "cave_mouth",
    "forest_canopy",
    "water_edge",
    "snow",
    "interior_lamp",
)
LIGHTING_REGIMES = (
    "daylight",
    "twilight",
    "moonless_night",
    "storm_overcast",
    "cave_transition",
    "canopy_shade",
    "water_reflection",
    "snow_albedo",
    "interior_emissive",
)
WEATHER_TYPES = ("none", "rain", "snow", "fog", "storm")
BACKENDS = ("flip", "ssim", "luma", "stdlib")
PREFERRED_BACKENDS = ("auto", *BACKENDS)
CAPTURE_PROFILES = ("software_gl", "native")
APPROVAL_STATES = ("pending_capture", "candidate", "approved")
SCENE_ID_RE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
PRESET_RE = re.compile(r"^[a-z][a-z0-9_]*$")
MILESTONE_RE = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")
REF_FILE_RE = re.compile(r"^[a-z][a-z0-9_]*\.(?:ppm|png)$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
IMPLIED_SEED = 424242
CLIENT_BINARY = "luminumbra_client_app" + (".exe" if os.name == "nt" else "")

TINT_REGRESSION_FLAG = "TINT_REGRESSION"
NIGHT_READABILITY_FLAG = "NIGHT_READABILITY_FLOOR"
PERCEPTUAL_DIFF_FLAG = "PERCEPTUAL_DIFF_EXCEEDED"
BASELINE_HASH_FLAG = "BASELINE_HASH_MISMATCH"
MISSING_CAPTURE_FLAG = "MISSING_CAPTURE"

DEFAULT_TINT_BOUNDS = {
    "min_sample_luma": 16.0,
    "max_global_tint_delta": 4.0,
    "max_mean_chroma_delta": 5.0,
    "max_p95_chroma_delta": 12.0,
}
DEFAULT_NIGHT_READABILITY_BOUNDS = {
    "moonless_max_moon_illumination": 0.05,
    "crushed_black_luma": 6.0,
    "min_mean_luma": 12.0,
    "min_p90_luma": 24.0,
    "min_emissive_peak_luma": 60.0,
    "min_emissive_pixel_fraction": 0.002,
    "max_crushed_black_fraction": 0.65,
}

EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_INVALID = 2


class BaselineError(ValueError):
    """Manifest, threshold, capture, or workflow contract violation."""


def _no_duplicate_pairs(items: list[tuple[str, Any]]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for key, value in items:
        if key in out:
            raise BaselineError(f"duplicate JSON key: {key!r}")
        out[key] = value
    return out


def _reject_json_constant(token: str) -> Any:
    raise BaselineError(f"non-finite JSON constant not allowed: {token!r}")


def load_json_strict(path: Path) -> dict[str, Any]:
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as error:
        raise BaselineError(f"cannot read {path}: {error}") from error
    try:
        parsed = json.loads(
            text,
            object_pairs_hook=_no_duplicate_pairs,
            parse_constant=_reject_json_constant,
        )
    except BaselineError:
        raise
    except (ValueError, UnicodeError) as error:
        raise BaselineError(f"malformed JSON in {path}: {error}") from error
    if not isinstance(parsed, dict):
        raise BaselineError(f"{path}: top-level JSON value must be an object")
    return parsed


def _require_keys(obj: Any, expected: set[str], label: str) -> dict[str, Any]:
    if not isinstance(obj, dict):
        raise BaselineError(f"{label}: expected JSON object")
    missing = expected - set(obj)
    extra = set(obj) - expected
    if missing:
        raise BaselineError(f"{label}: missing required keys {sorted(missing)}")
    if extra:
        raise BaselineError(f"{label}: unexpected keys {sorted(extra)}")
    return obj


def _require_bool(value: Any, label: str) -> bool:
    if type(value) is not bool:
        raise BaselineError(f"{label}: must be boolean, got {value!r}")
    return value


def _require_int(value: Any, label: str, low: int | None = None, high: int | None = None) -> int:
    if type(value) is not int:
        raise BaselineError(f"{label}: must be integer, got {value!r}")
    if low is not None and value < low:
        raise BaselineError(f"{label}: {value} below {low}")
    if high is not None and value > high:
        raise BaselineError(f"{label}: {value} above {high}")
    return value


def _require_number(
    value: Any,
    label: str,
    low: float | None = None,
    high: float | None = None,
    *,
    low_open: bool = False,
    high_open: bool = False,
) -> float:
    if type(value) is bool or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise BaselineError(f"{label}: must be a finite number, got {value!r}")
    num = float(value)
    if low is not None and (num <= low if low_open else num < low):
        raise BaselineError(f"{label}: {num} below allowed range")
    if high is not None and (num >= high if high_open else num > high):
        raise BaselineError(f"{label}: {num} above allowed range")
    return num


def _require_nonempty_str(value: Any, label: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise BaselineError(f"{label}: must be a non-empty string")
    return value


def _validate_backend_thresholds(raw: Any, label: str) -> None:
    obj = _require_keys(raw, set(BACKENDS), label)
    for backend in BACKENDS:
        _require_number(obj[backend], f"{label}.{backend}", 0.0, 0.25, low_open=True)


def _validate_capture_profile(raw: Any, name: str) -> None:
    label = f"capture_profiles.{name}"
    obj = _require_keys(raw, {"resolution", "arguments", "environment", "requires_xvfb"}, label)
    res = obj["resolution"]
    if not isinstance(res, list) or len(res) != 2:
        raise BaselineError(f"{label}.resolution: must be [width, height]")
    _require_int(res[0], f"{label}.resolution[0]", 64, 7680)
    _require_int(res[1], f"{label}.resolution[1]", 64, 7680)
    args = obj["arguments"]
    if not isinstance(args, list) or not all(isinstance(a, str) and a for a in args):
        raise BaselineError(f"{label}.arguments: must be a list of non-empty strings")
    if "--hidden-window" not in args:
        raise BaselineError(f"{label}.arguments: must include '--hidden-window'")
    if "--no-audio" not in args:
        raise BaselineError(f"{label}.arguments: must include '--no-audio'")
    if "--scene-config" not in args:
        raise BaselineError(f"{label}.arguments: must include '--scene-config'")
    env = obj["environment"]
    if not isinstance(env, dict) or not all(
        isinstance(k, str) and k and isinstance(v, str) for k, v in env.items()
    ):
        raise BaselineError(f"{label}.environment: must map non-empty strings to strings")
    requires_xvfb = _require_bool(obj["requires_xvfb"], f"{label}.requires_xvfb")
    if name == "software_gl":
        if not requires_xvfb:
            raise BaselineError(f"{label}.requires_xvfb: must be true for software_gl")
        if env.get("LIBGL_ALWAYS_SOFTWARE") != "1" or env.get("GALLIUM_DRIVER") != "llvmpipe":
            raise BaselineError(
                f"{label}.environment: must pin LIBGL_ALWAYS_SOFTWARE=1 and GALLIUM_DRIVER=llvmpipe"
            )


def _validate_scene(
    raw: Any,
    moonless_max_moon: float,
    crushed_black_luma: float,
    presets_dir: Path | None,
) -> str:
    obj = _require_keys(
        raw,
        {
            "id",
            "description",
            "world_preset",
            "lighting_regime",
            "authored_emission",
            "scene",
            "perceptual_diff",
            "tint_guard",
            "night_readability",
            "baseline",
        },
        "scene",
    )
    sid = obj["id"]
    if not isinstance(sid, str) or not SCENE_ID_RE.match(sid):
        raise BaselineError(f"scene.id: invalid scene identifier {sid!r}")
    label = f"scene {sid}"
    _require_nonempty_str(obj["description"], f"{label}.description")
    preset = obj["world_preset"]
    if not isinstance(preset, str) or not PRESET_RE.match(preset):
        raise BaselineError(f"{label}.world_preset: invalid preset {preset!r}")
    if presets_dir is not None and not (presets_dir / f"{preset}.json").is_file():
        raise BaselineError(f"{label}.world_preset: unknown preset {preset!r} in {presets_dir}")
    if obj["lighting_regime"] not in LIGHTING_REGIMES:
        raise BaselineError(f"{label}.lighting_regime: unknown regime {obj['lighting_regime']!r}")
    authored_emission = _require_bool(obj["authored_emission"], f"{label}.authored_emission")

    body = _require_keys(obj["scene"], {"camera", "time_of_day", "moon", "weather", "clouds"}, f"{label}.scene")
    camera = _require_keys(body["camera"], {"pos", "yaw", "pitch", "fov"}, f"{label}.scene.camera")
    pos = camera["pos"]
    if not isinstance(pos, list) or len(pos) != 3:
        raise BaselineError(f"{label}.scene.camera.pos: must be [x, y, z]")
    for axis, coord in zip("xyz", pos):
        _require_number(coord, f"{label}.scene.camera.pos.{axis}")
    _require_number(camera["yaw"], f"{label}.scene.camera.yaw")
    _require_number(camera["pitch"], f"{label}.scene.camera.pitch", -90.0, 90.0)
    _require_number(camera["fov"], f"{label}.scene.camera.fov", 0.0, 180.0, low_open=True, high_open=True)
    _require_number(body["time_of_day"], f"{label}.scene.time_of_day", 0.0, 1.0, high_open=True)
    moon = _require_number(body["moon"], f"{label}.scene.moon", 0.0, 1.0)

    weather = _require_keys(body["weather"], {"type", "intensity"}, f"{label}.scene.weather")
    if weather["type"] not in WEATHER_TYPES:
        raise BaselineError(f"{label}.scene.weather.type: invalid weather {weather['type']!r}")
    _require_number(weather["intensity"], f"{label}.scene.weather.intensity", 0.0, 1.0)

    clouds = _require_keys(
        body["clouds"],
        {"coverage", "biome_variation", "plane_height", "shadow", "shadow_strength"},
        f"{label}.scene.clouds",
    )
    _require_number(clouds["coverage"], f"{label}.scene.clouds.coverage", 0.0, 1.0)
    _require_number(clouds["biome_variation"], f"{label}.scene.clouds.biome_variation", 0.0, 1.0)
    _require_number(clouds["plane_height"], f"{label}.scene.clouds.plane_height", 0.0, None, low_open=True)
    _require_bool(clouds["shadow"], f"{label}.scene.clouds.shadow")
    _require_number(clouds["shadow_strength"], f"{label}.scene.clouds.shadow_strength", 0.0, 1.0)

    pdiff = _require_keys(obj["perceptual_diff"], {"preferred_backend", "native", "software_gl"}, f"{label}.perceptual_diff")
    if pdiff["preferred_backend"] not in PREFERRED_BACKENDS:
        raise BaselineError(f"{label}.perceptual_diff.preferred_backend: invalid backend")
    _validate_backend_thresholds(pdiff["native"], f"{label}.perceptual_diff.native")
    _validate_backend_thresholds(pdiff["software_gl"], f"{label}.perceptual_diff.software_gl")

    tint = _require_keys(
        obj["tint_guard"],
        {"enabled", "max_global_tint_delta", "max_mean_chroma_delta", "max_p95_chroma_delta"},
        f"{label}.tint_guard",
    )
    _require_bool(tint["enabled"], f"{label}.tint_guard.enabled")
    g_delta = _require_number(tint["max_global_tint_delta"], f"{label}.tint_guard.max_global_tint_delta", 0.0, 64.0, low_open=True)
    m_delta = _require_number(tint["max_mean_chroma_delta"], f"{label}.tint_guard.max_mean_chroma_delta", 0.0, 64.0, low_open=True)
    p95_delta = _require_number(tint["max_p95_chroma_delta"], f"{label}.tint_guard.max_p95_chroma_delta", 0.0, 128.0, low_open=True)
    if p95_delta < m_delta:
        raise BaselineError(f"{label}.tint_guard: max_p95_chroma_delta must be >= max_mean_chroma_delta")
    if m_delta < g_delta:
        raise BaselineError(f"{label}.tint_guard: max_mean_chroma_delta must be >= max_global_tint_delta")

    nr = obj["night_readability"]
    if not isinstance(nr, dict) or "enabled" not in nr:
        raise BaselineError(f"{label}.night_readability: must be an object with 'enabled'")
    nr_enabled = _require_bool(nr["enabled"], f"{label}.night_readability.enabled")
    if not nr_enabled:
        _require_keys(nr, {"enabled"}, f"{label}.night_readability")
    else:
        _require_keys(
            nr,
            {
                "enabled",
                "min_mean_luma",
                "min_p90_luma",
                "min_emissive_peak_luma",
                "min_emissive_pixel_fraction",
                "max_crushed_black_fraction",
            },
            f"{label}.night_readability",
        )
        if not authored_emission:
            raise BaselineError(f"{label}.night_readability: enabled requires authored_emission=true")
        if moon > moonless_max_moon:
            raise BaselineError(
                f"{label}.night_readability: enabled requires moon <= {moonless_max_moon} (got {moon})"
            )
        min_mean = _require_number(nr["min_mean_luma"], f"{label}.night_readability.min_mean_luma", 0.0, 128.0, low_open=True)
        min_p90 = _require_number(nr["min_p90_luma"], f"{label}.night_readability.min_p90_luma", 0.0, 255.0, low_open=True)
        min_peak = _require_number(nr["min_emissive_peak_luma"], f"{label}.night_readability.min_emissive_peak_luma", 0.0, 255.0, low_open=True)
        _require_number(nr["min_emissive_pixel_fraction"], f"{label}.night_readability.min_emissive_pixel_fraction", 0.0, 0.5, low_open=True)
        _require_number(nr["max_crushed_black_fraction"], f"{label}.night_readability.max_crushed_black_fraction", 0.0, 1.0, high_open=True)
        if min_mean <= crushed_black_luma:
            raise BaselineError(
                f"{label}.night_readability: min_mean_luma ({min_mean}) must exceed crushed_black_luma ({crushed_black_luma})"
            )
        if min_p90 < min_mean:
            raise BaselineError(f"{label}.night_readability: min_p90_luma must be >= min_mean_luma")
        if min_peak < min_p90:
            raise BaselineError(f"{label}.night_readability: min_emissive_peak_luma must be >= min_p90_luma")

    baseline = _require_keys(
        obj["baseline"],
        {"approval_status", "reference_file", "reference_sha256", "approved_by", "approved_profile"},
        f"{label}.baseline",
    )
    status = baseline["approval_status"]
    if status not in APPROVAL_STATES:
        raise BaselineError(f"{label}.baseline.approval_status: invalid state {status!r}")
    ref_file = baseline["reference_file"]
    if not isinstance(ref_file, str) or not REF_FILE_RE.match(ref_file):
        raise BaselineError(f"{label}.baseline.reference_file: invalid filename {ref_file!r}")
    ref_sha = baseline["reference_sha256"]
    approved_by = baseline["approved_by"]
    approved_profile = baseline["approved_profile"]
    if ref_sha is not None and (not isinstance(ref_sha, str) or not SHA256_RE.match(ref_sha)):
        raise BaselineError(f"{label}.baseline.reference_sha256: must be null or 64-hex SHA-256")
    if approved_by is not None and (not isinstance(approved_by, str) or not approved_by.strip()):
        raise BaselineError(f"{label}.baseline.approved_by: must be null or non-empty string")
    if approved_profile is not None and approved_profile not in CAPTURE_PROFILES:
        raise BaselineError(f"{label}.baseline.approved_profile: must be null or one of {CAPTURE_PROFILES}")
    if status == "approved":
        if ref_sha is None or approved_by is None or approved_profile is None:
            raise BaselineError(
                f"{label}.baseline: approval_status='approved' requires reference_sha256, approved_by, and approved_profile"
            )
    elif status == "pending_capture":
        if ref_sha is not None or approved_by is not None or approved_profile is not None:
            raise BaselineError(
                f"{label}.baseline: approval_status='pending_capture' must have null provenance fields"
            )
    return sid


def validate_manifest(data: Any, *, presets_dir: Path | None = PRESETS_DIR) -> dict[str, Any]:
    """Validate a luminumbra.lighting_visual_baseline.v1 manifest strictly."""
    root = _require_keys(
        data,
        {
            "schema",
            "milestone",
            "issue_refs",
            "title",
            "world",
            "capture_profiles",
            "baseline_update_workflow",
            "detectors",
            "scenes",
        },
        "manifest",
    )
    if root["schema"] != SCHEMA:
        raise BaselineError(f"manifest.schema: must be {SCHEMA!r}")
    if not isinstance(root["milestone"], str) or not MILESTONE_RE.match(root["milestone"]):
        raise BaselineError(f"manifest.milestone: invalid milestone {root['milestone']!r}")
    refs = root["issue_refs"]
    if not isinstance(refs, list) or not refs or len(set(refs)) != len(refs):
        raise BaselineError("manifest.issue_refs: must be a non-empty list of unique positive integers")
    for ref in refs:
        _require_int(ref, "manifest.issue_refs[]", 1)
    _require_nonempty_str(root["title"], "manifest.title")

    world = _require_keys(root["world"], {"default_preset", "world_seed_implied"}, "manifest.world")
    default_preset = world["default_preset"]
    if not isinstance(default_preset, str) or not PRESET_RE.match(default_preset):
        raise BaselineError(f"manifest.world.default_preset: invalid preset {default_preset!r}")
    if presets_dir is not None and not (presets_dir / f"{default_preset}.json").is_file():
        raise BaselineError(f"manifest.world.default_preset: unknown preset {default_preset!r}")
    if world["world_seed_implied"] != IMPLIED_SEED:
        raise BaselineError(f"manifest.world.world_seed_implied: must be {IMPLIED_SEED}")

    profiles = _require_keys(root["capture_profiles"], set(CAPTURE_PROFILES), "manifest.capture_profiles")
    for name in CAPTURE_PROFILES:
        _validate_capture_profile(profiles[name], name)

    wf = _require_keys(
        root["baseline_update_workflow"],
        {
            "tool",
            "golden_helper",
            "requires_explicit_approval",
            "requires_diff_review",
            "forbids_auto_rebless_on_fail",
            "approval_states",
            "per_backend_thresholds_required",
        },
        "manifest.baseline_update_workflow",
    )
    _require_nonempty_str(wf["tool"], "manifest.baseline_update_workflow.tool")
    _require_nonempty_str(wf["golden_helper"], "manifest.baseline_update_workflow.golden_helper")
    for flag_key in (
        "requires_explicit_approval",
        "requires_diff_review",
        "forbids_auto_rebless_on_fail",
        "per_backend_thresholds_required",
    ):
        if _require_bool(wf[flag_key], f"manifest.baseline_update_workflow.{flag_key}") is not True:
            raise BaselineError(f"manifest.baseline_update_workflow.{flag_key}: must be true")
    if wf["approval_states"] != list(APPROVAL_STATES):
        raise BaselineError(f"manifest.baseline_update_workflow.approval_states: must equal {list(APPROVAL_STATES)}")

    detectors = _require_keys(root["detectors"], {"tint_regression", "night_readability"}, "manifest.detectors")
    tr = _require_keys(
        detectors["tint_regression"],
        {
            "flag",
            "min_sample_luma",
            "default_max_global_tint_delta",
            "default_max_mean_chroma_delta",
            "default_max_p95_chroma_delta",
        },
        "manifest.detectors.tint_regression",
    )
    if tr["flag"] != TINT_REGRESSION_FLAG:
        raise BaselineError(f"manifest.detectors.tint_regression.flag: must be {TINT_REGRESSION_FLAG!r}")
    _require_number(tr["min_sample_luma"], "manifest.detectors.tint_regression.min_sample_luma", 0.0, 128.0)
    dg = _require_number(tr["default_max_global_tint_delta"], "manifest.detectors.tint_regression.default_max_global_tint_delta", 0.0, 64.0, low_open=True)
    dm = _require_number(tr["default_max_mean_chroma_delta"], "manifest.detectors.tint_regression.default_max_mean_chroma_delta", 0.0, 64.0, low_open=True)
    dp = _require_number(tr["default_max_p95_chroma_delta"], "manifest.detectors.tint_regression.default_max_p95_chroma_delta", 0.0, 128.0, low_open=True)
    if dp < dm or dm < dg:
        raise BaselineError("manifest.detectors.tint_regression: default bounds must satisfy global <= mean <= p95")

    nr = _require_keys(
        detectors["night_readability"],
        {
            "flag",
            "moonless_max_moon_illumination",
            "crushed_black_luma",
            "default_min_mean_luma",
            "default_min_p90_luma",
            "default_min_emissive_peak_luma",
            "default_min_emissive_pixel_fraction",
            "default_max_crushed_black_fraction",
        },
        "manifest.detectors.night_readability",
    )
    if nr["flag"] != NIGHT_READABILITY_FLAG:
        raise BaselineError(f"manifest.detectors.night_readability.flag: must be {NIGHT_READABILITY_FLAG!r}")
    moonless_max = _require_number(nr["moonless_max_moon_illumination"], "manifest.detectors.night_readability.moonless_max_moon_illumination", 0.0, 0.1)
    crushed_luma = _require_number(nr["crushed_black_luma"], "manifest.detectors.night_readability.crushed_black_luma", 0.0, 32.0)
    d_mean = _require_number(nr["default_min_mean_luma"], "manifest.detectors.night_readability.default_min_mean_luma", 0.0, 128.0, low_open=True)
    d_p90 = _require_number(nr["default_min_p90_luma"], "manifest.detectors.night_readability.default_min_p90_luma", 0.0, 255.0, low_open=True)
    d_peak = _require_number(nr["default_min_emissive_peak_luma"], "manifest.detectors.night_readability.default_min_emissive_peak_luma", 0.0, 255.0, low_open=True)
    _require_number(nr["default_min_emissive_pixel_fraction"], "manifest.detectors.night_readability.default_min_emissive_pixel_fraction", 0.0, 0.5, low_open=True)
    _require_number(nr["default_max_crushed_black_fraction"], "manifest.detectors.night_readability.default_max_crushed_black_fraction", 0.0, 1.0, high_open=True)
    if d_mean <= crushed_luma or d_p90 < d_mean or d_peak < d_p90:
        raise BaselineError("manifest.detectors.night_readability: defaults must satisfy crushed < mean <= p90 <= peak")

    scenes = root["scenes"]
    if not isinstance(scenes, list) or len(scenes) < len(REQUIRED_SCENE_IDS):
        raise BaselineError(f"manifest.scenes: must contain at least {len(REQUIRED_SCENE_IDS)} scenes")
    seen_ids: set[str] = set()
    seen_refs: set[str] = set()
    night_enabled_count = 0
    for scene in scenes:
        sid = _validate_scene(scene, moonless_max, crushed_luma, presets_dir)
        if sid in seen_ids:
            raise BaselineError(f"manifest.scenes: duplicate scene id {sid!r}")
        seen_ids.add(sid)
        ref_file = scene["baseline"]["reference_file"]
        if ref_file in seen_refs:
            raise BaselineError(f"manifest.scenes: duplicate reference_file {ref_file!r}")
        seen_refs.add(ref_file)
        if scene["night_readability"]["enabled"]:
            night_enabled_count += 1
    missing_required = [sid for sid in REQUIRED_SCENE_IDS if sid not in seen_ids]
    if missing_required:
        raise BaselineError(f"manifest.scenes: missing required baseline scenes {missing_required}")
    if night_enabled_count == 0:
        raise BaselineError("manifest.scenes: at least one scene must enable night_readability")
    return root


# ---------------------------------------------------------------------------
# Deterministic pixel detectors (numpy fast path + exact pure-stdlib fallback)
# ---------------------------------------------------------------------------
def _percentile_sorted(values: list[float], pct: float) -> float:
    n = len(values)
    if n == 0:
        raise BaselineError("cannot compute percentile of empty sample")
    if n == 1:
        return float(values[0])
    pos = (pct / 100.0) * (n - 1)
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    frac = pos - lo
    return float(values[lo] * (1.0 - frac) + values[hi] * frac)


def _load_rgb_image(path: Path) -> Any:
    w, h, raw = flip_diff.load_rgb(str(path))
    if w <= 0 or h <= 0:
        raise BaselineError(f"{path}: invalid image dimensions {w}x{h}")
    if _np is not None:
        return _np.frombuffer(raw, dtype=_np.uint8).astype(_np.float64).reshape(h, w, 3)
    return (w, h, raw)


def _as_rgb_float_rows(image: Any, label: str) -> tuple[int, int, list[tuple[float, float, float]]]:
    """Normalize (w, h, bytes), numpy ndarray, or nested sequence to flat RGB floats in [0, 255]."""
    if isinstance(image, tuple) and len(image) == 3 and isinstance(image[2], (bytes, bytearray)):
        w, h, raw = image
        if w <= 0 or h <= 0 or len(raw) != w * h * 3:
            raise BaselineError(f"{label}: invalid RGB byte buffer")
        pixels = [
            (float(raw[i]), float(raw[i + 1]), float(raw[i + 2]))
            for i in range(0, len(raw), 3)
        ]
        return w, h, pixels
    if _np is not None and isinstance(image, _np.ndarray):
        if image.ndim != 3 or image.shape[2] != 3 or image.shape[0] <= 0 or image.shape[1] <= 0:
            raise BaselineError(f"{label}: expected nonempty HxWx3 RGB array")
        arr = image.astype(_np.float64, copy=False)
        if not bool(_np.isfinite(arr).all()):
            raise BaselineError(f"{label}: non-finite RGB samples")
        if float(arr.min()) < -1e-6 or float(arr.max()) > 255.0 + 1e-6:
            raise BaselineError(f"{label}: RGB samples outside [0, 255]")
        h, w = int(arr.shape[0]), int(arr.shape[1])
        flat = arr.reshape(-1, 3)
        return w, h, [(float(p[0]), float(p[1]), float(p[2])) for p in flat]
    # Generic nested HxWx3 sequence fallback
    try:
        h = len(image)
        w = len(image[0]) if h else 0
    except TypeError as error:
        raise BaselineError(f"{label}: unsupported RGB image container") from error
    if h <= 0 or w <= 0:
        raise BaselineError(f"{label}: empty RGB image")
    pixels = []
    for row in image:
        if len(row) != w:
            raise BaselineError(f"{label}: ragged image row")
        for px in row:
            if len(px) != 3:
                raise BaselineError(f"{label}: pixel must have 3 channels")
            r, g, b = float(px[0]), float(px[1]), float(px[2])
            if not (math.isfinite(r) and math.isfinite(g) and math.isfinite(b)):
                raise BaselineError(f"{label}: non-finite RGB pixel")
            if min(r, g, b) < -1e-6 or max(r, g, b) > 255.0 + 1e-6:
                raise BaselineError(f"{label}: RGB pixel outside [0, 255]")
            pixels.append((r, g, b))
    return w, h, pixels


def _as_numpy_rgb(image: Any, label: str) -> Any:
    if isinstance(image, tuple) and len(image) == 3 and isinstance(image[2], (bytes, bytearray)):
        w, h, raw = image
        if w <= 0 or h <= 0 or len(raw) != w * h * 3:
            raise BaselineError(f"{label}: invalid RGB byte buffer")
        return _np.frombuffer(raw, dtype=_np.uint8).astype(_np.float64).reshape(h, w, 3)
    arr = _np.asarray(image, dtype=_np.float64)
    if arr.ndim != 3 or arr.shape[2] != 3 or arr.shape[0] <= 0 or arr.shape[1] <= 0:
        raise BaselineError(f"{label}: expected nonempty HxWx3 RGB array")
    if not bool(_np.isfinite(arr).all()):
        raise BaselineError(f"{label}: non-finite RGB samples")
    if float(arr.min()) < -1e-6 or float(arr.max()) > 255.0 + 1e-6:
        raise BaselineError(f"{label}: RGB samples outside [0, 255]")
    return arr


def _tint_metrics_numpy(candidate: Any, baseline: Any, min_sample_luma: float) -> dict[str, Any]:
    cand = _as_numpy_rgb(candidate, "candidate")
    base = _as_numpy_rgb(baseline, "baseline")
    if cand.shape != base.shape:
        raise BaselineError(
            f"tint detector dimension mismatch: candidate {cand.shape[1]}x{cand.shape[0]} "
            f"vs baseline {base.shape[1]}x{base.shape[0]}"
        )
    l_cand = 0.2126 * cand[..., 0] + 0.7152 * cand[..., 1] + 0.0722 * cand[..., 2]
    l_base = 0.2126 * base[..., 0] + 0.7152 * base[..., 1] + 0.0722 * base[..., 2]
    c_cand = cand - l_cand[..., None]
    c_base = base - l_base[..., None]
    dc = c_cand - c_base

    lit_mask = l_base >= min_sample_luma
    lit_count = int(lit_mask.sum())
    total = int(l_base.size)
    lit_fraction = lit_count / float(total)
    sample_dc = dc[lit_mask] if lit_count > 0 else dc.reshape(-1, 3)
    mean_dc = sample_dc.mean(axis=0)
    mags = _np.sqrt((sample_dc * sample_dc).sum(axis=1))
    return {
        "global_tint_delta": float(math.sqrt(float((mean_dc * mean_dc).sum()))),
        "mean_chroma_delta": float(mags.mean()),
        "p95_chroma_delta": float(_np.percentile(mags, 95.0)),
        "max_channel_shift": float(_np.abs(mean_dc).max()),
        "mean_delta_chroma_rgb": [float(mean_dc[0]), float(mean_dc[1]), float(mean_dc[2])],
        "lit_pixel_fraction": float(lit_fraction),
        "sampled_pixels": int(sample_dc.shape[0]),
    }


def _tint_metrics_stdlib(candidate: Any, baseline: Any, min_sample_luma: float) -> dict[str, Any]:
    cw, ch, cpix = _as_rgb_float_rows(candidate, "candidate")
    bw, bh, bpix = _as_rgb_float_rows(baseline, "baseline")
    if (cw, ch) != (bw, bh):
        raise BaselineError(
            f"tint detector dimension mismatch: candidate {cw}x{ch} vs baseline {bw}x{bh}"
        )
    lit_dcs: list[tuple[float, float, float]] = []
    all_dcs: list[tuple[float, float, float]] = []
    for (cr, cg, cb), (br, bg, bb) in zip(cpix, bpix):
        lc = 0.2126 * cr + 0.7152 * cg + 0.0722 * cb
        lb = 0.2126 * br + 0.7152 * bg + 0.0722 * bb
        dc = ((cr - lc) - (br - lb), (cg - lc) - (bg - lb), (cb - lc) - (bb - lb))
        all_dcs.append(dc)
        if lb >= min_sample_luma:
            lit_dcs.append(dc)
    total = len(all_dcs)
    lit_fraction = len(lit_dcs) / float(total)
    sample = lit_dcs if lit_dcs else all_dcs
    n = float(len(sample))
    mr = math.fsum(d[0] for d in sample) / n
    mg = math.fsum(d[1] for d in sample) / n
    mb = math.fsum(d[2] for d in sample) / n
    mags = sorted(math.sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) for d in sample)
    return {
        "global_tint_delta": float(math.sqrt(mr * mr + mg * mg + mb * mb)),
        "mean_chroma_delta": float(math.fsum(mags) / n),
        "p95_chroma_delta": _percentile_sorted(mags, 95.0),
        "max_channel_shift": float(max(abs(mr), abs(mg), abs(mb))),
        "mean_delta_chroma_rgb": [float(mr), float(mg), float(mb)],
        "lit_pixel_fraction": float(lit_fraction),
        "sampled_pixels": len(sample),
    }


def detect_tint_regression(
    candidate: Any,
    baseline: Any,
    *,
    max_global_tint_delta: float = DEFAULT_TINT_BOUNDS["max_global_tint_delta"],
    max_mean_chroma_delta: float = DEFAULT_TINT_BOUNDS["max_mean_chroma_delta"],
    max_p95_chroma_delta: float = DEFAULT_TINT_BOUNDS["max_p95_chroma_delta"],
    min_sample_luma: float = DEFAULT_TINT_BOUNDS["min_sample_luma"],
    enabled: bool = True,
    approved: bool = False,
    force_stdlib: bool = False,
) -> dict[str, Any]:
    """Assert luminance-decoupled colour-delta bounds outside approved scenes."""
    max_global = _require_number(max_global_tint_delta, "max_global_tint_delta", 0.0, 64.0, low_open=True)
    max_mean = _require_number(max_mean_chroma_delta, "max_mean_chroma_delta", 0.0, 64.0, low_open=True)
    max_p95 = _require_number(max_p95_chroma_delta, "max_p95_chroma_delta", 0.0, 128.0, low_open=True)
    min_luma = _require_number(min_sample_luma, "min_sample_luma", 0.0, 128.0)

    if _np is not None and not force_stdlib:
        metrics = _tint_metrics_numpy(candidate, baseline, min_luma)
    else:
        metrics = _tint_metrics_stdlib(candidate, baseline, min_luma)

    bounds = {
        "max_global_tint_delta": max_global,
        "max_mean_chroma_delta": max_mean,
        "max_p95_chroma_delta": max_p95,
        "min_sample_luma": min_luma,
    }
    failed_checks: list[str] = []
    if metrics["global_tint_delta"] > max_global:
        failed_checks.append("global_tint_delta_exceeded")
    if metrics["mean_chroma_delta"] > max_mean:
        failed_checks.append("mean_chroma_delta_exceeded")
    if metrics["p95_chroma_delta"] > max_p95:
        failed_checks.append("p95_chroma_delta_exceeded")

    if not enabled:
        return {
            "passed": True,
            "status": "disabled",
            "flag": None,
            "failed_checks": [],
            "metrics": metrics,
            "bounds": bounds,
        }
    if approved:
        return {
            "passed": True,
            "status": "exempt_approved_scene",
            "flag": None,
            "failed_checks": [],
            "metrics": metrics,
            "bounds": bounds,
        }
    passed = not failed_checks
    return {
        "passed": passed,
        "status": "pass" if passed else "fail",
        "flag": None if passed else TINT_REGRESSION_FLAG,
        "failed_checks": failed_checks,
        "metrics": metrics,
        "bounds": bounds,
    }


def _night_metrics_numpy(image: Any, min_emissive_peak_luma: float, crushed_black_luma: float) -> dict[str, Any]:
    arr = _as_numpy_rgb(image, "night_image")
    luma = (0.2126 * arr[..., 0] + 0.7152 * arr[..., 1] + 0.0722 * arr[..., 2]).reshape(-1)
    return {
        "mean_luma": float(luma.mean()),
        "p90_luma": float(_np.percentile(luma, 90.0)),
        "emissive_peak_luma": float(_np.percentile(luma, 99.5)),
        "emissive_pixel_fraction": float((luma >= min_emissive_peak_luma).mean()),
        "crushed_black_fraction": float((luma <= crushed_black_luma).mean()),
        "pixel_count": int(luma.size),
    }


def _night_metrics_stdlib(image: Any, min_emissive_peak_luma: float, crushed_black_luma: float) -> dict[str, Any]:
    _, _, pixels = _as_rgb_float_rows(image, "night_image")
    lumas = sorted(0.2126 * r + 0.7152 * g + 0.0722 * b for r, g, b in pixels)
    n = len(lumas)
    emissive = sum(1 for v in lumas if v >= min_emissive_peak_luma)
    crushed = sum(1 for v in lumas if v <= crushed_black_luma)
    return {
        "mean_luma": float(math.fsum(lumas) / float(n)),
        "p90_luma": _percentile_sorted(lumas, 90.0),
        "emissive_peak_luma": _percentile_sorted(lumas, 99.5),
        "emissive_pixel_fraction": float(emissive / float(n)),
        "crushed_black_fraction": float(crushed / float(n)),
        "pixel_count": n,
    }


def measure_night_readability(
    image: Any,
    *,
    min_mean_luma: float = DEFAULT_NIGHT_READABILITY_BOUNDS["min_mean_luma"],
    min_p90_luma: float = DEFAULT_NIGHT_READABILITY_BOUNDS["min_p90_luma"],
    min_emissive_peak_luma: float = DEFAULT_NIGHT_READABILITY_BOUNDS["min_emissive_peak_luma"],
    min_emissive_pixel_fraction: float = DEFAULT_NIGHT_READABILITY_BOUNDS["min_emissive_pixel_fraction"],
    max_crushed_black_fraction: float = DEFAULT_NIGHT_READABILITY_BOUNDS["max_crushed_black_fraction"],
    crushed_black_luma: float = DEFAULT_NIGHT_READABILITY_BOUNDS["crushed_black_luma"],
    force_stdlib: bool = False,
) -> dict[str, Any]:
    """Assert luminance and authored-emission readability floors at moonless night."""
    m_mean = _require_number(min_mean_luma, "min_mean_luma", 0.0, 128.0, low_open=True)
    m_p90 = _require_number(min_p90_luma, "min_p90_luma", 0.0, 255.0, low_open=True)
    m_peak = _require_number(min_emissive_peak_luma, "min_emissive_peak_luma", 0.0, 255.0, low_open=True)
    m_frac = _require_number(min_emissive_pixel_fraction, "min_emissive_pixel_fraction", 0.0, 0.5, low_open=True)
    max_crushed = _require_number(max_crushed_black_fraction, "max_crushed_black_fraction", 0.0, 1.0, high_open=True)
    crushed_cut = _require_number(crushed_black_luma, "crushed_black_luma", 0.0, 32.0)

    if _np is not None and not force_stdlib:
        metrics = _night_metrics_numpy(image, m_peak, crushed_cut)
    else:
        metrics = _night_metrics_stdlib(image, m_peak, crushed_cut)

    failed_checks: list[str] = []
    if metrics["mean_luma"] < m_mean:
        failed_checks.append("mean_luma_below_floor")
    if metrics["p90_luma"] < m_p90:
        failed_checks.append("p90_luma_below_floor")
    if metrics["emissive_peak_luma"] < m_peak:
        failed_checks.append("emissive_peak_below_floor")
    if metrics["emissive_pixel_fraction"] < m_frac:
        failed_checks.append("emissive_coverage_below_floor")
    if metrics["crushed_black_fraction"] > max_crushed:
        failed_checks.append("crushed_black_above_cap")

    passed = not failed_checks
    return {
        "passed": passed,
        "status": "pass" if passed else "fail",
        "flag": None if passed else NIGHT_READABILITY_FLAG,
        "failed_checks": failed_checks,
        "metrics": metrics,
        "bounds": {
            "min_mean_luma": m_mean,
            "min_p90_luma": m_p90,
            "min_emissive_peak_luma": m_peak,
            "min_emissive_pixel_fraction": m_frac,
            "max_crushed_black_fraction": max_crushed,
            "crushed_black_luma": crushed_cut,
        },
    }


# ---------------------------------------------------------------------------
# Capture plan emission (hidden-window software-GL and native)
# ---------------------------------------------------------------------------
def scene_config_document(scene: dict[str, Any], screenshot_path: str) -> dict[str, Any]:
    body = scene["scene"]
    return {
        "camera": {
            "pos": list(body["camera"]["pos"]),
            "yaw": body["camera"]["yaw"],
            "pitch": body["camera"]["pitch"],
            "fov": body["camera"]["fov"],
        },
        "time_of_day": body["time_of_day"],
        "moon": body["moon"],
        "weather": dict(body["weather"]),
        "clouds": dict(body["clouds"]),
        "screenshot": screenshot_path,
    }


def build_capture_command(
    manifest: dict[str, Any],
    scene: dict[str, Any],
    *,
    profile: str,
    scene_config_path: str,
    build_dir: str,
) -> tuple[dict[str, str], list[str]]:
    if profile not in CAPTURE_PROFILES:
        raise BaselineError(f"unknown capture profile {profile!r}")
    cfg = manifest["capture_profiles"][profile]
    binary = (Path(build_dir) / "bin" / CLIENT_BINARY).as_posix()
    argv = [binary]
    for token in cfg["arguments"]:
        if token == "{preset}":
            argv.append(scene["world_preset"])
        elif token == "{scene}":
            argv.append(scene_config_path)
        else:
            argv.append(token)
    if cfg["requires_xvfb"]:
        argv = ["xvfb-run", "-a", "-s", "-screen 0 1280x720x24", *argv]
    return dict(cfg["environment"]), argv


def _shell_line(env: dict[str, str], argv: list[str]) -> str:
    prefix = [f"{k}={shlex.quote(v)}" for k, v in sorted(env.items())]
    return " ".join([*prefix, *(shlex.quote(arg) for arg in argv)])


def emit_plan(
    manifest: dict[str, Any],
    out_dir: Path,
    *,
    profile: str = "software_gl",
    build_dir: str = "<build>",
) -> dict[str, Any]:
    if profile not in CAPTURE_PROFILES:
        raise BaselineError(f"unknown capture profile {profile!r}")
    out = Path(out_dir).resolve()
    out.mkdir(parents=True, exist_ok=True)
    entries: list[dict[str, Any]] = []
    command_lines: list[str] = []
    for scene in manifest["scenes"]:
        sid = scene["id"]
        scene_path = out / f"{sid}.scene.json"
        shot_path = out / scene["baseline"]["reference_file"]
        config = scene_config_document(scene, shot_path.as_posix())
        scene_path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
        env, argv = build_capture_command(
            manifest,
            scene,
            profile=profile,
            scene_config_path=scene_path.as_posix(),
            build_dir=build_dir,
        )
        command_lines.append(f"# lighting baseline scene: {sid} ({profile})")
        command_lines.append(_shell_line(env, argv))
        command_lines.append("")
        entries.append(
            {
                "id": sid,
                "world_preset": scene["world_preset"],
                "lighting_regime": scene["lighting_regime"],
                "authored_emission": scene["authored_emission"],
                "scene_config": scene_path.as_posix(),
                "screenshot": shot_path.as_posix(),
                "environment": env,
                "argv": argv,
            }
        )
    (out / "commands.txt").write_text("\n".join(command_lines), encoding="utf-8")
    plan = {
        "schema": CAPTURE_PLAN_SCHEMA,
        "source_schema": manifest["schema"],
        "profile": profile,
        "world_seed_implied": manifest["world"]["world_seed_implied"],
        "scene_count": len(entries),
        "scenes": entries,
    }
    (out / "capture_plan.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
    return plan


# ---------------------------------------------------------------------------
# Suite evaluation and reviewed baseline-update workflow
# ---------------------------------------------------------------------------
def file_sha256(path: Path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def _resolve_scene_image(directory: Path, reference_file: str) -> Path | None:
    direct = directory / reference_file
    if direct.is_file():
        return direct
    stem = Path(reference_file).stem
    for suffix in (".ppm", ".png"):
        alt = directory / f"{stem}{suffix}"
        if alt.is_file():
            return alt
    return None


def evaluate_suite(
    manifest: dict[str, Any],
    candidates_dir: Path,
    baselines_dir: Path,
    *,
    profile: str = "native",
    backend: str = "auto",
    approved_tint_scenes: set[str] | None = None,
    heatmaps_dir: Path | None = None,
) -> dict[str, Any]:
    if profile not in CAPTURE_PROFILES:
        raise BaselineError(f"unknown capture profile {profile!r}")
    if backend not in PREFERRED_BACKENDS:
        raise BaselineError(f"unknown diff backend {backend!r}")
    approved_set = set(approved_tint_scenes or ())
    known_ids = {scene["id"] for scene in manifest["scenes"]}
    unknown_approved = sorted(approved_set - known_ids)
    if unknown_approved:
        raise BaselineError(f"unknown scene(s) in approved_tint_scenes: {unknown_approved}")

    if heatmaps_dir is not None:
        Path(heatmaps_dir).mkdir(parents=True, exist_ok=True)

    tr_defaults = manifest["detectors"]["tint_regression"]
    nr_defaults = manifest["detectors"]["night_readability"]
    results: list[dict[str, Any]] = []
    all_flags: list[str] = []

    for scene in manifest["scenes"]:
        sid = scene["id"]
        ref_name = scene["baseline"]["reference_file"]
        cand_path = _resolve_scene_image(Path(candidates_dir), ref_name)
        base_path = _resolve_scene_image(Path(baselines_dir), ref_name)
        scene_flags: list[str] = []
        entry: dict[str, Any] = {
            "id": sid,
            "lighting_regime": scene["lighting_regime"],
            "candidate": str(cand_path) if cand_path else None,
            "baseline": str(base_path) if base_path else None,
            "approval_status": scene["baseline"]["approval_status"],
            "flags": scene_flags,
            "perceptual_diff": None,
            "tint_regression": None,
            "night_readability": None,
        }

        if cand_path is None or base_path is None:
            scene_flags.append(MISSING_CAPTURE_FLAG)
            entry["passed"] = False
            all_flags.extend(scene_flags)
            results.append(entry)
            continue

        expected_sha = scene["baseline"]["reference_sha256"]
        if expected_sha is not None:
            actual_sha = file_sha256(base_path)
            entry["baseline_sha256"] = actual_sha
            if actual_sha != expected_sha:
                scene_flags.append(BASELINE_HASH_FLAG)

        chosen_backend = (
            scene["perceptual_diff"]["preferred_backend"] if backend == "auto" else backend
        )
        heatmap_path = (
            str(Path(heatmaps_dir) / f"{sid}_heatmap.png") if heatmaps_dir is not None else None
        )
        diff_res = flip_diff.compare(
            str(cand_path),
            str(base_path),
            backend=chosen_backend,
            out_heatmap=heatmap_path,
        )
        used_backend = diff_res["backend"]
        diff_threshold = scene["perceptual_diff"][profile][used_backend]
        diff_passed = float(diff_res["score"]) <= float(diff_threshold)
        entry["perceptual_diff"] = {
            "backend": used_backend,
            "score": float(diff_res["score"]),
            "threshold": float(diff_threshold),
            "passed": diff_passed,
            "heatmap": heatmap_path,
        }
        if not diff_passed:
            scene_flags.append(PERCEPTUAL_DIFF_FLAG)

        cand_rgb = _load_rgb_image(cand_path)
        base_rgb = _load_rgb_image(base_path)
        tg = scene["tint_guard"]
        tint_res = detect_tint_regression(
            cand_rgb,
            base_rgb,
            max_global_tint_delta=tg["max_global_tint_delta"],
            max_mean_chroma_delta=tg["max_mean_chroma_delta"],
            max_p95_chroma_delta=tg["max_p95_chroma_delta"],
            min_sample_luma=tr_defaults["min_sample_luma"],
            enabled=tg["enabled"],
            approved=sid in approved_set,
        )
        entry["tint_regression"] = tint_res
        if tint_res["flag"]:
            scene_flags.append(tint_res["flag"])

        nr = scene["night_readability"]
        if nr["enabled"]:
            nr_res = measure_night_readability(
                cand_rgb,
                min_mean_luma=nr["min_mean_luma"],
                min_p90_luma=nr["min_p90_luma"],
                min_emissive_peak_luma=nr["min_emissive_peak_luma"],
                min_emissive_pixel_fraction=nr["min_emissive_pixel_fraction"],
                max_crushed_black_fraction=nr["max_crushed_black_fraction"],
                crushed_black_luma=nr_defaults["crushed_black_luma"],
            )
            entry["night_readability"] = nr_res
            if nr_res["flag"]:
                scene_flags.append(nr_res["flag"])

        entry["passed"] = len(scene_flags) == 0
        all_flags.extend(scene_flags)
        results.append(entry)

    failed_scenes = [r["id"] for r in results if not r["passed"]]
    flag_counts: dict[str, int] = {}
    for flag in all_flags:
        flag_counts[flag] = flag_counts.get(flag, 0) + 1
    return {
        "schema": REPORT_SCHEMA,
        "source_schema": manifest["schema"],
        "profile": profile,
        "approved_tint_scenes": sorted(approved_set),
        "scene_count": len(results),
        "passed_count": len(results) - len(failed_scenes),
        "failed_scenes": failed_scenes,
        "flag_counts": flag_counts,
        "passed": len(failed_scenes) == 0,
        "scenes": results,
    }


def render_markdown_report(report: dict[str, Any]) -> str:
    verdict = "PASS" if report["passed"] else "FAIL"
    lines = [
        f"# Lighting visual baseline report ({report['profile']}) — {verdict}",
        "",
        f"Passed: **{report['passed_count']} / {report['scene_count']}**",
        "",
        "| Scene | Perceptual diff | Tint delta | Night readability | Flags |",
        "| --- | --- | --- | --- | --- |",
    ]
    for scene in report["scenes"]:
        pd = scene["perceptual_diff"]
        pd_text = (
            f"{pd['score']:.4f} / {pd['threshold']:.4f} ({pd['backend']})"
            if pd
            else "missing"
        )
        tr = scene["tint_regression"]
        tr_text = (
            f"{tr['metrics']['global_tint_delta']:.2f} ({tr['status']})"
            if tr
            else "missing"
        )
        nr = scene["night_readability"]
        nr_text = (
            f"mean={nr['metrics']['mean_luma']:.1f}, peak={nr['metrics']['emissive_peak_luma']:.1f} ({nr['status']})"
            if nr
            else "n/a"
        )
        flags = ", ".join(scene["flags"]) if scene["flags"] else "none"
        lines.append(f"| `{scene['id']}` | {pd_text} | {tr_text} | {nr_text} | {flags} |")
    return "\n".join(lines) + "\n"


def update_baseline(
    manifest: dict[str, Any],
    candidates_dir: Path,
    baselines_dir: Path,
    *,
    profile: str,
    approved_by: str,
    scene_ids: list[str] | None = None,
    force: bool = False,
    show_diff: bool = False,
    out_manifest: Path | None = None,
    presets_dir: Path | None = PRESETS_DIR,
) -> tuple[int, dict[str, Any], list[str]]:
    """Reviewed baseline blessing workflow with preflight checks and SHA-256 pinning."""
    if profile not in CAPTURE_PROFILES:
        raise BaselineError(f"unknown capture profile {profile!r}")
    reviewer = _require_nonempty_str(approved_by, "approved_by")
    by_id = {scene["id"]: scene for scene in manifest["scenes"]}
    targets = list(by_id) if scene_ids is None else list(scene_ids)
    unknown = [sid for sid in targets if sid not in by_id]
    if unknown:
        raise BaselineError(f"unknown scene(s): {unknown}")
    if not targets:
        raise BaselineError("no scenes selected for baseline update")

    tr_defaults = manifest["detectors"]["tint_regression"]
    nr_defaults = manifest["detectors"]["night_readability"]
    messages: list[str] = []
    staged_pairs: list[tuple[dict[str, Any], Path, Path, bool]] = []

    # Preflight every target before mutating any file on disk.
    for sid in targets:
        scene = by_id[sid]
        ref_name = scene["baseline"]["reference_file"]
        cand_path = _resolve_scene_image(Path(candidates_dir), ref_name)
        if cand_path is None:
            raise BaselineError(f"{sid}: candidate capture not found in {candidates_dir}")
        dst_path = Path(baselines_dir) / ref_name
        exists = dst_path.is_file()

        if scene["night_readability"]["enabled"]:
            nr = scene["night_readability"]
            nr_res = measure_night_readability(
                _load_rgb_image(cand_path),
                min_mean_luma=nr["min_mean_luma"],
                min_p90_luma=nr["min_p90_luma"],
                min_emissive_peak_luma=nr["min_emissive_peak_luma"],
                min_emissive_pixel_fraction=nr["min_emissive_pixel_fraction"],
                max_crushed_black_fraction=nr["max_crushed_black_fraction"],
                crushed_black_luma=nr_defaults["crushed_black_luma"],
            )
            if not nr_res["passed"]:
                messages.append(
                    f"REFUSED {sid}: candidate fails {NIGHT_READABILITY_FLAG} "
                    f"({', '.join(nr_res['failed_checks'])})"
                )
                return EXIT_FAIL, manifest, messages

        if exists and show_diff:
            diff_res = flip_diff.compare(str(cand_path), str(dst_path), backend="auto")
            tint_res = detect_tint_regression(
                _load_rgb_image(cand_path),
                _load_rgb_image(dst_path),
                max_global_tint_delta=scene["tint_guard"]["max_global_tint_delta"],
                max_mean_chroma_delta=scene["tint_guard"]["max_mean_chroma_delta"],
                max_p95_chroma_delta=scene["tint_guard"]["max_p95_chroma_delta"],
                min_sample_luma=tr_defaults["min_sample_luma"],
            )
            messages.append(
                f"[diff] {sid}: backend={diff_res['backend']} score={diff_res['score']:.6f} "
                f"global_tint_delta={tint_res['metrics']['global_tint_delta']:.3f}"
            )

        if exists and not force:
            messages.append(
                f"REFUSED {sid}: baseline already exists at {dst_path}; "
                "review the diff and pass --force to overwrite."
            )
            return EXIT_FAIL, manifest, messages
        staged_pairs.append((scene, cand_path, dst_path, exists))

    updated = copy.deepcopy(manifest)
    updated_by_id = {scene["id"]: scene for scene in updated["scenes"]}
    for scene, cand_path, dst_path, existed in staged_pairs:
        blessed = Path(flip_diff.bless_golden(str(cand_path), str(dst_path)))
        sha = file_sha256(blessed)
        entry = updated_by_id[scene["id"]]["baseline"]
        entry["approval_status"] = "approved"
        entry["reference_sha256"] = sha
        entry["approved_by"] = reviewer
        entry["approved_profile"] = profile
        action = "RE-BLESSED" if existed else "BLESSED"
        messages.append(f"{action} {scene['id']}: {cand_path} -> {blessed} (sha256={sha[:12]}...)")

    validate_manifest(updated, presets_dir=presets_dir)
    if out_manifest is not None:
        out_path = Path(out_manifest)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(updated, indent=2) + "\n", encoding="utf-8")
        messages.append(f"WROTE manifest {out_path}")
    return EXIT_PASS, updated, messages


# ---------------------------------------------------------------------------
# CLI entry point
# ---------------------------------------------------------------------------
def _parse_csv(raw: str | None) -> list[str]:
    if not raw:
        return []
    return [part.strip() for part in raw.split(",") if part.strip()]


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="lighting_baseline.py",
        description="Validate, emit, evaluate, and update the lighting visual baseline suite.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_val = sub.add_parser("validate", help="Validate the lighting baseline manifest.")
    p_val.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)

    p_emit = sub.add_parser("emit-plan", help="Emit hidden-window capture configs and commands.")
    p_emit.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p_emit.add_argument("--out", type=Path, required=True)
    p_emit.add_argument("--profile", choices=CAPTURE_PROFILES, default="software_gl")
    p_emit.add_argument("--build-dir", default="<build>")

    p_eval = sub.add_parser("evaluate", help="Evaluate candidate captures against baselines.")
    p_eval.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p_eval.add_argument("--candidates", type=Path, required=True)
    p_eval.add_argument("--baselines", type=Path, required=True)
    p_eval.add_argument("--profile", choices=CAPTURE_PROFILES, default="native")
    p_eval.add_argument("--backend", choices=PREFERRED_BACKENDS, default="auto")
    p_eval.add_argument(
        "--approved-tint-scenes",
        default="",
        help="Comma-separated scene IDs explicitly approved for a deliberate tint shift.",
    )
    p_eval.add_argument("--heatmaps", type=Path, default=None)
    p_eval.add_argument("--json", dest="json_out", type=Path, default=None)
    p_eval.add_argument("--markdown", dest="md_out", type=Path, default=None)

    p_upd = sub.add_parser("update-baseline", help="Bless reviewed candidates into the baseline directory.")
    p_upd.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p_upd.add_argument("--candidates", type=Path, required=True)
    p_upd.add_argument("--baselines", type=Path, required=True)
    p_upd.add_argument("--profile", choices=CAPTURE_PROFILES, required=True)
    p_upd.add_argument("--approved-by", required=True)
    p_upd.add_argument("--scenes", default="", help="Optional comma-separated subset of scene IDs.")
    p_upd.add_argument("--force", action="store_true")
    p_upd.add_argument("--diff", action="store_true")
    p_upd.add_argument("--out-manifest", type=Path, default=None)

    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        manifest = validate_manifest(load_json_strict(args.manifest))
        if args.command == "validate":
            print(f"lighting baseline manifest: PASS ({len(manifest['scenes'])} scenes)")
            return EXIT_PASS
        if args.command == "emit-plan":
            plan = emit_plan(manifest, args.out, profile=args.profile, build_dir=args.build_dir)
            print(f"wrote {plan['scene_count']} lighting baseline scene configs ({args.profile}) to {args.out}")
            return EXIT_PASS
        if args.command == "evaluate":
            report = evaluate_suite(
                manifest,
                args.candidates,
                args.baselines,
                profile=args.profile,
                backend=args.backend,
                approved_tint_scenes=set(_parse_csv(args.approved_tint_scenes)),
                heatmaps_dir=args.heatmaps,
            )
            if args.json_out is not None:
                args.json_out.parent.mkdir(parents=True, exist_ok=True)
                args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            md = render_markdown_report(report)
            if args.md_out is not None:
                args.md_out.parent.mkdir(parents=True, exist_ok=True)
                args.md_out.write_text(md, encoding="utf-8")
            print(md, end="")
            return EXIT_PASS if report["passed"] else EXIT_FAIL
        if args.command == "update-baseline":
            subset = _parse_csv(args.scenes) or None
            code, _, messages = update_baseline(
                manifest,
                args.candidates,
                args.baselines,
                profile=args.profile,
                approved_by=args.approved_by,
                scene_ids=subset,
                force=args.force,
                show_diff=args.diff,
                out_manifest=args.out_manifest,
            )
            stream = sys.stdout if code == EXIT_PASS else sys.stderr
            for line in messages:
                print(line, file=stream)
            return code
    except (BaselineError, ValueError, OSError) as error:
        print(f"lighting baseline error: {error}", file=sys.stderr)
        return EXIT_INVALID
    return EXIT_INVALID


if __name__ == "__main__":
    raise SystemExit(main())
