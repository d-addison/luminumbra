#!/usr/bin/env python3
"""Validate client-cosmetic audio authoring packs and their JSON manifests.

Uses only the Python 3.10+ standard library. Checks all five environmental
audio authoring schemas, rejects unsafe or escaping asset paths, validates WAV
headers and sample parameters, and cross-checks references across the pack.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import struct
import sys
import wave
from dataclasses import asdict, dataclass, field
from pathlib import Path, PurePosixPath
from typing import Any, Sequence


SCHEMA_ACOUSTIC_PROFILE = "luminumbra.acoustic_profile.v1"
SCHEMA_AMBIENT_LAYER = "luminumbra.ambient_layer.v1"
SCHEMA_WEATHER_LOOP_SET = "luminumbra.weather_loop_set.v1"
SCHEMA_THUNDER_PROFILE = "luminumbra.thunder_profile.v1"
SCHEMA_AUDIO_BANK = "luminumbra.audio_bank_manifest.v1"
SCHEMA_MOD_MANIFEST = "luminumbra.mod.manifest.v1"

CLIENT_COSMETIC_AUDIO_SCHEMAS: tuple[str, ...] = (
    SCHEMA_ACOUSTIC_PROFILE,
    SCHEMA_AMBIENT_LAYER,
    SCHEMA_WEATHER_LOOP_SET,
    SCHEMA_THUNDER_PROFILE,
    SCHEMA_AUDIO_BANK,
)

CLIENT_COSMETIC_TIER = "client_cosmetic"
KNOWN_BUSES: frozenset[str] = frozenset({"master", "music", "sfx", "ambient", "events", "ui"})
ALLOWED_SAMPLE_RATES: frozenset[int] = frozenset({8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000})
ALLOWED_ATTENUATION_MODELS: frozenset[str] = frozenset({"linear", "inverse", "exponential"})
ALLOWED_BLEND_MODES: frozenset[str] = frozenset({"replace", "combine", "early_only"})
ALLOWED_WEATHER_KINDS: frozenset[str] = frozenset({"wind", "rain", "storm", "snow", "hail", "fog"})
ALLOWED_STRATEGIES: frozenset[str] = frozenset({"random", "sequential"})
ALLOWED_AUDIO_SUFFIXES: frozenset[str] = frozenset({".wav", ".mp3", ".ogg", ".flac"})

ID_PATTERN = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
RELATIVE_PATH_PATTERN = re.compile(r"^[a-z0-9_][a-z0-9_./-]{0,254}$")


@dataclass(frozen=True)
class Finding:
    severity: str
    code: str
    message: str
    file: str
    field: str = ""


@dataclass
class Report:
    pack_root: str
    findings: list[Finding] = field(default_factory=list)
    acoustic_profiles: int = 0
    ambient_layers: int = 0
    weather_loop_sets: int = 0
    thunder_profiles: int = 0
    audio_banks: int = 0
    assets_checked: int = 0

    @property
    def valid(self) -> bool:
        return not any(item.severity == "error" for item in self.findings)

    def add(self, code: str, message: str, file: str, field_path: str = "", severity: str = "error") -> None:
        self.findings.append(
            Finding(severity=severity, code=code, message=message, file=file, field=field_path)
        )

    def to_dict(self) -> dict[str, Any]:
        ordered = sorted(
            self.findings,
            key=lambda item: (item.file, item.code, item.field, item.message),
        )
        return {
            "valid": self.valid,
            "pack_root": self.pack_root,
            "summary": {
                "acoustic_profiles": self.acoustic_profiles,
                "ambient_layers": self.ambient_layers,
                "weather_loop_sets": self.weather_loop_sets,
                "thunder_profiles": self.thunder_profiles,
                "audio_banks": self.audio_banks,
                "assets_checked": self.assets_checked,
                "findings": len(ordered),
            },
            "findings": [asdict(item) for item in ordered],
        }


class _DuplicateKeyError(ValueError):
    """Raised when a JSON object contains duplicate keys."""


def _parse_json_object_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise _DuplicateKeyError(f"duplicate JSON key '{key}'")
        result[key] = value
    return result


def _reject_json_constant(token: str) -> Any:
    raise ValueError(f"non-finite JSON number '{token}'")


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _display_path(path: Path, root: Path) -> str:
    try:
        return path.resolve().relative_to(root.resolve()).as_posix()
    except (OSError, ValueError):
        return path.as_posix()


def _load_json(path: Path, rel: str, report: Report) -> dict[str, Any] | None:
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        report.add("manifest-read", f"could not read JSON file: {exc}", rel)
        return None
    try:
        data = json.loads(
            text,
            object_pairs_hook=_parse_json_object_pairs,
            parse_constant=_reject_json_constant,
        )
    except ValueError as exc:
        report.add("invalid-json", f"invalid JSON: {exc}", rel)
        return None
    if not isinstance(data, dict):
        report.add("schema-root", "manifest root must be a JSON object", rel)
        return None
    return data


def _check_keys(
    obj: dict[str, Any],
    *,
    required: Sequence[str],
    optional: Sequence[str],
    rel: str,
    prefix: str,
    report: Report,
) -> None:
    allowed = set(required) | set(optional)
    for key in sorted(required):
        if key not in obj:
            path = f"{prefix}.{key}" if prefix else key
            report.add("schema-required", f"missing required field '{path}'", rel, path)
    for key in sorted(obj):
        if key not in allowed:
            path = f"{prefix}.{key}" if prefix else key
            report.add("schema-field", f"unknown field '{path}'", rel, path)


def _check_id(value: Any, rel: str, field_path: str, report: Report) -> str | None:
    if not isinstance(value, str) or not value or ID_PATTERN.fullmatch(value) is None:
        report.add("schema-id", f"field '{field_path}' must match {ID_PATTERN.pattern}", rel, field_path)
        return None
    return value


def _check_tier(obj: dict[str, Any], rel: str, report: Report) -> bool:
    tier = obj.get("tier")
    if tier != CLIENT_COSMETIC_TIER:
        report.add(
            "invalid-tier",
            f"audio authoring manifests must declare tier '{CLIENT_COSMETIC_TIER}'",
            rel,
            "tier",
        )
        return False
    return True


def _check_bus(value: Any, rel: str, field_path: str, report: Report) -> str | None:
    if not isinstance(value, str) or value not in KNOWN_BUSES:
        report.add(
            "unknown-bus",
            f"field '{field_path}' must be one of {sorted(KNOWN_BUSES)}",
            rel,
            field_path,
        )
        return None
    return value


def _check_number_range(
    value: Any,
    *,
    low: float,
    high: float,
    exclusive_low: bool = False,
    rel: str,
    field_path: str,
    report: Report,
) -> float | None:
    if not _is_number(value):
        report.add("non-finite-number", f"field '{field_path}' must be a finite number", rel, field_path)
        return None
    num = float(value)
    if (num <= low if exclusive_low else num < low) or num > high:
        bound = f"({low}, {high}]" if exclusive_low else f"[{low}, {high}]"
        report.add("schema-range", f"field '{field_path}' value {value!r} outside {bound}", rel, field_path)
        return None
    return num


def _check_sample_rate(value: Any, rel: str, field_path: str, report: Report) -> int | None:
    if not _is_int(value) or value not in ALLOWED_SAMPLE_RATES:
        report.add(
            "invalid-sample-rate",
            f"field '{field_path}' must be one of {sorted(ALLOWED_SAMPLE_RATES)}",
            rel,
            field_path,
        )
        return None
    return value


def _check_optional_description(obj: dict[str, Any], rel: str, report: Report) -> None:
    if "description" not in obj:
        return
    value = obj["description"]
    if not isinstance(value, str) or not value.strip() or len(value) > 512:
        report.add(
            "schema-type",
            "field 'description' must be a non-empty string up to 512 characters",
            rel,
            "description",
        )


def _resolve_pack_path(
    raw_path: Any,
    pack_root: Path,
    rel: str,
    field_path: str,
    report: Report,
    *,
    allowed_suffixes: frozenset[str],
    code_prefix: str = "unsafe-path",
) -> Path | None:
    if not isinstance(raw_path, str) or not raw_path:
        report.add("schema-path", f"field '{field_path}' must be a non-empty relative path string", rel, field_path)
        return None
    if "\0" in raw_path or "\\" in raw_path or ":" in raw_path:
        report.add(code_prefix, f"path '{raw_path}' contains forbidden characters", rel, field_path)
        return None
    posix = PurePosixPath(raw_path)
    if raw_path.startswith("/") or posix.is_absolute():
        report.add(code_prefix, f"path '{raw_path}' must be relative to the pack root", rel, field_path)
        return None
    parts = raw_path.split("/")
    for part in parts:
        if part in ("", ".", "..") or part.endswith((".", " ")):
            report.add(code_prefix, f"path '{raw_path}' escapes or aliases inside the pack root", rel, field_path)
            return None
    if parts[0].lower() == "sim":
        report.add(
            "invalid-tier-path",
            f"client_cosmetic pack path '{raw_path}' cannot live under sim/",
            rel,
            field_path,
        )
        return None
    if RELATIVE_PATH_PATTERN.fullmatch(raw_path) is None:
        report.add(code_prefix, f"path '{raw_path}' does not match {RELATIVE_PATH_PATTERN.pattern}", rel, field_path)
        return None
    suffix = posix.suffix.lower()
    if suffix not in allowed_suffixes:
        report.add(
            "unsupported-format",
            f"path '{raw_path}' has unsupported suffix '{suffix or '<none>'}'",
            rel,
            field_path,
        )
        return None

    root_resolved = pack_root.resolve()
    current = pack_root
    for part in parts:
        current = current / part
        if current.is_symlink():
            report.add(code_prefix, f"path '{raw_path}' traverses a symlink", rel, field_path)
            return None
    try:
        resolved = current.resolve()
        resolved.relative_to(root_resolved)
    except (OSError, ValueError):
        report.add(code_prefix, f"path '{raw_path}' escapes the pack root", rel, field_path)
        return None
    return resolved


def inspect_wav(path: Path) -> tuple[tuple[int, int, int, int] | None, str]:
    """Validate WAV container header and PCM payload integrity.

    Returns ((sample_rate, channels, sample_width, frame_count), "") on success
    or (None, reason) on failure.
    """
    try:
        data = path.read_bytes()
    except OSError as exc:
        return None, f"could not open WAV file: {exc}"
    if len(data) < 44:
        return None, "WAV file is shorter than the 44-byte RIFF/WAVE header"
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        return None, "invalid RIFF/WAVE header magic"
    declared_size = struct.unpack_from("<I", data, 4)[0]
    if declared_size + 8 > len(data):
        return None, "RIFF chunk size exceeds file length"

    try:
        with wave.open(str(path), mode="rb") as stream:
            channels = stream.getnchannels()
            sample_width = stream.getsampwidth()
            sample_rate = stream.getframerate()
            frame_count = stream.getnframes()
            if stream.getcomptype() != "NONE":
                return None, f"unsupported WAV compression '{stream.getcomptype()}'"
            payload = stream.readframes(frame_count)
    except (OSError, EOFError, wave.Error) as exc:
        return None, f"invalid WAV header: {exc}"

    if sample_rate <= 0 or channels <= 0 or sample_width not in (1, 2, 3, 4) or frame_count <= 0:
        return None, "WAV has zero duration or invalid audio format parameters"
    expected_bytes = frame_count * channels * sample_width
    if len(payload) < expected_bytes:
        return None, f"WAV PCM payload truncated ({len(payload)} < {expected_bytes} bytes)"
    return (sample_rate, channels, sample_width, frame_count), ""


def _validate_wav_asset(
    resolved: Path,
    rel: str,
    field_path: str,
    report: Report,
    *,
    expected_sample_rate: int | None = None,
    expected_channels: int | None = None,
) -> None:
    report.assets_checked += 1
    if not resolved.is_file():
        report.add("missing-asset", f"referenced asset '{resolved.name}' does not exist", rel, field_path)
        return
    if resolved.suffix.lower() != ".wav":
        return
    info, error = inspect_wav(resolved)
    if info is None:
        report.add("invalid-wav", error, rel, field_path)
        return
    sample_rate, channels, _, _ = info
    if sample_rate not in ALLOWED_SAMPLE_RATES:
        report.add(
            "invalid-sample-rate",
            f"WAV sample rate {sample_rate} is not in {sorted(ALLOWED_SAMPLE_RATES)}",
            rel,
            field_path,
        )
    if expected_sample_rate is not None and sample_rate != expected_sample_rate:
        report.add(
            "sample-rate-mismatch",
            f"WAV sample rate {sample_rate} does not match expected {expected_sample_rate}",
            rel,
            field_path,
        )
    if expected_channels is not None and channels != expected_channels:
        report.add(
            "channel-mismatch",
            f"WAV channel count {channels} does not match expected {expected_channels}",
            rel,
            field_path,
        )


def _validate_acoustic_profile(
    obj: dict[str, Any],
    rel: str,
    pack_root: Path,
    report: Report,
    seen_ids: set[str],
) -> None:
    report.acoustic_profiles += 1
    _check_keys(
        obj,
        required=("schema", "id", "tier", "reverb"),
        optional=("description", "impulse_response", "lowpass_hz", "occlusion_gain"),
        rel=rel,
        prefix="",
        report=report,
    )
    profile_id = _check_id(obj.get("id"), rel, "id", report)
    if profile_id is not None:
        if profile_id in seen_ids:
            report.add("duplicate-id", f"duplicate acoustic profile id '{profile_id}'", rel, "id")
        seen_ids.add(profile_id)
    _check_tier(obj, rel, report)
    _check_optional_description(obj, rel, report)

    reverb = obj.get("reverb")
    if not isinstance(reverb, dict):
        report.add("schema-type", "field 'reverb' must be an object", rel, "reverb")
    else:
        _check_keys(
            reverb,
            required=("wet", "dry", "decay_seconds"),
            optional=("pre_delay_ms", "damping", "diffusion"),
            rel=rel,
            prefix="reverb",
            report=report,
        )
        _check_number_range(reverb.get("wet"), low=0.0, high=1.0, rel=rel, field_path="reverb.wet", report=report)
        _check_number_range(reverb.get("dry"), low=0.0, high=1.0, rel=rel, field_path="reverb.dry", report=report)
        _check_number_range(
            reverb.get("decay_seconds"),
            low=0.0,
            high=30.0,
            exclusive_low=True,
            rel=rel,
            field_path="reverb.decay_seconds",
            report=report,
        )
        if "pre_delay_ms" in reverb:
            _check_number_range(
                reverb["pre_delay_ms"], low=0.0, high=500.0, rel=rel, field_path="reverb.pre_delay_ms", report=report
            )
        if "damping" in reverb:
            _check_number_range(
                reverb["damping"], low=0.0, high=1.0, rel=rel, field_path="reverb.damping", report=report
            )
        if "diffusion" in reverb:
            _check_number_range(
                reverb["diffusion"], low=0.0, high=1.0, rel=rel, field_path="reverb.diffusion", report=report
            )

    if "lowpass_hz" in obj:
        _check_number_range(obj["lowpass_hz"], low=20.0, high=24000.0, rel=rel, field_path="lowpass_hz", report=report)
    if "occlusion_gain" in obj:
        _check_number_range(
            obj["occlusion_gain"], low=0.0, high=1.0, rel=rel, field_path="occlusion_gain", report=report
        )

    if "impulse_response" in obj:
        ir = obj["impulse_response"]
        if not isinstance(ir, dict):
            report.add("schema-type", "field 'impulse_response' must be an object", rel, "impulse_response")
            return
        _check_keys(
            ir,
            required=("path", "sample_rate", "channels"),
            optional=("gain_db", "blend_mode"),
            rel=rel,
            prefix="impulse_response",
            report=report,
        )
        sample_rate = _check_sample_rate(ir.get("sample_rate"), rel, "impulse_response.sample_rate", report)
        channels = ir.get("channels")
        if not _is_int(channels) or channels < 1 or channels > 8:
            report.add(
                "schema-range",
                "field 'impulse_response.channels' must be an integer in [1, 8]",
                rel,
                "impulse_response.channels",
            )
            channels = None
        if "gain_db" in ir:
            _check_number_range(
                ir["gain_db"], low=-60.0, high=24.0, rel=rel, field_path="impulse_response.gain_db", report=report
            )
        if "blend_mode" in ir:
            blend_mode = ir["blend_mode"]
            if not isinstance(blend_mode, str) or blend_mode not in ALLOWED_BLEND_MODES:
                report.add(
                    "schema-value",
                    f"field 'impulse_response.blend_mode' must be one of {sorted(ALLOWED_BLEND_MODES)}",
                    rel,
                    "impulse_response.blend_mode",
                )
        resolved = _resolve_pack_path(
            ir.get("path"),
            pack_root,
            rel,
            "impulse_response.path",
            report,
            allowed_suffixes=frozenset({".wav"}),
            code_prefix="ir-path-escape",
        )
        if resolved is not None:
            _validate_wav_asset(
                resolved,
                rel,
                "impulse_response.path",
                report,
                expected_sample_rate=sample_rate,
                expected_channels=channels,
            )


def _validate_ambient_layer(
    obj: dict[str, Any],
    rel: str,
    pack_root: Path,
    report: Report,
    seen_ids: set[str],
    profile_refs: list[tuple[str, str, str]],
) -> None:
    report.ambient_layers += 1
    _check_keys(
        obj,
        required=(
            "schema",
            "id",
            "tier",
            "bus",
            "asset",
            "gain",
            "loop",
            "fade_in_seconds",
            "fade_out_seconds",
        ),
        optional=("description", "spatial", "day_night_curve", "season_weights", "acoustic_profile_id"),
        rel=rel,
        prefix="",
        report=report,
    )
    layer_id = _check_id(obj.get("id"), rel, "id", report)
    if layer_id is not None:
        if layer_id in seen_ids:
            report.add("duplicate-id", f"duplicate ambient layer id '{layer_id}'", rel, "id")
        seen_ids.add(layer_id)
    _check_tier(obj, rel, report)
    _check_optional_description(obj, rel, report)
    _check_bus(obj.get("bus"), rel, "bus", report)
    _check_number_range(obj.get("gain"), low=0.0, high=2.0, rel=rel, field_path="gain", report=report)
    if not isinstance(obj.get("loop"), bool):
        report.add("schema-type", "field 'loop' must be a boolean", rel, "loop")
    _check_number_range(
        obj.get("fade_in_seconds"), low=0.0, high=60.0, rel=rel, field_path="fade_in_seconds", report=report
    )
    _check_number_range(
        obj.get("fade_out_seconds"), low=0.0, high=60.0, rel=rel, field_path="fade_out_seconds", report=report
    )

    resolved = _resolve_pack_path(
        obj.get("asset"), pack_root, rel, "asset", report, allowed_suffixes=ALLOWED_AUDIO_SUFFIXES
    )
    if resolved is not None:
        _validate_wav_asset(resolved, rel, "asset", report)

    if "spatial" in obj:
        spatial = obj["spatial"]
        if not isinstance(spatial, dict):
            report.add("schema-type", "field 'spatial' must be an object", rel, "spatial")
        else:
            _check_keys(
                spatial,
                required=("is_3d",),
                optional=("min_distance_m", "max_distance_m", "attenuation_model"),
                rel=rel,
                prefix="spatial",
                report=report,
            )
            if not isinstance(spatial.get("is_3d"), bool):
                report.add("schema-type", "field 'spatial.is_3d' must be a boolean", rel, "spatial.is_3d")
            min_d = (
                _check_number_range(
                    spatial["min_distance_m"],
                    low=0.0,
                    high=10000.0,
                    rel=rel,
                    field_path="spatial.min_distance_m",
                    report=report,
                )
                if "min_distance_m" in spatial
                else None
            )
            max_d = (
                _check_number_range(
                    spatial["max_distance_m"],
                    low=0.0,
                    high=10000.0,
                    rel=rel,
                    field_path="spatial.max_distance_m",
                    report=report,
                )
                if "max_distance_m" in spatial
                else None
            )
            if min_d is not None and max_d is not None and max_d <= min_d:
                report.add(
                    "schema-distance",
                    "spatial.max_distance_m must be greater than spatial.min_distance_m",
                    rel,
                    "spatial.max_distance_m",
                )
            if "attenuation_model" in spatial:
                model = spatial["attenuation_model"]
                if not isinstance(model, str) or model not in ALLOWED_ATTENUATION_MODELS:
                    report.add(
                        "schema-value",
                        f"spatial.attenuation_model must be one of {sorted(ALLOWED_ATTENUATION_MODELS)}",
                        rel,
                        "spatial.attenuation_model",
                    )

    if "day_night_curve" in obj:
        curve = obj["day_night_curve"]
        if not isinstance(curve, dict):
            report.add("schema-type", "field 'day_night_curve' must be an object", rel, "day_night_curve")
        else:
            _check_keys(
                curve,
                required=("day_gain", "night_gain", "twilight_blend_seconds"),
                optional=(),
                rel=rel,
                prefix="day_night_curve",
                report=report,
            )
            _check_number_range(
                curve.get("day_gain"), low=0.0, high=2.0, rel=rel, field_path="day_night_curve.day_gain", report=report
            )
            _check_number_range(
                curve.get("night_gain"),
                low=0.0,
                high=2.0,
                rel=rel,
                field_path="day_night_curve.night_gain",
                report=report,
            )
            _check_number_range(
                curve.get("twilight_blend_seconds"),
                low=0.0,
                high=60.0,
                rel=rel,
                field_path="day_night_curve.twilight_blend_seconds",
                report=report,
            )

    if "season_weights" in obj:
        weights = obj["season_weights"]
        if not isinstance(weights, list) or len(weights) != 4:
            report.add("schema-type", "field 'season_weights' must be an array of 4 numbers", rel, "season_weights")
        else:
            for index, weight in enumerate(weights):
                _check_number_range(
                    weight, low=0.0, high=2.0, rel=rel, field_path=f"season_weights[{index}]", report=report
                )

    if "acoustic_profile_id" in obj:
        ref_id = _check_id(obj["acoustic_profile_id"], rel, "acoustic_profile_id", report)
        if ref_id is not None:
            profile_refs.append((rel, "acoustic_profile_id", ref_id))


def _validate_weather_loop_set(
    obj: dict[str, Any],
    rel: str,
    pack_root: Path,
    report: Report,
    seen_ids: set[str],
    profile_refs: list[tuple[str, str, str]],
) -> None:
    report.weather_loop_sets += 1
    _check_keys(
        obj,
        required=("schema", "id", "tier", "bus", "loops"),
        optional=("description", "crossfade_seconds", "reverb_wet_boost", "reverb_decay_boost"),
        rel=rel,
        prefix="",
        report=report,
    )
    set_id = _check_id(obj.get("id"), rel, "id", report)
    if set_id is not None:
        if set_id in seen_ids:
            report.add("duplicate-id", f"duplicate weather loop set id '{set_id}'", rel, "id")
        seen_ids.add(set_id)
    _check_tier(obj, rel, report)
    _check_optional_description(obj, rel, report)
    _check_bus(obj.get("bus"), rel, "bus", report)
    if "crossfade_seconds" in obj:
        _check_number_range(
            obj["crossfade_seconds"], low=0.0, high=30.0, rel=rel, field_path="crossfade_seconds", report=report
        )
    if "reverb_wet_boost" in obj:
        _check_number_range(
            obj["reverb_wet_boost"], low=0.0, high=1.0, rel=rel, field_path="reverb_wet_boost", report=report
        )
    if "reverb_decay_boost" in obj:
        _check_number_range(
            obj["reverb_decay_boost"], low=0.0, high=10.0, rel=rel, field_path="reverb_decay_boost", report=report
        )

    loops = obj.get("loops")
    if not isinstance(loops, list) or not loops or len(loops) > 16:
        report.add("schema-type", "field 'loops' must be an array with 1 to 16 entries", rel, "loops")
        return
    loop_ids: set[str] = set()
    for index, loop in enumerate(loops):
        prefix = f"loops[{index}]"
        if not isinstance(loop, dict):
            report.add("schema-type", f"entry '{prefix}' must be an object", rel, prefix)
            continue
        _check_keys(
            loop,
            required=("id", "kind", "asset", "gain", "min_intensity", "max_intensity"),
            optional=("pitch_min", "pitch_max", "wind_ref_speed_mps", "acoustic_profile_id"),
            rel=rel,
            prefix=prefix,
            report=report,
        )
        loop_id = _check_id(loop.get("id"), rel, f"{prefix}.id", report)
        if loop_id is not None:
            if loop_id in loop_ids:
                report.add("duplicate-id", f"duplicate loop id '{loop_id}'", rel, f"{prefix}.id")
            loop_ids.add(loop_id)
        kind = loop.get("kind")
        if not isinstance(kind, str) or kind not in ALLOWED_WEATHER_KINDS:
            report.add(
                "schema-value",
                f"field '{prefix}.kind' must be one of {sorted(ALLOWED_WEATHER_KINDS)}",
                rel,
                f"{prefix}.kind",
            )
        resolved = _resolve_pack_path(
            loop.get("asset"), pack_root, rel, f"{prefix}.asset", report, allowed_suffixes=ALLOWED_AUDIO_SUFFIXES
        )
        if resolved is not None:
            _validate_wav_asset(resolved, rel, f"{prefix}.asset", report)
        _check_number_range(loop.get("gain"), low=0.0, high=2.0, rel=rel, field_path=f"{prefix}.gain", report=report)
        min_i = _check_number_range(
            loop.get("min_intensity"), low=0.0, high=1.0, rel=rel, field_path=f"{prefix}.min_intensity", report=report
        )
        max_i = _check_number_range(
            loop.get("max_intensity"), low=0.0, high=1.0, rel=rel, field_path=f"{prefix}.max_intensity", report=report
        )
        if min_i is not None and max_i is not None and max_i < min_i:
            report.add(
                "schema-range",
                f"{prefix}.max_intensity must be >= {prefix}.min_intensity",
                rel,
                f"{prefix}.max_intensity",
            )
        p_min = (
            _check_number_range(
                loop["pitch_min"], low=0.25, high=4.0, rel=rel, field_path=f"{prefix}.pitch_min", report=report
            )
            if "pitch_min" in loop
            else None
        )
        p_max = (
            _check_number_range(
                loop["pitch_max"], low=0.25, high=4.0, rel=rel, field_path=f"{prefix}.pitch_max", report=report
            )
            if "pitch_max" in loop
            else None
        )
        if p_min is not None and p_max is not None and p_max < p_min:
            report.add(
                "schema-range",
                f"{prefix}.pitch_max must be >= {prefix}.pitch_min",
                rel,
                f"{prefix}.pitch_max",
            )
        if "wind_ref_speed_mps" in loop:
            _check_number_range(
                loop["wind_ref_speed_mps"],
                low=0.0,
                high=100.0,
                exclusive_low=True,
                rel=rel,
                field_path=f"{prefix}.wind_ref_speed_mps",
                report=report,
            )
        if "acoustic_profile_id" in loop:
            ref_id = _check_id(loop["acoustic_profile_id"], rel, f"{prefix}.acoustic_profile_id", report)
            if ref_id is not None:
                profile_refs.append((rel, f"{prefix}.acoustic_profile_id", ref_id))


def _validate_thunder_profile(
    obj: dict[str, Any],
    rel: str,
    pack_root: Path,
    report: Report,
    seen_ids: set[str],
    profile_refs: list[tuple[str, str, str]],
) -> None:
    report.thunder_profiles += 1
    _check_keys(
        obj,
        required=(
            "schema",
            "id",
            "tier",
            "bus",
            "speed_of_sound_mps",
            "attenuation_distance_m",
            "duck_ambient_floor",
            "variants",
        ),
        optional=("description", "max_delay_seconds", "distance_lowpass_min_hz", "distance_lowpass_max_hz"),
        rel=rel,
        prefix="",
        report=report,
    )
    profile_id = _check_id(obj.get("id"), rel, "id", report)
    if profile_id is not None:
        if profile_id in seen_ids:
            report.add("duplicate-id", f"duplicate thunder profile id '{profile_id}'", rel, "id")
        seen_ids.add(profile_id)
    _check_tier(obj, rel, report)
    _check_optional_description(obj, rel, report)
    _check_bus(obj.get("bus"), rel, "bus", report)
    _check_number_range(
        obj.get("speed_of_sound_mps"), low=250.0, high=400.0, rel=rel, field_path="speed_of_sound_mps", report=report
    )
    _check_number_range(
        obj.get("attenuation_distance_m"),
        low=1.0,
        high=10000.0,
        rel=rel,
        field_path="attenuation_distance_m",
        report=report,
    )
    _check_number_range(
        obj.get("duck_ambient_floor"), low=0.0, high=1.0, rel=rel, field_path="duck_ambient_floor", report=report
    )
    if "max_delay_seconds" in obj:
        _check_number_range(
            obj["max_delay_seconds"],
            low=0.0,
            high=120.0,
            exclusive_low=True,
            rel=rel,
            field_path="max_delay_seconds",
            report=report,
        )
    lp_min = (
        _check_number_range(
            obj["distance_lowpass_min_hz"],
            low=20.0,
            high=24000.0,
            rel=rel,
            field_path="distance_lowpass_min_hz",
            report=report,
        )
        if "distance_lowpass_min_hz" in obj
        else None
    )
    lp_max = (
        _check_number_range(
            obj["distance_lowpass_max_hz"],
            low=20.0,
            high=24000.0,
            rel=rel,
            field_path="distance_lowpass_max_hz",
            report=report,
        )
        if "distance_lowpass_max_hz" in obj
        else None
    )
    if lp_min is not None and lp_max is not None and lp_max < lp_min:
        report.add(
            "schema-range",
            "distance_lowpass_max_hz must be >= distance_lowpass_min_hz",
            rel,
            "distance_lowpass_max_hz",
        )

    variants = obj.get("variants")
    if not isinstance(variants, list) or not variants or len(variants) > 32:
        report.add("schema-type", "field 'variants' must be an array with 1 to 32 entries", rel, "variants")
        return
    variant_ids: set[str] = set()
    for index, variant in enumerate(variants):
        prefix = f"variants[{index}]"
        if not isinstance(variant, dict):
            report.add("schema-type", f"entry '{prefix}' must be an object", rel, prefix)
            continue
        _check_keys(
            variant,
            required=("id", "asset", "gain", "min_distance_m", "max_distance_m"),
            optional=("weight", "pitch_variation", "acoustic_profile_id"),
            rel=rel,
            prefix=prefix,
            report=report,
        )
        variant_id = _check_id(variant.get("id"), rel, f"{prefix}.id", report)
        if variant_id is not None:
            if variant_id in variant_ids:
                report.add("duplicate-id", f"duplicate thunder variant id '{variant_id}'", rel, f"{prefix}.id")
            variant_ids.add(variant_id)
        resolved = _resolve_pack_path(
            variant.get("asset"), pack_root, rel, f"{prefix}.asset", report, allowed_suffixes=ALLOWED_AUDIO_SUFFIXES
        )
        if resolved is not None:
            _validate_wav_asset(resolved, rel, f"{prefix}.asset", report)
        _check_number_range(
            variant.get("gain"), low=0.0, high=2.0, rel=rel, field_path=f"{prefix}.gain", report=report
        )
        min_d = _check_number_range(
            variant.get("min_distance_m"),
            low=0.0,
            high=50000.0,
            rel=rel,
            field_path=f"{prefix}.min_distance_m",
            report=report,
        )
        max_d = _check_number_range(
            variant.get("max_distance_m"),
            low=0.0,
            high=50000.0,
            rel=rel,
            field_path=f"{prefix}.max_distance_m",
            report=report,
        )
        if min_d is not None and max_d is not None and max_d <= min_d:
            report.add(
                "schema-distance",
                f"{prefix}.max_distance_m must be greater than {prefix}.min_distance_m",
                rel,
                f"{prefix}.max_distance_m",
            )
        if "weight" in variant:
            _check_number_range(
                variant["weight"],
                low=0.0,
                high=1000.0,
                exclusive_low=True,
                rel=rel,
                field_path=f"{prefix}.weight",
                report=report,
            )
        if "pitch_variation" in variant:
            _check_number_range(
                variant["pitch_variation"],
                low=0.0,
                high=1.0,
                rel=rel,
                field_path=f"{prefix}.pitch_variation",
                report=report,
            )
        if "acoustic_profile_id" in variant:
            ref_id = _check_id(variant["acoustic_profile_id"], rel, f"{prefix}.acoustic_profile_id", report)
            if ref_id is not None:
                profile_refs.append((rel, f"{prefix}.acoustic_profile_id", ref_id))


def _validate_audio_bank(
    obj: dict[str, Any],
    rel: str,
    pack_root: Path,
    report: Report,
    seen_bank_ids: set[str],
    seen_event_ids: set[str],
    profile_refs: list[tuple[str, str, str]],
    expected_schemas: dict[Path, str],
) -> None:
    report.audio_banks += 1
    _check_keys(
        obj,
        required=("schema", "bank_id", "tier", "bus", "sample_rate", "streaming", "events"),
        optional=("description", "acoustic_profiles", "ambient_layers", "weather_loop_sets", "thunder_profiles"),
        rel=rel,
        prefix="",
        report=report,
    )
    bank_id = _check_id(obj.get("bank_id"), rel, "bank_id", report)
    if bank_id is not None:
        if bank_id in seen_bank_ids:
            report.add("duplicate-id", f"duplicate bank id '{bank_id}'", rel, "bank_id")
        seen_bank_ids.add(bank_id)
    _check_tier(obj, rel, report)
    _check_optional_description(obj, rel, report)
    _check_bus(obj.get("bus"), rel, "bus", report)
    sample_rate = _check_sample_rate(obj.get("sample_rate"), rel, "sample_rate", report)
    if not isinstance(obj.get("streaming"), bool):
        report.add("schema-type", "field 'streaming' must be a boolean", rel, "streaming")

    events = obj.get("events")
    if not isinstance(events, dict) or not events:
        report.add("schema-type", "field 'events' must be a non-empty object", rel, "events")
    else:
        for event_id in sorted(events):
            prefix = f"events.{event_id}"
            checked_id = _check_id(event_id, rel, prefix, report)
            if checked_id is not None:
                if checked_id in seen_event_ids:
                    report.add("duplicate-event-id", f"duplicate event id '{checked_id}'", rel, prefix)
                seen_event_ids.add(checked_id)
            event = events[event_id]
            if not isinstance(event, dict):
                report.add("schema-type", f"event '{event_id}' must be an object", rel, prefix)
                continue
            _check_keys(
                event,
                required=("files", "bus", "gain", "looping", "is_3d"),
                optional=(
                    "pitch_variation",
                    "strategy",
                    "min_distance_m",
                    "max_distance_m",
                    "attenuation_model",
                    "acoustic_profile_id",
                ),
                rel=rel,
                prefix=prefix,
                report=report,
            )
            _check_bus(event.get("bus"), rel, f"{prefix}.bus", report)
            _check_number_range(event.get("gain"), low=0.0, high=2.0, rel=rel, field_path=f"{prefix}.gain", report=report)
            if not isinstance(event.get("looping"), bool):
                report.add("schema-type", f"field '{prefix}.looping' must be a boolean", rel, f"{prefix}.looping")
            if not isinstance(event.get("is_3d"), bool):
                report.add("schema-type", f"field '{prefix}.is_3d' must be a boolean", rel, f"{prefix}.is_3d")
            if "pitch_variation" in event:
                _check_number_range(
                    event["pitch_variation"],
                    low=0.0,
                    high=1.0,
                    rel=rel,
                    field_path=f"{prefix}.pitch_variation",
                    report=report,
                )
            if "strategy" in event:
                strategy = event["strategy"]
                if not isinstance(strategy, str) or strategy not in ALLOWED_STRATEGIES:
                    report.add(
                        "schema-value",
                        f"field '{prefix}.strategy' must be one of {sorted(ALLOWED_STRATEGIES)}",
                        rel,
                        f"{prefix}.strategy",
                    )
            min_d = (
                _check_number_range(
                    event["min_distance_m"],
                    low=0.0,
                    high=10000.0,
                    rel=rel,
                    field_path=f"{prefix}.min_distance_m",
                    report=report,
                )
                if "min_distance_m" in event
                else None
            )
            max_d = (
                _check_number_range(
                    event["max_distance_m"],
                    low=0.0,
                    high=10000.0,
                    rel=rel,
                    field_path=f"{prefix}.max_distance_m",
                    report=report,
                )
                if "max_distance_m" in event
                else None
            )
            if min_d is not None and max_d is not None and max_d <= min_d:
                report.add(
                    "schema-distance",
                    f"{prefix}.max_distance_m must be greater than {prefix}.min_distance_m",
                    rel,
                    f"{prefix}.max_distance_m",
                )
            if "attenuation_model" in event:
                model = event["attenuation_model"]
                if not isinstance(model, str) or model not in ALLOWED_ATTENUATION_MODELS:
                    report.add(
                        "schema-value",
                        f"field '{prefix}.attenuation_model' must be one of {sorted(ALLOWED_ATTENUATION_MODELS)}",
                        rel,
                        f"{prefix}.attenuation_model",
                    )
            if "acoustic_profile_id" in event:
                ref_id = _check_id(event["acoustic_profile_id"], rel, f"{prefix}.acoustic_profile_id", report)
                if ref_id is not None:
                    profile_refs.append((rel, f"{prefix}.acoustic_profile_id", ref_id))

            files = event.get("files")
            if not isinstance(files, list) or not files:
                report.add("schema-type", f"field '{prefix}.files' must be a non-empty array", rel, f"{prefix}.files")
                continue
            seen_files: set[str] = set()
            for index, raw_path in enumerate(files):
                item_path = f"{prefix}.files[{index}]"
                if isinstance(raw_path, str):
                    if raw_path in seen_files:
                        report.add("duplicate-asset", f"duplicate file reference '{raw_path}'", rel, item_path)
                    seen_files.add(raw_path)
                resolved = _resolve_pack_path(
                    raw_path, pack_root, rel, item_path, report, allowed_suffixes=ALLOWED_AUDIO_SUFFIXES
                )
                if resolved is not None:
                    _validate_wav_asset(
                        resolved,
                        rel,
                        item_path,
                        report,
                        expected_sample_rate=sample_rate,
                    )

    companion_fields = (
        ("acoustic_profiles", SCHEMA_ACOUSTIC_PROFILE),
        ("ambient_layers", SCHEMA_AMBIENT_LAYER),
        ("weather_loop_sets", SCHEMA_WEATHER_LOOP_SET),
        ("thunder_profiles", SCHEMA_THUNDER_PROFILE),
    )
    for field_name, expected_schema in companion_fields:
        if field_name not in obj:
            continue
        entries = obj[field_name]
        if not isinstance(entries, list):
            report.add("schema-type", f"field '{field_name}' must be an array of paths", rel, field_name)
            continue
        seen_entries: set[str] = set()
        for index, raw_path in enumerate(entries):
            item_path = f"{field_name}[{index}]"
            if isinstance(raw_path, str):
                if raw_path in seen_entries:
                    report.add("duplicate-manifest", f"duplicate manifest reference '{raw_path}'", rel, item_path)
                seen_entries.add(raw_path)
            resolved = _resolve_pack_path(
                raw_path, pack_root, rel, item_path, report, allowed_suffixes=frozenset({".json"})
            )
            if resolved is None:
                continue
            if not resolved.is_file():
                report.add("missing-manifest", f"referenced manifest '{raw_path}' does not exist", rel, item_path)
                continue
            expected_schemas[resolved] = expected_schema


def validate_pack(pack_root: Path) -> Report:
    """Validate an audio authoring pack directory deterministically."""
    resolved_root = pack_root.resolve()
    report = Report(pack_root=resolved_root.as_posix())
    if not pack_root.is_dir():
        report.add("pack-root", f"pack root is not a directory: {pack_root}", ".")
        return report

    json_files: list[Path] = []
    for candidate in sorted(pack_root.rglob("*.json"), key=lambda item: item.relative_to(pack_root).as_posix()):
        rel = candidate.relative_to(pack_root).as_posix()
        parts = rel.split("/")
        if parts[0].lower() == "sim":
            report.add("invalid-tier-path", f"client_cosmetic pack cannot contain sim/ path '{rel}'", rel)
            continue
        if candidate.is_symlink():
            report.add("unsafe-path", f"manifest '{rel}' must not be a symlink", rel)
            continue
        json_files.append(candidate)

    if not json_files:
        report.add("empty-pack", "audio pack contains no JSON manifests", ".")
        return report

    acoustic_ids: set[str] = set()
    ambient_ids: set[str] = set()
    weather_ids: set[str] = set()
    thunder_ids: set[str] = set()
    bank_ids: set[str] = set()
    event_ids: set[str] = set()
    profile_refs: list[tuple[str, str, str]] = []
    expected_schemas: dict[Path, str] = {}
    parsed_manifests: list[tuple[Path, str, dict[str, Any], str]] = []

    for path in json_files:
        rel = _display_path(path, pack_root)
        data = _load_json(path, rel, report)
        if data is None:
            continue
        schema = data.get("schema")
        if path.name == "mod.json" and schema == SCHEMA_MOD_MANIFEST:
            if data.get("tier") != CLIENT_COSMETIC_TIER:
                report.add(
                    "invalid-tier",
                    f"mod.json for an audio pack must declare tier '{CLIENT_COSMETIC_TIER}'",
                    rel,
                    "tier",
                )
            continue
        if not isinstance(schema, str) or schema not in CLIENT_COSMETIC_AUDIO_SCHEMAS:
            report.add("unknown-schema", f"unsupported audio authoring schema '{schema!r}'", rel, "schema")
            continue
        parsed_manifests.append((path, rel, data, schema))

    for path, rel, data, schema in parsed_manifests:
        if schema == SCHEMA_ACOUSTIC_PROFILE:
            _validate_acoustic_profile(data, rel, pack_root, report, acoustic_ids)
        elif schema == SCHEMA_AMBIENT_LAYER:
            _validate_ambient_layer(data, rel, pack_root, report, ambient_ids, profile_refs)
        elif schema == SCHEMA_WEATHER_LOOP_SET:
            _validate_weather_loop_set(data, rel, pack_root, report, weather_ids, profile_refs)
        elif schema == SCHEMA_THUNDER_PROFILE:
            _validate_thunder_profile(data, rel, pack_root, report, thunder_ids, profile_refs)
        elif schema == SCHEMA_AUDIO_BANK:
            _validate_audio_bank(
                data,
                rel,
                pack_root,
                report,
                bank_ids,
                event_ids,
                profile_refs,
                expected_schemas,
            )

    parsed_by_path = {path.resolve(): schema for path, _, _, schema in parsed_manifests}
    for ref_path, expected_schema in sorted(expected_schemas.items(), key=lambda pair: pair[0].as_posix()):
        actual_schema = parsed_by_path.get(ref_path.resolve())
        rel = _display_path(ref_path, pack_root)
        if actual_schema != expected_schema:
            report.add(
                "schema-mismatch",
                f"expected schema '{expected_schema}' but found '{actual_schema!r}'",
                rel,
                "schema",
            )

    for rel, field_path, ref_id in sorted(profile_refs):
        if ref_id not in acoustic_ids:
            report.add(
                "unknown-acoustic-profile",
                f"acoustic_profile_id '{ref_id}' does not match any acoustic profile in the pack",
                rel,
                field_path,
            )

    return report


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pack_root", type=Path, help="Path to the audio authoring pack directory")
    parser.add_argument("--json", action="store_true", help="Emit JSON validation report")
    args = parser.parse_args(argv)

    report = validate_pack(args.pack_root)
    payload = report.to_dict()
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    elif report.valid:
        summary = payload["summary"]
        print(
            "audio pack validation: PASS "
            f"(profiles={summary['acoustic_profiles']} "
            f"ambient={summary['ambient_layers']} "
            f"weather={summary['weather_loop_sets']} "
            f"thunder={summary['thunder_profiles']} "
            f"banks={summary['audio_banks']} "
            f"assets={summary['assets_checked']})"
        )
    else:
        for finding in payload["findings"]:
            field_suffix = f" [{finding['field']}]" if finding["field"] else ""
            print(
                f"{finding['file']}{field_suffix}: {finding['code']}: {finding['message']}",
                file=sys.stderr,
            )
    return 0 if report.valid else 1


if __name__ == "__main__":
    raise SystemExit(main())
