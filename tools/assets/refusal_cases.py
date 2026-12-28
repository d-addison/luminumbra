#!/usr/bin/env python3
"""Run single-edit refusal cases. The CLI removes each required turntable view in turn."""

from __future__ import annotations

import argparse
from copy import deepcopy
from dataclasses import dataclass
import json
from pathlib import Path
import sys
from typing import Any, Callable, Iterable

if __package__:
    from . import kit_turntable
else:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import kit_turntable


REMOVE = object()


@dataclass(frozen=True)
class Case:
    """Remove or replace one existing field or list element in a JSON document."""

    path: tuple[str | int, ...]
    rule_id: str
    location: dict
    replacement: Any = REMOVE


def _same(left, right):
    """Compare JSON recursively without treating booleans as integer indices."""
    if type(left) is not type(right):
        return False
    if isinstance(left, dict):
        if {(type(k), k) for k in left} != {(type(k), k) for k in right}:
            return False
        return all(_same(value, right[key]) for key, value in left.items())
    if isinstance(left, (list, tuple)):
        return len(left) == len(right) and all(_same(a, b) for a, b in zip(left, right))
    return left == right


def _edit(node, path, replacement):
    # Copy each ancestor so even fixtures with shared subobjects change in one place.
    key, *rest = path
    if isinstance(node, list):
        if type(key) is not int or not 0 <= key < len(node):
            raise ValueError(f"invalid list index {key!r}")
    elif not isinstance(node, dict) or not isinstance(key, str) or key not in node:
        raise ValueError(f"missing field {key!r}")

    result = node.copy()
    if rest:
        result[key] = _edit(node[key], rest, replacement)
    elif replacement is REMOVE:
        del result[key]
    elif _same(node[key], replacement):
        raise ValueError("replacement leaves the input unchanged")
    else:
        result[key] = replacement
    return result


def _findings(check, document, label):
    try:
        findings = check(deepcopy(document))
    except Exception as error:
        raise ValueError(f"{label}: checker failed: {error}") from error
    if not isinstance(findings, list) or not all(isinstance(f, dict) for f in findings):
        raise ValueError(f"{label}: expected a list of structured findings, got {findings!r}")
    return deepcopy(findings)


def _matches(case, finding):
    return (
        finding.get("severity") == "error"
        and finding.get("rule_id") == case.rule_id
        and _same(finding.get("location"), case.location)
    )


def run_cases(good, check: Callable[[Any], list[dict]], cases: Iterable[Case]) -> list[dict]:
    """Require a clean baseline and exactly one error at each requested location.

    Supply a checker returning findings like validate_glb's (severity, rule_id,
    location and optional diagnostic fields). Each pair retains the full findings.
    """
    cases = list(cases)
    if not cases:
        raise ValueError("at least one refusal case is required")
    baseline = _findings(check, good, "baseline")
    if baseline:
        raise ValueError(f"broken baseline: {baseline!r}")

    pairs = []
    for index, case in enumerate(cases):
        if not isinstance(case, Case):
            raise ValueError(f"case {index}: expected a Case, got {case!r}")
        label = f"case {index} at {case.path!r}"
        if not isinstance(case.path, tuple) or not case.path:
            raise ValueError(f"{label}: expected a nonempty edit path")
        if not isinstance(case.rule_id, str) or not case.rule_id.strip():
            raise ValueError(f"{label}: expected a rule_id")
        if not isinstance(case.location, dict) or not any(
            value is not None for value in case.location.values()
        ):
            raise ValueError(f"{label}: expected a location")
        try:
            changed = _edit(good, case.path, case.replacement)
        except ValueError as error:
            raise ValueError(f"{label}: {error}") from error
        mutation = _findings(check, changed, label)
        expected = f"{case.rule_id} at {case.location!r}"
        if not mutation:
            raise ValueError(f"{label}: mutation accepted, expected {expected}")
        if len(mutation) != 1 or not _matches(case, mutation[0]):
            raise ValueError(f"{label}: expected only {expected}, got {mutation!r}")
        pairs.append({"path": list(case.path), "baseline": baseline, "mutation": mutation})
    return pairs


MISSING_VIEW = "turntable.missing_view"


def _location(view):
    rig, elevation, azimuth = view
    return {"rig": rig, "elevation": elevation, "azimuth": azimuth}


def turntable_findings(capture):
    """Translate only a confirmed single omission from the production frame check."""
    frames, size = capture["frames"], capture["width"]
    if type(size) is not int or size <= 0:
        raise ValueError("width must be a positive integer")
    if not isinstance(frames, list):
        raise ValueError("frames must be an array")
    for i, frame in enumerate(frames):
        if not isinstance(frame, dict):
            raise ValueError(f"frames[{i}] must be an object")
        for key, kind in (("rig", str), ("elevation", int), ("azimuth", int)):
            if type(frame.get(key)) is not kind:
                raise ValueError(f"frames[{i}].{key} must be {kind.__name__}")
    try:
        kit_turntable.check_frames(frames, size)
    except ValueError as error:
        if error.args != ("missing or incomparable turntable views",):
            raise
        # This error also covers duplicates and reordering. Infer the missing key
        # from the observed sequence, independently of the case's requested edit.
        views = kit_turntable.VIEWS
        actual = [(f["rig"], f["elevation"], f["azimuth"]) for f in frames]
        missing = [view for i, view in enumerate(views) if views[:i] + views[i + 1:] == actual]
        if len(missing) != 1:
            raise
        return [{"rule_id": MISSING_VIEW, "severity": "error", "location": _location(missing[0]),
                 "message": str(error)}]
    return []


def run_turntable(capture):
    """Use the ordered view contract and the metrics from one part.json or capture.json."""
    cases = (Case(("frames", i), MISSING_VIEW, _location(view))
             for i, view in enumerate(kit_turntable.VIEWS))
    return run_cases(capture, turntable_findings, cases)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="turntable part.json or capture.json")
    path = parser.parse_args(argv).capture
    try:
        capture = kit_turntable.contracts.parse_json(path.read_bytes())
        pairs = run_turntable(capture)
    except (OSError, ValueError) as error:
        print(f"{path}: {error}", file=sys.stderr)
        return 1
    print(json.dumps(pairs, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
