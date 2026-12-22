#!/usr/bin/env python3
"""Validate and evaluate 1.0 multi-hour soak bar thresholds and owner sign-off.

Exit codes:
  0: Configuration is valid (--check-config) or all soak bar criteria passed (--evaluate).
  1: One or more soak bar criteria failed during evaluation (structured refusals reported).
  2: Invalid CLI arguments, unreadable/malformed input, or invalid configuration schema.
"""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import stat
import sys
import tempfile
from typing import Any


CONFIG_SCHEMA = "luminumbra.v1_soak_bar.v1"
RECORD_SCHEMA = "luminumbra.v1_soak_record.v1"
SIGNOFF_SCHEMA = "luminumbra.v1_soak_signoff.v1"
REPORT_SCHEMA = "luminumbra.v1_soak_evaluation.v1"

DEFAULT_CONFIG_PATH = Path(__file__).resolve().parents[2] / "config" / "v1-soak-bar.json"
MAX_INPUT_BYTES = 64 * 1024 * 1024

REQUIRED_PROFILES = ("single_player", "multiplayer")
REQUIRED_SIGNOFF_CATEGORIES = frozenset({"visual", "audio", "feel"})

CONFIG_KEYS = frozenset({"schema", "profiles", "owner_playtest_signoff"})
PROFILE_CONFIG_KEYS = frozenset({
    "description", "required", "min_duration_hours", "min_rss_samples",
    "min_sample_span_hours", "memory", "stability", "frame_pacing",
})
MEMORY_CONFIG_KEYS = frozenset({
    "max_rss_growth_mib_per_hour", "max_heap_growth_mib_per_hour", "max_rss_mib",
})
STABILITY_CONFIG_KEYS = frozenset({"max_crashes", "max_hangs", "max_desyncs"})
FRAME_PACING_KEYS = frozenset({"p95_frame_ms", "p99_frame_ms", "max_hitch_ms"})
SIGNOFF_CONFIG_KEYS = frozenset({"allowed_verdicts", "required_verdict", "required_items"})
SIGNOFF_ITEM_CONFIG_KEYS = frozenset({"id", "category", "description"})

RECORD_ALLOWED_KEYS = frozenset({"schema", "profiles", "owner_playtest_signoff", "metadata"})
PROFILE_RECORD_REQUIRED_KEYS = frozenset({
    "duration_hours", "populated", "memory_samples", "stability", "frame_pacing",
})
PROFILE_RECORD_OPTIONAL_KEYS = frozenset({"peak_rss_mib", "notes"})
MEMORY_SAMPLE_KEYS = frozenset({"elapsed_seconds", "rss_mib", "heap_mib"})
STABILITY_RECORD_KEYS = frozenset({"crashes", "hangs", "desyncs"})
SIGNOFF_RECORD_ALLOWED_KEYS = frozenset({"schema", "owner", "recorded_at", "verdicts"})


class InvalidInput(ValueError):
    """Raised when configuration or telemetry input violates structural contracts."""


def _reject_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise InvalidInput(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def _reject_constant(name: str) -> None:
    raise InvalidInput(f"non-finite JSON constant {name!r}")


def read_bounded(path: Path) -> str:
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
    descriptor = os.open(path, flags)
    with os.fdopen(descriptor, "rb") as handle:
        status = os.fstat(handle.fileno())
        if not stat.S_ISREG(status.st_mode) or status.st_size > MAX_INPUT_BYTES:
            raise InvalidInput(f"{path}: expected regular file at most {MAX_INPUT_BYTES} bytes")
        raw = handle.read(MAX_INPUT_BYTES + 1)
    if len(raw) > MAX_INPUT_BYTES:
        raise InvalidInput(f"{path}: exceeds {MAX_INPUT_BYTES} bytes")
    return raw.decode("utf-8-sig")


def load_json(path: Path) -> dict[str, Any]:
    value = json.loads(
        read_bounded(path),
        object_pairs_hook=_reject_duplicates,
        parse_constant=_reject_constant,
    )
    if not isinstance(value, dict):
        raise InvalidInput(f"{path}: expected JSON object")
    return value


def _require_dict(value: Any, label: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise InvalidInput(f"{label}: expected JSON object")
    return value


def _require_list(value: Any, label: str) -> list[Any]:
    if not isinstance(value, list):
        raise InvalidInput(f"{label}: expected JSON array")
    return value


def _require_nonempty_str(value: Any, label: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise InvalidInput(f"{label}: expected non-empty string")
    return value


def _require_bool(value: Any, label: str) -> bool:
    if type(value) is not bool:
        raise InvalidInput(f"{label}: expected boolean")
    return value


def _require_nonneg_int(value: Any, label: str) -> int:
    if type(value) is not int or value < 0:
        raise InvalidInput(f"{label}: expected nonnegative integer")
    return value


def _require_nonneg_number(value: Any, label: str) -> float:
    if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
        raise InvalidInput(f"{label}: expected finite nonnegative number")
    return float(value)


def _require_pos_number(value: Any, label: str) -> float:
    number = _require_nonneg_number(value, label)
    if number <= 0.0:
        raise InvalidInput(f"{label}: expected positive number")
    return number


def _require_exact_keys(mapping: dict[str, Any], expected: frozenset[str], label: str) -> None:
    keys = set(mapping.keys())
    missing = sorted(expected - keys)
    extra = sorted(keys - expected)
    if missing or extra:
        parts = []
        if missing:
            parts.append(f"missing keys {missing}")
        if extra:
            parts.append(f"unexpected keys {extra}")
        raise InvalidInput(f"{label}: " + "; ".join(parts))


def validate_config(config: dict[str, Any]) -> dict[str, Any]:
    """Validate a 1.0 soak bar configuration object and return a normalized copy."""
    _require_dict(config, "config")
    _require_exact_keys(config, CONFIG_KEYS, "config")
    if config["schema"] != CONFIG_SCHEMA:
        raise InvalidInput(f"config.schema: expected {CONFIG_SCHEMA!r}, got {config['schema']!r}")

    raw_profiles = _require_dict(config["profiles"], "config.profiles")
    if not raw_profiles:
        raise InvalidInput("config.profiles: must define at least one profile")

    normalized_profiles: dict[str, dict[str, Any]] = {}
    for name, raw_profile in raw_profiles.items():
        if not isinstance(name, str) or not name.strip():
            raise InvalidInput("config.profiles: profile names must be non-empty strings")
        label = f"config.profiles.{name}"
        profile = _require_dict(raw_profile, label)
        _require_exact_keys(profile, PROFILE_CONFIG_KEYS, label)

        description = _require_nonempty_str(profile["description"], f"{label}.description")
        required = _require_bool(profile["required"], f"{label}.required")
        min_duration_hours = _require_pos_number(profile["min_duration_hours"], f"{label}.min_duration_hours")
        min_rss_samples = _require_nonneg_int(profile["min_rss_samples"], f"{label}.min_rss_samples")
        if min_rss_samples < 2:
            raise InvalidInput(f"{label}.min_rss_samples: expected integer >= 2")
        min_sample_span_hours = _require_pos_number(
            profile["min_sample_span_hours"], f"{label}.min_sample_span_hours"
        )
        if min_sample_span_hours > min_duration_hours:
            raise InvalidInput(
                f"{label}.min_sample_span_hours: cannot exceed min_duration_hours"
            )

        memory = _require_dict(profile["memory"], f"{label}.memory")
        _require_exact_keys(memory, MEMORY_CONFIG_KEYS, f"{label}.memory")
        normalized_memory = {
            "max_rss_growth_mib_per_hour": _require_nonneg_number(
                memory["max_rss_growth_mib_per_hour"], f"{label}.memory.max_rss_growth_mib_per_hour"
            ),
            "max_heap_growth_mib_per_hour": _require_nonneg_number(
                memory["max_heap_growth_mib_per_hour"], f"{label}.memory.max_heap_growth_mib_per_hour"
            ),
            "max_rss_mib": _require_pos_number(memory["max_rss_mib"], f"{label}.memory.max_rss_mib"),
        }

        stability = _require_dict(profile["stability"], f"{label}.stability")
        _require_exact_keys(stability, STABILITY_CONFIG_KEYS, f"{label}.stability")
        normalized_stability = {
            key: _require_nonneg_int(stability[key], f"{label}.stability.{key}")
            for key in ("max_crashes", "max_hangs", "max_desyncs")
        }

        frame_pacing = _require_dict(profile["frame_pacing"], f"{label}.frame_pacing")
        _require_exact_keys(frame_pacing, FRAME_PACING_KEYS, f"{label}.frame_pacing")
        p95 = _require_pos_number(frame_pacing["p95_frame_ms"], f"{label}.frame_pacing.p95_frame_ms")
        p99 = _require_pos_number(frame_pacing["p99_frame_ms"], f"{label}.frame_pacing.p99_frame_ms")
        max_hitch = _require_pos_number(frame_pacing["max_hitch_ms"], f"{label}.frame_pacing.max_hitch_ms")
        if not (p95 <= p99 <= max_hitch):
            raise InvalidInput(
                f"{label}.frame_pacing: expected p95_frame_ms <= p99_frame_ms <= max_hitch_ms"
            )

        normalized_profiles[name] = {
            "description": description,
            "required": required,
            "min_duration_hours": min_duration_hours,
            "min_rss_samples": min_rss_samples,
            "min_sample_span_hours": min_sample_span_hours,
            "memory": normalized_memory,
            "stability": normalized_stability,
            "frame_pacing": {
                "p95_frame_ms": p95,
                "p99_frame_ms": p99,
                "max_hitch_ms": max_hitch,
            },
        }

    for required_name in REQUIRED_PROFILES:
        if required_name not in normalized_profiles:
            raise InvalidInput(f"config.profiles: missing required profile definition {required_name!r}")
        if not normalized_profiles[required_name]["required"]:
            raise InvalidInput(f"config.profiles.{required_name}.required: must be true")

    signoff = _require_dict(config["owner_playtest_signoff"], "config.owner_playtest_signoff")
    _require_exact_keys(signoff, SIGNOFF_CONFIG_KEYS, "config.owner_playtest_signoff")
    raw_verdicts = _require_list(signoff["allowed_verdicts"], "config.owner_playtest_signoff.allowed_verdicts")
    if len(raw_verdicts) < 2:
        raise InvalidInput("config.owner_playtest_signoff.allowed_verdicts: expected at least 2 verdicts")
    allowed_verdicts: list[str] = []
    seen_verdicts: set[str] = set()
    for index, entry in enumerate(raw_verdicts):
        verdict = _require_nonempty_str(
            entry, f"config.owner_playtest_signoff.allowed_verdicts[{index}]"
        )
        if verdict in seen_verdicts:
            raise InvalidInput(f"config.owner_playtest_signoff.allowed_verdicts: duplicate {verdict!r}")
        seen_verdicts.add(verdict)
        allowed_verdicts.append(verdict)

    required_verdict = _require_nonempty_str(
        signoff["required_verdict"], "config.owner_playtest_signoff.required_verdict"
    )
    if required_verdict not in seen_verdicts:
        raise InvalidInput(
            "config.owner_playtest_signoff.required_verdict: must appear in allowed_verdicts"
        )

    raw_items = _require_list(signoff["required_items"], "config.owner_playtest_signoff.required_items")
    if not raw_items:
        raise InvalidInput("config.owner_playtest_signoff.required_items: must be non-empty")

    normalized_items: list[dict[str, str]] = []
    seen_ids: set[str] = set()
    seen_categories: set[str] = set()
    for index, raw_item in enumerate(raw_items):
        item_label = f"config.owner_playtest_signoff.required_items[{index}]"
        item = _require_dict(raw_item, item_label)
        _require_exact_keys(item, SIGNOFF_ITEM_CONFIG_KEYS, item_label)
        item_id = _require_nonempty_str(item["id"], f"{item_label}.id")
        category = _require_nonempty_str(item["category"], f"{item_label}.category")
        description = _require_nonempty_str(item["description"], f"{item_label}.description")
        if item_id in seen_ids:
            raise InvalidInput(f"{item_label}.id: duplicate item id {item_id!r}")
        seen_ids.add(item_id)
        seen_categories.add(category)
        normalized_items.append({
            "id": item_id,
            "category": category,
            "description": description,
        })

    missing_categories = sorted(REQUIRED_SIGNOFF_CATEGORIES - seen_categories)
    if missing_categories:
        raise InvalidInput(
            "config.owner_playtest_signoff.required_items: missing required categories "
            f"{missing_categories}"
        )

    return {
        "schema": CONFIG_SCHEMA,
        "profiles": normalized_profiles,
        "owner_playtest_signoff": {
            "allowed_verdicts": allowed_verdicts,
            "required_verdict": required_verdict,
            "required_items": normalized_items,
        },
    }


def linear_regression_slope_per_hour(samples: list[tuple[float, float]]) -> float:
    """Compute ordinary least-squares slope in MiB/hour over (elapsed_seconds, value_mib)."""
    if len(samples) < 2:
        raise InvalidInput("linear regression requires at least two samples")
    times_hours = [timestamp / 3600.0 for timestamp, _ in samples]
    values = [value for _, value in samples]
    count = float(len(samples))
    mean_t = sum(times_hours) / count
    mean_y = sum(values) / count
    s_tt = sum((t - mean_t) ** 2 for t in times_hours)
    if s_tt <= 0.0:
        raise InvalidInput("linear regression requires a positive elapsed time span")
    s_ty = sum((t - mean_t) * (y - mean_y) for t, y in zip(times_hours, values))
    slope = s_ty / s_tt
    if not math.isfinite(slope):
        raise InvalidInput("linear regression produced a non-finite slope")
    return slope


def _refusal(
    code: str,
    scope: str,
    metric: str,
    observed: Any,
    limit: Any,
    message: str,
) -> dict[str, Any]:
    return {
        "code": code,
        "scope": scope,
        "metric": metric,
        "observed": observed,
        "limit": limit,
        "message": message,
    }


def _evaluate_profile(
    name: str,
    raw_profile: dict[str, Any],
    spec: dict[str, Any],
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    label = f"record.profiles.{name}"
    profile = _require_dict(raw_profile, label)
    keys = set(profile.keys())
    missing = sorted(PROFILE_RECORD_REQUIRED_KEYS - keys)
    extra = sorted(keys - (PROFILE_RECORD_REQUIRED_KEYS | PROFILE_RECORD_OPTIONAL_KEYS))
    if missing or extra:
        parts = []
        if missing:
            parts.append(f"missing keys {missing}")
        if extra:
            parts.append(f"unexpected keys {extra}")
        raise InvalidInput(f"{label}: " + "; ".join(parts))

    refusals: list[dict[str, Any]] = []

    duration_hours = _require_nonneg_number(profile["duration_hours"], f"{label}.duration_hours")
    populated = _require_bool(profile["populated"], f"{label}.populated")
    if not populated:
        refusals.append(_refusal(
            "profile.not_populated",
            name,
            "populated",
            False,
            True,
            f"{name} soak profile must run against a populated world",
        ))
    if duration_hours < spec["min_duration_hours"]:
        refusals.append(_refusal(
            "profile.duration_insufficient",
            name,
            "duration_hours",
            duration_hours,
            spec["min_duration_hours"],
            f"{name} duration {duration_hours:.3f} h is below minimum {spec['min_duration_hours']:.3f} h",
        ))

    raw_samples = _require_list(profile["memory_samples"], f"{label}.memory_samples")
    rss_series: list[tuple[float, float]] = []
    heap_series: list[tuple[float, float]] = []
    previous_timestamp: float | None = None
    for index, raw_sample in enumerate(raw_samples):
        sample_label = f"{label}.memory_samples[{index}]"
        sample = _require_dict(raw_sample, sample_label)
        _require_exact_keys(sample, MEMORY_SAMPLE_KEYS, sample_label)
        timestamp = _require_nonneg_number(sample["elapsed_seconds"], f"{sample_label}.elapsed_seconds")
        rss_mib = _require_nonneg_number(sample["rss_mib"], f"{sample_label}.rss_mib")
        heap_mib = _require_nonneg_number(sample["heap_mib"], f"{sample_label}.heap_mib")
        if previous_timestamp is not None and timestamp < previous_timestamp:
            raise InvalidInput(f"{sample_label}.elapsed_seconds: timestamps must be nondecreasing")
        previous_timestamp = timestamp
        rss_series.append((timestamp, rss_mib))
        heap_series.append((timestamp, heap_mib))

    reported_peak_rss: float | None = None
    if "peak_rss_mib" in profile:
        reported_peak_rss = _require_nonneg_number(profile["peak_rss_mib"], f"{label}.peak_rss_mib")
        if rss_series and reported_peak_rss < max(value for _, value in rss_series):
            raise InvalidInput(f"{label}.peak_rss_mib: cannot be less than sampled rss_mib maximum")

    sample_count = len(rss_series)
    sample_span_hours = (
        (rss_series[-1][0] - rss_series[0][0]) / 3600.0 if sample_count >= 2 else 0.0
    )
    if sample_count < spec["min_rss_samples"]:
        refusals.append(_refusal(
            "memory.insufficient_samples",
            name,
            "sample_count",
            sample_count,
            spec["min_rss_samples"],
            f"{name} recorded {sample_count} memory samples, below minimum {spec['min_rss_samples']}",
        ))
    if sample_span_hours < spec["min_sample_span_hours"]:
        refusals.append(_refusal(
            "memory.insufficient_sample_span",
            name,
            "sample_span_hours",
            sample_span_hours,
            spec["min_sample_span_hours"],
            f"{name} memory sample span {sample_span_hours:.3f} h is below minimum "
            f"{spec['min_sample_span_hours']:.3f} h",
        ))

    rss_slope: float | None = None
    heap_slope: float | None = None
    if sample_count >= 2 and sample_span_hours > 0.0:
        rss_slope = linear_regression_slope_per_hour(rss_series)
        heap_slope = linear_regression_slope_per_hour(heap_series)
        rss_limit = spec["memory"]["max_rss_growth_mib_per_hour"]
        heap_limit = spec["memory"]["max_heap_growth_mib_per_hour"]
        if rss_slope > rss_limit:
            refusals.append(_refusal(
                "memory.rss_growth_exceeded",
                name,
                "rss_growth_mib_per_hour",
                round(rss_slope, 6),
                rss_limit,
                f"{name} RSS growth slope {rss_slope:.3f} MiB/h exceeds limit {rss_limit:.3f} MiB/h",
            ))
        if heap_slope > heap_limit:
            refusals.append(_refusal(
                "memory.heap_growth_exceeded",
                name,
                "heap_growth_mib_per_hour",
                round(heap_slope, 6),
                heap_limit,
                f"{name} heap growth slope {heap_slope:.3f} MiB/h exceeds limit {heap_limit:.3f} MiB/h",
            ))

    peak_candidates = [value for _, value in rss_series]
    if reported_peak_rss is not None:
        peak_candidates.append(reported_peak_rss)
    peak_rss_mib = max(peak_candidates) if peak_candidates else None
    if peak_rss_mib is not None and peak_rss_mib > spec["memory"]["max_rss_mib"]:
        peak_limit = spec["memory"]["max_rss_mib"]
        refusals.append(_refusal(
            "memory.peak_rss_exceeded",
            name,
            "peak_rss_mib",
            peak_rss_mib,
            peak_limit,
            f"{name} peak RSS {peak_rss_mib:.3f} MiB exceeds cap {peak_limit:.3f} MiB",
        ))

    stability = _require_dict(profile["stability"], f"{label}.stability")
    _require_exact_keys(stability, STABILITY_RECORD_KEYS, f"{label}.stability")
    crashes = _require_nonneg_int(stability["crashes"], f"{label}.stability.crashes")
    hangs = _require_nonneg_int(stability["hangs"], f"{label}.stability.hangs")
    desyncs = _require_nonneg_int(stability["desyncs"], f"{label}.stability.desyncs")

    for field, observed, limit_key, code in (
        ("crashes", crashes, "max_crashes", "stability.crashes_exceeded"),
        ("hangs", hangs, "max_hangs", "stability.hangs_exceeded"),
        ("desyncs", desyncs, "max_desyncs", "stability.desyncs_exceeded"),
    ):
        limit = spec["stability"][limit_key]
        if observed > limit:
            refusals.append(_refusal(
                code,
                name,
                field,
                observed,
                limit,
                f"{name} recorded {observed} {field}, exceeding limit {limit}",
            ))

    frame_pacing = _require_dict(profile["frame_pacing"], f"{label}.frame_pacing")
    _require_exact_keys(frame_pacing, FRAME_PACING_KEYS, f"{label}.frame_pacing")
    p95 = _require_nonneg_number(frame_pacing["p95_frame_ms"], f"{label}.frame_pacing.p95_frame_ms")
    p99 = _require_nonneg_number(frame_pacing["p99_frame_ms"], f"{label}.frame_pacing.p99_frame_ms")
    max_hitch = _require_nonneg_number(frame_pacing["max_hitch_ms"], f"{label}.frame_pacing.max_hitch_ms")
    if not (p95 <= p99 <= max_hitch):
        raise InvalidInput(
            f"{label}.frame_pacing: expected p95_frame_ms <= p99_frame_ms <= max_hitch_ms"
        )

    for field, observed, code in (
        ("p95_frame_ms", p95, "frame_pacing.p95_exceeded"),
        ("p99_frame_ms", p99, "frame_pacing.p99_exceeded"),
        ("max_hitch_ms", max_hitch, "frame_pacing.max_hitch_exceeded"),
    ):
        limit = spec["frame_pacing"][field]
        if observed > limit:
            refusals.append(_refusal(
                code,
                name,
                field,
                observed,
                limit,
                f"{name} {field} {observed:.3f} ms exceeds limit {limit:.3f} ms",
            ))

    summary = {
        "present": True,
        "populated": populated,
        "duration_hours": duration_hours,
        "sample_count": sample_count,
        "sample_span_hours": round(sample_span_hours, 6),
        "rss_growth_mib_per_hour": round(rss_slope, 6) if rss_slope is not None else None,
        "heap_growth_mib_per_hour": round(heap_slope, 6) if heap_slope is not None else None,
        "peak_rss_mib": peak_rss_mib,
        "stability": {"crashes": crashes, "hangs": hangs, "desyncs": desyncs},
        "frame_pacing": {
            "p95_frame_ms": p95,
            "p99_frame_ms": p99,
            "max_hitch_ms": max_hitch,
        },
        "passed": len(refusals) == 0,
    }
    return summary, refusals


def _evaluate_signoff(
    signoff_obj: Any,
    spec: dict[str, Any],
    *,
    require_schema: bool,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    refusals: list[dict[str, Any]] = []
    if signoff_obj is None:
        refusals.append(_refusal(
            "signoff.missing",
            "owner_playtest_signoff",
            "owner_playtest_signoff",
            None,
            "required",
            "missing required owner playtest sign-off",
        ))
        return {
            "present": False,
            "owner": None,
            "recorded_at": None,
            "items": {},
            "passed": False,
        }, refusals

    signoff = _require_dict(signoff_obj, "owner_playtest_signoff")
    extra_keys = sorted(set(signoff.keys()) - SIGNOFF_RECORD_ALLOWED_KEYS)
    if extra_keys:
        raise InvalidInput(f"owner_playtest_signoff: unexpected keys {extra_keys}")
    if require_schema or "schema" in signoff:
        if signoff.get("schema") != SIGNOFF_SCHEMA:
            raise InvalidInput(
                f"owner_playtest_signoff.schema: expected {SIGNOFF_SCHEMA!r}, "
                f"got {signoff.get('schema')!r}"
            )

    owner = signoff.get("owner")
    recorded_at = signoff.get("recorded_at")
    if not isinstance(owner, str) or not owner.strip():
        refusals.append(_refusal(
            "signoff.incomplete_metadata",
            "owner_playtest_signoff",
            "owner",
            owner,
            "non-empty string",
            "owner playtest sign-off is missing a valid owner identifier",
        ))
    if not isinstance(recorded_at, str) or not recorded_at.strip():
        refusals.append(_refusal(
            "signoff.incomplete_metadata",
            "owner_playtest_signoff",
            "recorded_at",
            recorded_at,
            "non-empty string",
            "owner playtest sign-off is missing a recorded_at timestamp",
        ))

    raw_verdicts = signoff.get("verdicts")
    if raw_verdicts is None:
        refusals.append(_refusal(
            "signoff.missing_verdicts",
            "owner_playtest_signoff",
            "verdicts",
            None,
            "object",
            "owner playtest sign-off is missing verdicts",
        ))
        verdicts: dict[str, Any] = {}
    else:
        verdicts = _require_dict(raw_verdicts, "owner_playtest_signoff.verdicts")

    allowed_verdicts = set(spec["allowed_verdicts"])
    required_verdict = spec["required_verdict"]
    required_ids = {item["id"] for item in spec["required_items"]}
    item_summaries: dict[str, dict[str, Any]] = {}

    for unknown_id in sorted(set(verdicts.keys()) - required_ids):
        refusals.append(_refusal(
            "signoff.unknown_item",
            "owner_playtest_signoff",
            unknown_id,
            unknown_id,
            sorted(required_ids),
            f"owner playtest sign-off contains unknown checklist item '{unknown_id}'",
        ))

    for item in spec["required_items"]:
        item_id = item["id"]
        if item_id not in verdicts:
            refusals.append(_refusal(
                "signoff.missing_item",
                "owner_playtest_signoff",
                item_id,
                None,
                required_verdict,
                f"owner playtest sign-off is missing required item '{item_id}' ({item['category']})",
            ))
            item_summaries[item_id] = {
                "category": item["category"],
                "present": False,
                "verdict": None,
                "passed": False,
            }
            continue

        entry = _require_dict(verdicts[item_id], f"owner_playtest_signoff.verdicts.{item_id}")
        entry_extra = sorted(set(entry.keys()) - {"verdict", "notes"})
        if entry_extra:
            raise InvalidInput(
                f"owner_playtest_signoff.verdicts.{item_id}: unexpected keys {entry_extra}"
            )
        verdict = entry.get("verdict")
        notes = entry.get("notes")
        item_ok = True

        if not isinstance(verdict, str) or verdict not in allowed_verdicts:
            item_ok = False
            refusals.append(_refusal(
                "signoff.invalid_verdict",
                "owner_playtest_signoff",
                item_id,
                verdict,
                sorted(allowed_verdicts),
                f"owner playtest sign-off item '{item_id}' has invalid verdict {verdict!r}",
            ))
        elif verdict != required_verdict:
            item_ok = False
            refusals.append(_refusal(
                "signoff.verdict_failed",
                "owner_playtest_signoff",
                item_id,
                verdict,
                required_verdict,
                f"owner playtest sign-off item '{item_id}' ({item['category']}) verdict "
                f"is {verdict!r}, required {required_verdict!r}",
            ))

        if not isinstance(notes, str) or not notes.strip():
            item_ok = False
            refusals.append(_refusal(
                "signoff.missing_notes",
                "owner_playtest_signoff",
                item_id,
                notes,
                "non-empty string",
                f"owner playtest sign-off item '{item_id}' is missing observation notes",
            ))

        item_summaries[item_id] = {
            "category": item["category"],
            "present": True,
            "verdict": verdict if isinstance(verdict, str) else None,
            "passed": item_ok,
        }

    summary = {
        "present": True,
        "owner": owner if isinstance(owner, str) and owner.strip() else None,
        "recorded_at": recorded_at if isinstance(recorded_at, str) and recorded_at.strip() else None,
        "items": item_summaries,
        "passed": len(refusals) == 0,
    }
    return summary, refusals


def evaluate_soak(
    record: dict[str, Any],
    config: dict[str, Any],
    signoff: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Evaluate a recorded soak telemetry payload and owner sign-off against config."""
    normalized_config = validate_config(config)
    _require_dict(record, "record")
    extra_record_keys = sorted(set(record.keys()) - RECORD_ALLOWED_KEYS)
    if extra_record_keys:
        raise InvalidInput(f"record: unexpected keys {extra_record_keys}")
    if record.get("schema") != RECORD_SCHEMA:
        raise InvalidInput(
            f"record.schema: expected {RECORD_SCHEMA!r}, got {record.get('schema')!r}"
        )
    if "metadata" in record:
        _require_dict(record["metadata"], "record.metadata")

    raw_profiles = _require_dict(record.get("profiles"), "record.profiles")
    configured_profiles = normalized_config["profiles"]
    unknown_profiles = sorted(set(raw_profiles.keys()) - set(configured_profiles.keys()))
    if unknown_profiles:
        raise InvalidInput(f"record.profiles: unknown profile(s) {unknown_profiles}")

    if signoff is not None and "owner_playtest_signoff" in record:
        raise InvalidInput(
            "provide owner_playtest_signoff either inside the record or via --signoff, not both"
        )

    profile_results: dict[str, dict[str, Any]] = {}
    refusals: list[dict[str, Any]] = []

    for name, spec in configured_profiles.items():
        if name not in raw_profiles:
            if spec["required"]:
                refusals.append(_refusal(
                    "profile.missing",
                    name,
                    "profile",
                    None,
                    "required",
                    f"missing required soak profile '{name}'",
                ))
            profile_results[name] = {
                "present": False,
                "passed": not spec["required"],
            }
            continue
        summary, profile_refusals = _evaluate_profile(name, raw_profiles[name], spec)
        profile_results[name] = summary
        refusals.extend(profile_refusals)

    signoff_obj = signoff if signoff is not None else record.get("owner_playtest_signoff")
    signoff_summary, signoff_refusals = _evaluate_signoff(
        signoff_obj,
        normalized_config["owner_playtest_signoff"],
        require_schema=signoff is not None,
    )
    refusals.extend(signoff_refusals)

    return {
        "schema": REPORT_SCHEMA,
        "config_schema": normalized_config["schema"],
        "passed": len(refusals) == 0,
        "profiles": profile_results,
        "owner_playtest_signoff": signoff_summary,
        "refusals": refusals,
    }


def write_atomic(path: Path, payload: dict[str, Any]) -> None:
    rendered = json.dumps(payload, indent=2, allow_nan=False) + "\n"
    descriptor, temporary = tempfile.mkstemp(
        dir=path.parent, prefix=path.name + ".", suffix=".tmp"
    )
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(rendered)
        os.replace(temporary, path)
    except BaseException:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass
        raise


def _print_report(report: dict[str, Any]) -> None:
    status = "PASS" if report["passed"] else "FAIL"
    print(f"1.0 soak bar: {status}")
    for name, profile in report["profiles"].items():
        if not profile["present"]:
            print(f"  {name}: MISSING")
            continue
        rss_slope = (
            f"{profile['rss_growth_mib_per_hour']:.3f} MiB/h"
            if profile["rss_growth_mib_per_hour"] is not None
            else "n/a"
        )
        heap_slope = (
            f"{profile['heap_growth_mib_per_hour']:.3f} MiB/h"
            if profile["heap_growth_mib_per_hour"] is not None
            else "n/a"
        )
        peak = f"{profile['peak_rss_mib']:.1f} MiB" if profile["peak_rss_mib"] is not None else "n/a"
        pacing = profile["frame_pacing"]
        stability = profile["stability"]
        verdict = "PASS" if profile["passed"] else "FAIL"
        print(
            f"  {name}: {verdict} "
            f"(duration={profile['duration_hours']:.2f}h, rss_slope={rss_slope}, "
            f"heap_slope={heap_slope}, peak_rss={peak}, "
            f"crashes={stability['crashes']}, hangs={stability['hangs']}, desyncs={stability['desyncs']}, "
            f"p95={pacing['p95_frame_ms']:.1f}ms, p99={pacing['p99_frame_ms']:.1f}ms, "
            f"max_hitch={pacing['max_hitch_ms']:.1f}ms)"
        )
    signoff = report["owner_playtest_signoff"]
    signoff_verdict = "PASS" if signoff["passed"] else "FAIL"
    print(f"  owner_playtest_signoff: {signoff_verdict} (owner={signoff['owner'] or 'missing'})")
    if report["refusals"]:
        print("Refusals:")
        for entry in report["refusals"]:
            print(f"  [{entry['code']}] {entry['scope']}.{entry['metric']}: {entry['message']}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--check-config",
        action="store_true",
        help="validate the 1.0 soak bar threshold configuration",
    )
    mode.add_argument(
        "--evaluate",
        type=Path,
        metavar="RECORD_JSON",
        help="evaluate a recorded soak telemetry JSON against the soak bar config",
    )
    parser.add_argument(
        "--config",
        type=Path,
        default=DEFAULT_CONFIG_PATH,
        help="path to v1-soak-bar.json (default: config/v1-soak-bar.json)",
    )
    parser.add_argument(
        "--signoff",
        type=Path,
        help="optional standalone owner playtest sign-off JSON",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="print machine-readable JSON output to stdout",
    )
    parser.add_argument(
        "--json-out",
        type=Path,
        help="atomically write the structured evaluation report to a JSON file",
    )
    args = parser.parse_args(argv)

    try:
        config = validate_config(load_json(args.config))
        if args.check_config:
            if args.signoff is not None:
                raise InvalidInput("--signoff cannot be combined with --check-config")
            result = {
                "schema": CONFIG_SCHEMA,
                "valid": True,
                "profiles": sorted(config["profiles"].keys()),
                "required_signoff_items": [
                    item["id"] for item in config["owner_playtest_signoff"]["required_items"]
                ],
            }
            if args.json_out is not None:
                write_atomic(args.json_out, result)
            if args.json:
                print(json.dumps(result, indent=2, allow_nan=False))
            else:
                print(
                    f"1.0 soak bar config: PASS "
                    f"(profiles={', '.join(result['profiles'])}, "
                    f"signoff_items={', '.join(result['required_signoff_items'])})"
                )
            return 0

        record = load_json(args.evaluate)
        signoff = load_json(args.signoff) if args.signoff is not None else None
        report = evaluate_soak(record, config, signoff)
        if args.json_out is not None:
            write_atomic(args.json_out, report)
    except (OSError, ValueError, OverflowError, RecursionError) as exc:
        print(f"v1_soak_bar: {exc}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2, allow_nan=False))
    else:
        _print_report(report)
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
