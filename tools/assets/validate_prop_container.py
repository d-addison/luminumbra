#!/usr/bin/env python3
"""Offline validator for the optional `container` object on placeable prop parts.

Mirrors the strict C++ parser (ParseContainerDefinition) and the JSON schema fragment in
docs/schemas/prop-container.v1.schema.json. Standard library only.

Usage: validate_prop_container.py KIT.json [KIT.json ...]
Exit status is 0 when every container object is valid, 1 otherwise.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path
from typing import Any

ID = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
TAG = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
NODE = re.compile(r"^[A-Za-z0-9_.:-]{1,64}$")

MAX_SLOTS = 64
MAX_TAGS = 16
MAX_SETTLE_TICKS = 120
MAX_ACCESS_RADIUS_MM = 10_000
MAX_LIMIT = 1 << 40

REQUIRED = ("slots", "max_mass_g", "max_volume_ml", "access")
OPTIONAL = ("allowed_tags", "denied_tags", "articulation", "settle_ticks", "cues", "lockable")
CUE_NAMES = ("open", "close", "refuse", "lock")


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _in_range(value: Any, low: int, high: int) -> bool:
    return _is_int(value) and low <= value <= high


def _unknown_or_missing(obj: Any, required: tuple[str, ...], optional: tuple[str, ...]) -> list[str]:
    if not isinstance(obj, dict):
        return ["must be an object"]
    problems = [f"missing key {key!r}" for key in required if key not in obj]
    problems += [f"unknown key {key!r}" for key in obj if key not in required and key not in optional]
    return problems


def _tags(value: Any, label: str, errors: list[str]) -> list[str]:
    if not isinstance(value, list) or len(value) > MAX_TAGS:
        errors.append(f"{label} must be an array of at most {MAX_TAGS} tags")
        return []
    if not all(isinstance(tag, str) and TAG.fullmatch(tag) for tag in value):
        errors.append(f"{label} entries must match {TAG.pattern}")
        return []
    if len(set(value)) != len(value):
        errors.append(f"{label} entries must be unique")
    return list(value)


def validate_container(obj: Any) -> list[str]:
    """Return a list of problems; an empty list means the container object is valid."""
    problems = _unknown_or_missing(obj, REQUIRED, OPTIONAL)
    if problems:
        return problems
    errors: list[str] = []
    if not _in_range(obj["slots"], 1, MAX_SLOTS):
        errors.append(f"slots must be an integer in 1..{MAX_SLOTS}")
    for key in ("max_mass_g", "max_volume_ml"):
        if not _in_range(obj[key], 1, MAX_LIMIT):
            errors.append(f"{key} must be an integer in 1..2^40")
    access = obj["access"]
    access_problems = _unknown_or_missing(access, ("frame",), ("radius_mm",))
    if access_problems:
        errors.extend(f"access: {p}" for p in access_problems)
    else:
        if not (isinstance(access["frame"], str) and NODE.fullmatch(access["frame"])):
            errors.append(f"access.frame must match {NODE.pattern}")
        if "radius_mm" in access and not _in_range(access["radius_mm"], 1, MAX_ACCESS_RADIUS_MM):
            errors.append(f"access.radius_mm must be an integer in 1..{MAX_ACCESS_RADIUS_MM}")
    allowed = _tags(obj["allowed_tags"], "allowed_tags", errors) if "allowed_tags" in obj else []
    denied = _tags(obj["denied_tags"], "denied_tags", errors) if "denied_tags" in obj else []
    both = sorted(set(allowed) & set(denied))
    if both:
        errors.append(f"tags both allowed and denied: {', '.join(both)}")
    articulation = obj.get("articulation")
    if "articulation" in obj and not (isinstance(articulation, str) and NODE.fullmatch(articulation)):
        errors.append(f"articulation must be a plain node name matching {NODE.pattern}")
    settle_nonzero = False
    if "settle_ticks" in obj:
        settle = obj["settle_ticks"]
        settle_problems = _unknown_or_missing(settle, (), ("open", "close"))
        if settle_problems:
            errors.extend(f"settle_ticks: {p}" for p in settle_problems)
        else:
            for key, value in settle.items():
                if not _in_range(value, 0, MAX_SETTLE_TICKS):
                    errors.append(f"settle_ticks.{key} must be an integer in 0..{MAX_SETTLE_TICKS}")
                elif value:
                    settle_nonzero = True
    if settle_nonzero and "articulation" not in obj:
        errors.append("settle_ticks need an articulation node to settle")
    if "cues" in obj:
        cues = obj["cues"]
        cue_problems = _unknown_or_missing(cues, (), CUE_NAMES)
        if cue_problems:
            errors.extend(f"cues: {p}" for p in cue_problems)
        else:
            for name, cue in cues.items():
                cue_problems = _unknown_or_missing(cue, (), ("event", "fallback"))
                if cue_problems:
                    errors.extend(f"cues.{name}: {p}" for p in cue_problems)
                    continue
                for field, value in cue.items():
                    if not (isinstance(value, str) and ID.fullmatch(value)):
                        errors.append(f"cues.{name}.{field} must match {ID.pattern}")
    if "lockable" in obj and not isinstance(obj["lockable"], bool):
        errors.append("lockable must be a boolean")
    return errors


def validate_kit(kit: Any) -> list[str]:
    """Validate every `container` object in a kit snippet with a `parts` array."""
    if not isinstance(kit, dict) or not isinstance(kit.get("parts"), list):
        return ["kit has no parts array"]
    errors: list[str] = []
    seen: set[str] = set()
    for index, part in enumerate(kit["parts"]):
        if not isinstance(part, dict) or not isinstance(part.get("id"), str):
            errors.append(f"parts[{index}]: part has no string id")
            continue
        part_id = part["id"]
        if "container" not in part:
            continue
        if not ID.fullmatch(part_id):
            errors.append(f"{part_id}: part id must match {ID.pattern}")
        if part_id in seen:
            errors.append(f"{part_id}: duplicate part id")
        seen.add(part_id)
        errors.extend(f"{part_id}: {problem}" for problem in validate_container(part["container"]))
    return errors


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def validate_file(path: Path) -> list[str]:
    try:
        kit = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_reject_duplicate_keys)
    except (OSError, ValueError) as error:
        return [f"cannot read kit: {error}"]
    return validate_kit(kit)


def main(argv: list[str]) -> int:
    if not argv:
        print(__doc__, file=sys.stderr)
        return 2
    failed = False
    for name in argv:
        for problem in validate_file(Path(name)):
            failed = True
            print(f"{name}: {problem}", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
