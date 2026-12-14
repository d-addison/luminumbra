#!/usr/bin/env python3
"""Validate two process captures of world-anchored storm continuation.

Snapshot keys and tolerances mirror core/scenarios/StormReloadEvidence.cpp/.h.
Storage directory IDs are diagnostic only: state-only client reload creates
another directory ID while restoring the same resolved world and simulation identity.
"""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import stat
import struct
import sys

SCHEMA = "luminumbra.storm_reload_phase.v1"
POSITION_TOLERANCE = 0.05  # Metres; 90 binary32 steps plus evolving wind advection.
VELOCITY_TOLERANCE = 1e-6  # Metres per second; decoded binary32 velocity.
INTENSITY_TOLERANCE = 1e-7  # Unit envelope; binary32 division.
WIND_TOLERANCE = 1e-5  # Metres per second; sampled wind.
WEATHER_TOLERANCE = 1e-6  # Unit precipitation and storm sample values.
AETHER_TOLERANCE = 1e-6  # Unit aether sample value.
TOLERANCES = dict(position=POSITION_TOLERANCE, velocity=VELOCITY_TOLERANCE,
                  intensity=INTENSITY_TOLERANCE, wind=WIND_TOLERANCE,
                  weather=WEATHER_TOLERANCE, aether=AETHER_TOLERANCE)
REQUIRED_KEYS = frozenset(("simulation_tick", "world_seed", "world_type", "world_id", "world_identity", "ambient_anchor",
                           "storms", "strikes", "page_count", "fields_digest", "owner_digests",
                           "subhashes", "probes"))
WORLD_IDENTITY_KEYS = frozenset(("preset_content_hash", "system_config_identity",
                                  "resolved_seed", "seed_conversion_version"))
SUBHASH_KEYS = frozenset(("regional_wind", "regional_weather", "regional_aether",
                         "aether_state", "weather_system"))
FLOAT_FIELDS = ("center_x", "center_z", "velocity_x", "velocity_z", "intensity")
STORM_KEYS = frozenset(("owner", "spawn_tick", "seed_salt", "lifetime_ticks", "active_age",
                        *FLOAT_FIELDS))
STRIKE_KEYS = frozenset(("owner", "strike_tick", "world_x", "world_z", "magnitude",
                         "storm_salt", "active_age"))
# Production field limits bound each diagnostic list. The file cap also bounds
# parser work before structural validation; captures contain no terrain payload.
MAX_RECORDS = 65536
MAX_ARTIFACT_BYTES = 128 * 1024 * 1024
SPAWN_EPOCH_TICKS = 81000
MAX_RESUME_TICKS = 120


def _require(condition, detail):
    if not condition:
        raise ValueError(detail)


def _keys(value, keys, detail):
    _require(isinstance(value, dict) and len(value) == len(keys) and set(value) == set(keys), detail)


def _integer(value, maximum=(1 << 64) - 1, minimum=0):
    return type(value) is int and minimum <= value <= maximum


def _number(value):
    return type(value) in (int, float) and abs(value) <= sys.float_info.max and math.isfinite(value)


def _vector(value, length):
    return isinstance(value, list) and len(value) == length and all(_number(v) for v in value)


def _owner(value):
    return isinstance(value, list) and len(value) == 2 and all(
        _integer(v, 32767, -32768) for v in value)


def _float_pair(value):
    _keys(value, ("bits", "value"), "float bits/value required")
    _require(_integer(value["bits"], (1 << 32) - 1) and _number(value["value"]),
             "invalid binary32 value")
    decoded = struct.unpack("<f", struct.pack("<I", value["bits"]))[0]
    _require(math.isfinite(decoded), "nonfinite binary32 bits")


def _snapshot(value):
    _keys(value, REQUIRED_KEYS, "snapshot keys differ from REQUIRED_KEYS")
    _require(_integer(value["simulation_tick"]), "invalid simulation_tick")
    _require(isinstance(value["world_seed"], str), "invalid world_seed")
    for key in ("world_type", "fields_digest"):
        _require(isinstance(value[key], str) and bool(value[key]), "invalid " + key)
    _require(isinstance(value["world_id"], str), "invalid world_id")
    identity = value["world_identity"]
    _keys(identity, WORLD_IDENTITY_KEYS, "invalid world_identity")
    for key in ("preset_content_hash", "system_config_identity"):
        _require(isinstance(identity[key], str) and bool(identity[key]), "invalid identity " + key)
    for key in ("resolved_seed", "seed_conversion_version"):
        _require(_integer(identity[key], (1 << 32) - 1), "invalid identity " + key)
    _require(_integer(value["page_count"], 16384), "invalid page_count")
    anchor = value["ambient_anchor"]
    _keys(anchor, ("position", "owner"), "invalid ambient_anchor")
    _require(_vector(anchor["position"], 3) and _owner(anchor["owner"]), "invalid anchor position")
    for key, limit in (("storms", MAX_RECORDS), ("strikes", MAX_RECORDS),
                       ("owner_digests", MAX_RECORDS), ("probes", MAX_RECORDS + 4)):
        _require(isinstance(value[key], list) and len(value[key]) <= limit, "invalid " + key)
    identities = set()
    for storm in value["storms"]:
        _keys(storm, STORM_KEYS, "invalid storm keys")
        _require(_owner(storm["owner"]), "invalid storm owner")
        for key in ("spawn_tick", "seed_salt", "lifetime_ticks", "active_age"):
            _require(_integer(storm[key], (1 << (64 if key == "spawn_tick" else 32)) - 1),
                     "invalid storm " + key)
        _require(0 <= storm["active_age"] < storm["lifetime_ticks"], "invalid storm lifetime/age")
        for key in FLOAT_FIELDS:
            _float_pair(storm[key])
        identity = (storm["spawn_tick"], storm["seed_salt"])
        _require(identity not in identities, "duplicate storm identity")
        identities.add(identity)
    for strike in value["strikes"]:
        _keys(strike, STRIKE_KEYS, "invalid strike keys")
        _require(_owner(strike["owner"]), "invalid strike owner")
        for key in ("strike_tick", "storm_salt", "active_age"):
            _require(_integer(strike[key], (1 << (64 if key == "strike_tick" else 32)) - 1),
                     "invalid strike " + key)
        for key in ("world_x", "world_z", "magnitude"):
            _float_pair(strike[key])
    owners = set()
    for entry in value["owner_digests"]:
        _keys(entry, ("owner", "digest"), "invalid owner digest")
        _require(_owner(entry["owner"]) and isinstance(entry["digest"], str) and
                 bool(entry["digest"]), "invalid owner digest")
        identity = tuple(entry["owner"])
        _require(identity not in owners, "duplicate owner digest")
        owners.add(identity)
    _keys(value["subhashes"], SUBHASH_KEYS, "invalid subhashes")
    _require(all(isinstance(v, str) for v in value["subhashes"].values()), "invalid subhash value")
    _require(len(value["probes"]) == len(value["storms"]) + 4, "invalid probe count")
    for probe in value["probes"]:
        _keys(probe, ("position", "wind", "weather", "aether"), "invalid probe keys")
        _require(_vector(probe["position"], 3) and _vector(probe["wind"], 2) and
                 _number(probe["aether"]), "invalid probe values")
        weather = probe["weather"]
        _keys(weather, ("category", "precip_intensity", "storm_intensity", "wind"),
              "invalid weather keys")
        _require(_integer(weather["category"], 255) and _vector(weather["wind"], 2) and
                 all(_number(weather[k]) for k in ("precip_intensity", "storm_intensity")),
                 "invalid weather values")


def _artifact(value, phase):
    _keys(value, ("schema", "phase", "passed", "failure_reason", "timestamp_utc",
                  "session_dir_name", "resume_ticks", "captures", "tolerances"),
          "invalid artifact keys")
    _require(value["schema"] == SCHEMA and value["phase"] == phase, "invalid schema/phase")
    _require(type(value["passed"]) is bool and isinstance(value["failure_reason"], str),
             "invalid phase result")
    _require(isinstance(value["timestamp_utc"], str) and bool(value["timestamp_utc"]),
             "invalid timestamp_utc")
    name = value["session_dir_name"]
    _require(isinstance(name, str) and name not in ("", ".", "..") and
             not any(character in name for character in "/\\:"), "invalid session_dir_name")
    _require(_integer(value["resume_ticks"], MAX_RESUME_TICKS, 1), "invalid resume_ticks")
    _tolerances(value["tolerances"], complete=True)
    captures = ("at_save", "after_continuation") if phase == "save" else ("at_load", "after_resume")
    _keys(value["captures"], captures, "invalid captures")
    for snapshot in value["captures"].values():
        _snapshot(snapshot)


def _tolerances(overrides, complete=False):
    _require(isinstance(overrides, dict) and len(overrides) <= len(TOLERANCES) and set(overrides) <= set(TOLERANCES),
             "unknown tolerance")
    if complete:
        _require(set(overrides) == set(TOLERANCES), "incomplete tolerances")
    _require(all(_number(value) and value >= 0 for value in overrides.values()),
             "tolerance must be finite and nonnegative")
    return dict(TOLERANCES, **overrides)


def _close(left, right, tolerance):
    return abs(left - right) <= tolerance


def _vector_close(left, right, tolerance):
    return len(left) == len(right) and all(_close(a, b, tolerance) for a, b in zip(left, right))


def _probes_close(left, right, tolerances, exact):
    if len(left) != len(right):
        return False
    for probe, other in zip(left, right):
        weather, other_weather = probe["weather"], other["weather"]
        if (not _vector_close(probe["position"], other["position"],
                              0 if exact else tolerances["position"]) or
                not _vector_close(probe["wind"], other["wind"], tolerances["wind"]) or
                weather["category"] != other_weather["category"] or
                not _vector_close(weather["wind"], other_weather["wind"], tolerances["wind"]) or
                not all(_close(weather[k], other_weather[k], tolerances["weather"])
                        for k in ("precip_intensity", "storm_intensity")) or
                not _close(probe["aether"], other["aether"], tolerances["aether"])):
            return False
    return True


def _float_close(left, right, tolerance, exact):
    consistent = all(struct.unpack("<f", struct.pack("<I", item["bits"]))[0] ==
                     item["value"] for item in (left, right))
    return (consistent and (not exact or left["bits"] == right["bits"]) and
            _close(left["value"], right["value"], tolerance))


def _storm_close(left, right, tolerances, exact):
    for key in STORM_KEYS:
        if key not in FLOAT_FIELDS:
            if left[key] != right[key]:
                return False
        else:
            tolerance = tolerances["intensity" if key == "intensity" else
                                   "velocity" if key.startswith("velocity") else "position"]
            if not _float_close(left[key], right[key], tolerance, exact):
                return False
    return True


def _strikes_close(left, right, tolerances, exact):
    if len(left) != len(right):
        return False
    for strike, other in zip(left, right):
        for key in STRIKE_KEYS:
            if key in ("world_x", "world_z", "magnitude"):
                tolerance = tolerances["intensity" if key == "magnitude" else "position"]
                if not _float_close(strike[key], other[key], tolerance, exact):
                    return False
            elif strike[key] != other[key]:
                return False
    return True


def compare_snapshots(expected, actual, tolerances, *, exact=True):
    """Keep stored bits/probe positions exact at load; tolerate continuation drift."""
    failures = []
    def check(matches, name):
        if not matches:
            failures.append(name)
    check(all(expected[k] == actual[k] for k in ("world_seed", "world_type", "world_identity")), "world_identity_changed")
    check(expected["simulation_tick"] == actual["simulation_tick"], "simulation_tick_changed")
    check(expected["ambient_anchor"] == actual["ambient_anchor"], "anchor_changed")
    storms, others = expected["storms"], actual["storms"]
    if storms and not others:
        failures.append("storm_missing_after_reload")
    else:
        reseeded, reset, changed = len(storms) != len(others), False, False
        for storm, other in zip(storms, others):
            identity_changed = any(storm[k] != other[k] for k in ("spawn_tick", "seed_salt"))
            age_reset = other["active_age"] < storm["active_age"]
            reseeded |= identity_changed
            reset |= age_reset
            changed |= not identity_changed and not age_reset and not _storm_close(storm, other, tolerances, exact)
        check(not reseeded, "storm_reseeded")
        check(not reset, "storm_reset")
        check(not changed, "storm_state_changed")
    check(_strikes_close(expected["strikes"], actual["strikes"], tolerances, exact), "strike_changed")
    check(all(expected[k] == actual[k] for k in ("page_count", "fields_digest", "owner_digests")),
          "page_digest_changed")
    for key in sorted(SUBHASH_KEYS):
        check(expected["subhashes"][key] == actual["subhashes"][key], "subhash_changed:" + key)
    check(_probes_close(expected["probes"], actual["probes"], tolerances, exact), "probe_changed")
    return failures


def _resumed(initial, continued, ticks, tolerances):
    if continued["simulation_tick"] != initial["simulation_tick"] + ticks:
        return False
    if (initial["ambient_anchor"] != continued["ambient_anchor"] or
            any(initial[k] != continued[k] for k in ("world_seed", "world_type", "world_id", "world_identity"))):
        return False
    storms = {(s["spawn_tick"], s["seed_salt"]): s for s in initial["storms"]}
    others = {(s["spawn_tick"], s["seed_salt"]): s for s in continued["storms"]}
    if storms.keys() != others.keys():
        return False
    for identity, storm in storms.items():
        other = others[identity]
        age, lifetime = other["active_age"], other["lifetime_ticks"]
        if (lifetime != storm["lifetime_ticks"] or age != storm["active_age"] + ticks or
                not _close(other["intensity"]["value"],
                           min(1.0, min(age, lifetime - age) / SPAWN_EPOCH_TICKS),
                           tolerances["intensity"])):
            return False
        for axis in ("x", "z"):
            predicted = storm["center_" + axis]["value"] + storm["velocity_" + axis]["value"] * ticks / 30
            if not _close(other["center_" + axis]["value"], predicted, tolerances["position"]):
                return False
    return True


def validate(save_artifact, load_artifact, tolerances=None) -> list[str]:
    """Return named discontinuities; malformed evidence raises ValueError.

    Artifact tolerances describe the producer; only explicit caller overrides
    change acceptance, so an artifact cannot silently grant itself a wider bound.
    """
    bounds = _tolerances({} if tolerances is None else tolerances)
    _artifact(save_artifact, "save")
    _artifact(load_artifact, "load")
    failures = []
    if not all(a["passed"] and not a["failure_reason"] for a in (save_artifact, load_artifact)):
        failures.append("phase_failed")
    if save_artifact["resume_ticks"] != load_artifact["resume_ticks"]:
        failures.append("resume_diverged")
    saved, control = (save_artifact["captures"][k] for k in ("at_save", "after_continuation"))
    loaded, resumed = (load_artifact["captures"][k] for k in ("at_load", "after_resume"))
    if not saved["storms"] or any(s["active_age"] == 0 or s["intensity"]["value"] <= 0
                                 for s in saved["storms"]):
        failures.append("storm_inactive_at_save")
    reload_failures = compare_snapshots(saved, loaded, bounds)
    failures.extend(reload_failures)
    ticks = save_artifact["resume_ticks"]
    if (compare_snapshots(control, resumed, bounds, exact=False) or
            not _resumed(saved, control, ticks, bounds) or
            (not reload_failures and not _resumed(loaded, resumed, ticks, bounds))):
        failures.append("resume_diverged")
    return [name + ": discontinuity in captured state" for name in dict.fromkeys(failures)]


def _read(path):
    # Open once, refuse devices/FIFOs on that descriptor, and cap the actual read.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, "rb") as source:
        information = os.fstat(source.fileno())
        _require(stat.S_ISREG(information.st_mode), "artifact must be a regular file")
        _require(0 <= information.st_size <= MAX_ARTIFACT_BYTES, "artifact exceeds byte limit")
        payload = source.read(MAX_ARTIFACT_BYTES + 1)
    _require(len(payload) <= MAX_ARTIFACT_BYTES, "artifact exceeds byte limit")
    try:
        return json.loads(payload)
    except (UnicodeError, json.JSONDecodeError, RecursionError) as error:
        raise ValueError("artifact is not valid JSON") from error


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("save", type=Path)
    parser.add_argument("load", type=Path)
    parser.add_argument("--tolerance", action="append", default=[], metavar="NAME=VALUE")
    args = parser.parse_args(argv)
    try:
        overrides = {}
        for option in args.tolerance:
            name, value = option.split("=", 1)
            _require(name not in overrides, "duplicate tolerance")
            overrides[name] = float(value)
        _tolerances(overrides)
        failures = validate(_read(args.save), _read(args.load), overrides)
    except (ValueError, OSError, RecursionError) as error:
        failures = ["artifact_invalid: " + str(error)]
    if failures:
        for failure in failures:
            print("STORM_RELOAD FAIL " + failure)
        return 1
    print("STORM_RELOAD OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
