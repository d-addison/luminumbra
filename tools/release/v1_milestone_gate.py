#!/usr/bin/env python3
"""Automate the 1.0 milestone gate, RC cadence validation, release notes, and patch dry-run planning."""

from __future__ import annotations

import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import stat
import sys
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_release_gates as release


# Canonical prerequisite milestones required before cutting 1.0.0.
REQUIRED_MILESTONES: tuple[str, ...] = (
    "v0.3.3",
    "v0.3.4",
    "v0.3.5",
    "v0.4.0",
    "v0.4.5",
    "v0.5.0",
    "v0.6.0",
    "v0.7.0",
    "v0.8.0",
    "v0.9.0",
    "Body controller A",
    "Body controller B",
)

REQUIRED_RC_GATES = release.required_gate_ids("1.0.0")

CATEGORY_ORDER: tuple[str, ...] = (
    "Breaking",
    "Features",
    "Fixes",
    "Performance",
    "Tooling",
    "Documentation",
)
_CANONICAL_CATEGORIES: dict[str, str] = {name.casefold(): name for name in CATEGORY_ORDER}
_MILESTONE_RANK: dict[str, int] = {name: index for index, name in enumerate(REQUIRED_MILESTONES)}
_CATEGORY_RANK: dict[str, int] = {name: index for index, name in enumerate(CATEGORY_ORDER)}

MAX_JSON_BYTES = 16 * 1024 * 1024
MAX_JSON_DEPTH = 32
NOTES_BODY_LIMIT = 125_000

_PLACEHOLDER_VALUES = frozenset({"tbd", "todo", "pending", "none", "n/a", "na", "null", "unknown"})
_ALLOWED_WAIVER_KEYS = frozenset({"owner_approval", "rationale", "approved_at", "milestone", "evidence"})
_ALLOWED_MILESTONE_TOP_KEYS = frozenset({"schema_version", "captured_at", "milestones", "exceptions", "waivers"})
_ALLOWED_RC_TOP_KEYS = frozenset(
    {"schema_version", "target_version", "version", "commit", "previous_tags", "blockers", "gate_receipts", "gates"}
)
_ALLOWED_NOTES_TOP_KEYS = frozenset({"schema_version", "version", "release_date", "compatibility", "changes"})
_ALLOWED_SEVERITIES = frozenset({"P0", "P1", "P2", "P3"})
_BLOCKING_SEVERITIES = frozenset({"P0", "P1"})
_GREEN_GATE_STATUSES = frozenset({"pass", "passed"})

_SHA_RE = re.compile(r"^[0-9a-fA-F]{40}$")
_CORE_SEMVER_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
_CLEAN_FINAL_TAG_RE = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
_RC_OR_FINAL_RE = re.compile(
    r"^v?((?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*))(?:-(rc\.([1-9][0-9]*)))?$"
)
_ISO_DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
_ISO_DATETIME_RE = re.compile(
    r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(?:\.(\d{1,6}))?(Z|[+-]\d{2}:\d{2})$"
)

_MILESTONE_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = tuple(
    (
        name,
        re.compile(
            r"^" + re.escape(name) + r"(?:$|\s*[:\u2014\u2013]|\s+-\s+|\s+)"
        ),
    )
    for name in REQUIRED_MILESTONES
)


class GateError(ValueError):
    """Raised when a milestone, RC, release-notes, or patch-plan contract is violated."""


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise GateError(message)


def _unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        _require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def _reject_constant(value: str) -> None:
    raise GateError(f"invalid JSON constant: {value}")


def _decode_bounded_json(data: bytes) -> Any:
    _require(len(data) <= MAX_JSON_BYTES, "JSON input exceeds size limit")
    depth = 0
    quoted = False
    escaped = False
    for byte in data:
        if quoted:
            if escaped:
                escaped = False
            elif byte == 92:
                escaped = True
            elif byte == 34:
                quoted = False
        elif byte == 34:
            quoted = True
        elif byte in (91, 123):
            depth += 1
            _require(depth <= MAX_JSON_DEPTH, "JSON input exceeds nesting limit")
        elif byte in (93, 125):
            depth -= 1
    try:
        text = data.decode("utf-8")
    except UnicodeError as error:
        raise GateError(f"invalid UTF-8 JSON input: {error}") from error
    try:
        return json.loads(
            text,
            object_pairs_hook=_unique_object,
            parse_constant=_reject_constant,
        )
    except (ValueError, RecursionError) as error:
        raise GateError(f"invalid JSON input: {error}") from error


def read_json_file(path: Path) -> Any:
    """Read a bounded regular JSON file without following symlinks."""
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_BINARY", 0)
    try:
        descriptor = os.open(path, flags)
    except OSError as error:
        raise GateError(f"cannot open {path}: {error}") from error
    with os.fdopen(descriptor, "rb") as stream:
        info = os.fstat(stream.fileno())
        _require(stat.S_ISREG(info.st_mode), f"input is not a regular file: {path}")
        raw = stream.read(MAX_JSON_BYTES + 1)
    return _decode_bounded_json(raw)


def _is_exact_int(value: Any) -> bool:
    return type(value) is int


def _validate_non_empty_text(value: Any, field: str, *, reject_placeholders: bool = False) -> str:
    _require(type(value) is str and bool(value.strip()), f"{field} must be a non-empty string")
    stripped = value.strip()
    if reject_placeholders:
        _require(
            stripped.casefold() not in _PLACEHOLDER_VALUES,
            f"{field} must not be a placeholder value: {stripped!r}",
        )
    return stripped


def _validate_iso_date_or_timestamp(value: Any, field: str) -> str:
    text = _validate_non_empty_text(value, field)
    if _ISO_DATE_RE.fullmatch(text):
        try:
            datetime.strptime(text, "%Y-%m-%d")
        except ValueError as error:
            raise GateError(f"{field} is not a valid calendar date: {text!r}") from error
        return text
    match = _ISO_DATETIME_RE.fullmatch(text)
    if match is not None:
        base, frac, tz = match.groups()
        frac_part = f".{frac.ljust(6, '0')}" if frac is not None else ""
        tz_part = "+00:00" if tz == "Z" else tz
        try:
            datetime.fromisoformat(f"{base}{frac_part}{tz_part}")
        except ValueError as error:
            raise GateError(f"{field} is not a valid ISO-8601 timestamp: {text!r}") from error
        return text
    raise GateError(
        f"{field} must be an ISO-8601 date (YYYY-MM-DD) or UTC/offset timestamp: {text!r}"
    )


def match_required_milestone(title: str) -> str | None:
    """Resolve a milestone title to its canonical required milestone name, or None."""
    cleaned = title.strip()
    for canonical, pattern in _MILESTONE_PATTERNS:
        if pattern.match(cleaned):
            return canonical
    return None


def validate_waiver(waiver: Any, milestone_name: str) -> dict[str, str]:
    """Validate an owner exception waiver record."""
    _require(type(waiver) is dict, f"waiver for {milestone_name} must be a JSON object")
    unknown = sorted(set(waiver) - _ALLOWED_WAIVER_KEYS)
    _require(not unknown, f"waiver for {milestone_name} contains unknown fields: {', '.join(unknown)}")
    if "milestone" in waiver and waiver["milestone"] is not None:
        waiver_target = _validate_non_empty_text(
            waiver["milestone"],
            f"waiver for {milestone_name} milestone",
        )
        _require(
            match_required_milestone(waiver_target) == milestone_name,
            f"waiver milestone {waiver_target!r} does not match {milestone_name!r}",
        )
    owner_approval = _validate_non_empty_text(
        waiver.get("owner_approval"),
        f"waiver for {milestone_name} owner_approval",
        reject_placeholders=True,
    )
    rationale = _validate_non_empty_text(
        waiver.get("rationale"),
        f"waiver for {milestone_name} rationale",
        reject_placeholders=True,
    )
    approved_at = _validate_iso_date_or_timestamp(
        waiver.get("approved_at"),
        f"waiver for {milestone_name} approved_at",
    )
    record = {
        "owner_approval": owner_approval,
        "rationale": rationale,
        "approved_at": approved_at,
    }
    if "evidence" in waiver and waiver["evidence"] is not None:
        record["evidence"] = _validate_non_empty_text(
            waiver["evidence"],
            f"waiver for {milestone_name} evidence",
            reject_placeholders=True,
        )
    return record


def _extract_top_level_waivers(snapshot: dict[str, Any]) -> dict[str, dict[str, str]]:
    raw_exceptions = snapshot.get("exceptions")
    raw_waivers = snapshot.get("waivers")
    _require(
        not (raw_exceptions is not None and raw_waivers is not None),
        "milestone snapshot must not define both 'exceptions' and 'waivers'",
    )
    container = raw_exceptions if raw_exceptions is not None else raw_waivers
    if container is None:
        return {}
    waivers: dict[str, dict[str, str]] = {}
    if type(container) is dict:
        for raw_key, raw_waiver in container.items():
            _require(type(raw_key) is str and bool(raw_key.strip()), "waiver map keys must be non-empty strings")
            canonical = match_required_milestone(raw_key)
            _require(canonical is not None, f"waiver references unknown milestone: {raw_key!r}")
            _require(canonical not in waivers, f"duplicate waiver for milestone {canonical}")
            waivers[canonical] = validate_waiver(raw_waiver, canonical)
        return waivers
    if type(container) is list:
        for index, raw_waiver in enumerate(container):
            _require(type(raw_waiver) is dict, f"exceptions[{index}] must be a JSON object")
            raw_name = raw_waiver.get("milestone")
            _require(type(raw_name) is str and bool(raw_name.strip()), f"exceptions[{index}].milestone must be a non-empty string")
            canonical = match_required_milestone(raw_name)
            _require(canonical is not None, f"exceptions[{index}] references unknown milestone: {raw_name!r}")
            _require(canonical not in waivers, f"duplicate waiver for milestone {canonical}")
            waivers[canonical] = validate_waiver(raw_waiver, canonical)
        return waivers
    raise GateError("milestone snapshot exceptions/waivers must be a JSON object or array")


def validate_milestones(snapshot: Any) -> dict[str, Any]:
    """Validate that every prerequisite milestone through v0.9.0 is closed with 0 open issues or validly waived."""
    if type(snapshot) is list:
        raw_milestones = snapshot
        waivers: dict[str, dict[str, str]] = {}
    elif type(snapshot) is dict:
        unknown = sorted(set(snapshot) - _ALLOWED_MILESTONE_TOP_KEYS)
        _require(not unknown, f"milestone snapshot contains unknown top-level fields: {', '.join(unknown)}")
        raw_milestones = snapshot.get("milestones")
        _require(type(raw_milestones) is list, "milestone snapshot 'milestones' must be a list")
        waivers = _extract_top_level_waivers(snapshot)
    else:
        raise GateError("milestone snapshot must be a JSON object or array")

    found: dict[str, dict[str, Any]] = {}
    inline_waivers: dict[str, dict[str, str]] = {}
    for index, entry in enumerate(raw_milestones):
        _require(type(entry) is dict, f"milestones[{index}] must be a JSON object")
        title = _validate_non_empty_text(entry.get("title"), f"milestones[{index}].title")
        state = entry.get("state")
        _require(state in ("open", "closed"), f"milestones[{index}].state must be 'open' or 'closed'")
        open_issues = entry.get("open_issues")
        _require(
            _is_exact_int(open_issues) and open_issues >= 0,
            f"milestones[{index}].open_issues must be a non-negative integer",
        )
        if "closed_issues" in entry and entry["closed_issues"] is not None:
            _require(
                _is_exact_int(entry["closed_issues"]) and entry["closed_issues"] >= 0,
                f"milestones[{index}].closed_issues must be a non-negative integer",
            )
        canonical = match_required_milestone(title)
        if canonical is None:
            continue
        _require(canonical not in found, f"duplicate required milestone entry: {canonical}")
        found[canonical] = {
            "title": title,
            "state": state,
            "open_issues": open_issues,
        }
        raw_inline = entry.get("exception")
        if raw_inline is None and "waiver" in entry:
            raw_inline = entry.get("waiver")
        elif raw_inline is not None and entry.get("waiver") is not None:
            raise GateError(f"milestone {canonical} must not define both 'exception' and 'waiver'")
        if raw_inline is not None:
            _require(canonical not in waivers, f"duplicate waiver for milestone {canonical}")
            inline_waivers[canonical] = validate_waiver(raw_inline, canonical)

    all_waivers = {**waivers, **inline_waivers}
    failures: list[str] = []
    report_entries: list[dict[str, Any]] = []
    closed_count = 0
    waived_count = 0

    for name in REQUIRED_MILESTONES:
        entry = found.get(name)
        waiver = all_waivers.get(name)
        if entry is None:
            if waiver is not None:
                waived_count += 1
                report_entries.append({
                    "name": name,
                    "status": "waived",
                    "snapshot_present": False,
                    "waiver": waiver,
                })
            else:
                failures.append(f"missing required milestone: {name}")
            continue
        if entry["state"] == "closed" and entry["open_issues"] == 0:
            closed_count += 1
            report_entries.append({
                "name": name,
                "status": "closed",
                "snapshot_present": True,
                "open_issues": 0,
            })
            continue
        if waiver is not None:
            waived_count += 1
            report_entries.append({
                "name": name,
                "status": "waived",
                "snapshot_present": True,
                "state": entry["state"],
                "open_issues": entry["open_issues"],
                "waiver": waiver,
            })
            continue
        reasons = []
        if entry["state"] != "closed":
            reasons.append(f"state is {entry['state']!r}")
        if entry["open_issues"] > 0:
            reasons.append(f"open_issues is {entry['open_issues']}")
        failures.append(
            f"required milestone {name} is not clear ({', '.join(reasons)}) and has no valid owner waiver"
        )

    if failures:
        raise GateError("; ".join(failures))

    return {
        "gate": "milestones",
        "passed": True,
        "required_count": len(REQUIRED_MILESTONES),
        "closed_count": closed_count,
        "waived_count": waived_count,
        "milestones": report_entries,
    }


def _parse_rc_or_final(raw: Any, field: str) -> tuple[str, str, int | None]:
    """Parse X.Y.Z or X.Y.Z-rc.N (with optional leading v) -> (normalized_version, core, rc_number)."""
    _require(type(raw) is str, f"{field} must be a string")
    match = _RC_OR_FINAL_RE.fullmatch(raw)
    _require(
        match is not None,
        f"{field} must match X.Y.Z or X.Y.Z-rc.N (optional leading 'v'): {raw!r}",
    )
    core = match.group(1)
    rc_suffix = match.group(2)
    rc_number = int(match.group(3)) if match.group(3) is not None else None
    normalized = f"{core}-{rc_suffix}" if rc_suffix else core
    return normalized, core, rc_number


def _validate_gate_receipts(raw_receipts: Any, expected_commit: str | None) -> list[str]:
    receipts: dict[str, dict[str, Any]] = {}
    if type(raw_receipts) is list:
        for index, item in enumerate(raw_receipts):
            _require(type(item) is dict, f"gate_receipts[{index}] must be a JSON object")
            gate_id = _validate_non_empty_text(item.get("id"), f"gate_receipts[{index}].id")
            _require(gate_id not in receipts, f"duplicate gate receipt: {gate_id}")
            receipts[gate_id] = item
    elif type(raw_receipts) is dict:
        for gate_id, item in raw_receipts.items():
            _require(type(gate_id) is str and bool(gate_id.strip()), "gate receipt keys must be non-empty strings")
            _require(type(item) is dict, f"gate receipt {gate_id} must be a JSON object")
            receipts[gate_id] = item
    else:
        raise GateError("gate_receipts must be a list or mapping of gate receipt objects")

    unknown = sorted(set(receipts) - set(REQUIRED_RC_GATES))
    _require(not unknown, f"unknown gate receipts: {', '.join(unknown)}")

    failures: list[str] = []
    verified: list[str] = []
    for gate_id in REQUIRED_RC_GATES:
        receipt = receipts.get(gate_id)
        if receipt is None:
            failures.append(f"missing required gate receipt: {gate_id}")
            continue
        status = receipt.get("status")
        if type(status) is not str or status not in _GREEN_GATE_STATUSES:
            failures.append(f"gate receipt {gate_id} status is {status!r}, expected 'passed'")
            continue
        evidence = receipt.get("evidence")
        if gate_id == release.DETERMINISM_GATE:
            _require(expected_commit is not None, "cross-platform determinism requires candidate commit")
            try:
                release.validate_determinism(evidence, expected_commit)
            except (ValueError, OSError) as error:
                raise GateError(f"{gate_id}: {error}") from error
        elif type(evidence) is not str or not evidence.strip():
            failures.append(f"gate receipt {gate_id} requires non-empty evidence")
            continue
        if "commit" in receipt and receipt["commit"] is not None:
            receipt_commit = receipt["commit"]
            if type(receipt_commit) is not str or _SHA_RE.fullmatch(receipt_commit) is None:
                failures.append(f"gate receipt {gate_id} has invalid commit SHA: {receipt_commit!r}")
                continue
            if expected_commit is not None and receipt_commit.lower() != expected_commit:
                failures.append(
                    f"gate receipt {gate_id} commit {receipt_commit} does not match candidate commit {expected_commit}"
                )
                continue
        verified.append(gate_id)

    if failures:
        raise GateError("; ".join(failures))
    return verified


def validate_rc_cadence(rc_spec: Any) -> dict[str, Any]:
    """Validate RC monotonic numbering, zero open P0/P1 blockers, and green gate receipts."""
    _require(type(rc_spec) is dict, "RC specification must be a JSON object")
    unknown = sorted(set(rc_spec) - _ALLOWED_RC_TOP_KEYS)
    _require(not unknown, f"RC specification contains unknown top-level fields: {', '.join(unknown)}")

    raw_target = rc_spec.get("target_version")
    raw_version = rc_spec.get("version")
    if raw_target is not None and raw_version is not None:
        t_norm, _, _ = _parse_rc_or_final(raw_target, "target_version")
        v_norm, _, _ = _parse_rc_or_final(raw_version, "version")
        _require(t_norm == v_norm, "target_version and version must match when both are provided")
        chosen_target = raw_target
    elif raw_target is not None:
        chosen_target = raw_target
    elif raw_version is not None:
        chosen_target = raw_version
    else:
        raise GateError("RC specification requires 'target_version' (or 'version')")

    target_version, core, target_rc = _parse_rc_or_final(chosen_target, "target_version")

    expected_commit: str | None = None
    if "commit" in rc_spec and rc_spec["commit"] is not None:
        raw_commit = rc_spec["commit"]
        _require(type(raw_commit) is str and _SHA_RE.fullmatch(raw_commit) is not None,
                 "commit must be a full 40-hex SHA")
        expected_commit = raw_commit.lower()

    previous_tags = rc_spec.get("previous_tags")
    _require(type(previous_tags) is list, "previous_tags must be a list of prior RC tags")

    previous_rc_numbers: list[int] = []
    for index, raw_prev in enumerate(previous_tags):
        prev_norm, prev_core, prev_rc = _parse_rc_or_final(raw_prev, f"previous_tags[{index}]")
        _require(
            prev_core == core,
            f"previous_tags[{index}] ({prev_norm}) belongs to core {prev_core}, expected {core}",
        )
        _require(
            prev_rc is not None,
            f"previous_tags[{index}] ({prev_norm}) is already a final release; cannot cut {target_version}",
        )
        expected_rc = index + 1
        _require(
            prev_rc == expected_rc,
            f"non-monotonic RC history at previous_tags[{index}]: got {prev_norm}, expected {core}-rc.{expected_rc}",
        )
        previous_rc_numbers.append(prev_rc)

    if target_rc is not None:
        expected_next = len(previous_rc_numbers) + 1
        _require(
            target_rc == expected_next,
            f"non-monotonic RC progression: got {target_version}, expected {core}-rc.{expected_next}",
        )
        cut_kind = "rc"
    else:
        _require(
            len(previous_rc_numbers) >= 1,
            f"final release {target_version} requires at least one prior release candidate ({core}-rc.1)",
        )
        cut_kind = "final"

    raw_blockers = rc_spec.get("blockers")
    _require(type(raw_blockers) is list, "blockers must be a list")
    open_p0: list[str] = []
    open_p1: list[str] = []
    open_non_blocker_count = 0
    for index, blocker in enumerate(raw_blockers):
        _require(type(blocker) is dict, f"blockers[{index}] must be a JSON object")
        raw_id = blocker.get("id")
        if _is_exact_int(raw_id) and raw_id > 0:
            blocker_id = str(raw_id)
        else:
            blocker_id = _validate_non_empty_text(raw_id, f"blockers[{index}].id")
        raw_severity = blocker.get("severity")
        _require(type(raw_severity) is str, f"blockers[{index}].severity must be a string")
        severity = raw_severity.strip().upper()
        _require(
            severity in _ALLOWED_SEVERITIES,
            f"blockers[{index}].severity must be one of {sorted(_ALLOWED_SEVERITIES)}: {raw_severity!r}",
        )
        raw_state = blocker.get("state")
        _require(type(raw_state) is str, f"blockers[{index}].state must be a string")
        state = raw_state.strip().lower()
        _require(
            state in ("open", "closed"),
            f"blockers[{index}].state must be 'open' or 'closed': {raw_state!r}",
        )
        if state == "open":
            if severity == "P0":
                open_p0.append(blocker_id)
            elif severity == "P1":
                open_p1.append(blocker_id)
            else:
                open_non_blocker_count += 1

    blocker_errors: list[str] = []
    if open_p0:
        blocker_errors.append(f"open P0 blockers prevent cutting {target_version}: {', '.join(sorted(open_p0))}")
    if open_p1:
        blocker_errors.append(f"open P1 blockers prevent cutting {target_version}: {', '.join(sorted(open_p1))}")
    if blocker_errors:
        raise GateError("; ".join(blocker_errors))

    raw_receipts = rc_spec.get("gate_receipts")
    if raw_receipts is None and "gates" in rc_spec:
        raw_receipts = rc_spec.get("gates")
    elif raw_receipts is not None and rc_spec.get("gates") is not None:
        raise GateError("RC specification must not define both 'gate_receipts' and 'gates'")
    _require(raw_receipts is not None, "RC specification requires 'gate_receipts'")
    verified_gates = _validate_gate_receipts(raw_receipts, expected_commit)

    return {
        "gate": "rc_cadence",
        "passed": True,
        "target_version": target_version,
        "target_tag": f"v{target_version}",
        "cut_kind": cut_kind,
        "previous_rc_count": len(previous_rc_numbers),
        "open_p0_count": 0,
        "open_p1_count": 0,
        "open_non_blocker_count": open_non_blocker_count,
        "verified_gates": verified_gates,
    }


def _category_sort_key(category: str) -> tuple[int, str, str]:
    rank = _CATEGORY_RANK.get(category, len(CATEGORY_ORDER))
    return (rank, category.casefold(), category)


def _milestone_sort_key(milestone: str) -> tuple[int, str, str]:
    rank = _MILESTONE_RANK.get(milestone, len(REQUIRED_MILESTONES))
    return (rank, milestone.casefold(), milestone)


def _format_compatibility_lines(compatibility: Any) -> list[str]:
    if type(compatibility) is str:
        text = _validate_non_empty_text(compatibility, "compatibility")
        return [f"- {text}"]
    if type(compatibility) is dict:
        _require(bool(compatibility), "compatibility summary mapping must not be empty")
        lines: list[str] = []
        for key in sorted(compatibility):
            clean_key = _validate_non_empty_text(key, "compatibility key")
            clean_val = _validate_non_empty_text(compatibility[key], f"compatibility.{clean_key}")
            lines.append(f"- **{clean_key}:** {clean_val}")
        return lines
    if type(compatibility) is list:
        _require(bool(compatibility), "compatibility summary list must not be empty")
        lines = []
        for index, item in enumerate(compatibility):
            lines.append(f"- {_validate_non_empty_text(item, f'compatibility[{index}]')}")
        return lines
    raise GateError("compatibility must be a non-empty string, mapping, or list of strings")


def generate_release_notes(changes_spec: Any) -> str:
    """Generate deterministic Markdown release notes grouped by category and milestone."""
    _require(type(changes_spec) is dict, "changes specification must be a JSON object")
    unknown = sorted(set(changes_spec) - _ALLOWED_NOTES_TOP_KEYS)
    _require(not unknown, f"changes specification contains unknown top-level fields: {', '.join(unknown)}")
    version, _, _ = _parse_rc_or_final(changes_spec.get("version"), "version")

    release_date: str | None = None
    if "release_date" in changes_spec and changes_spec["release_date"] is not None:
        raw_date = _validate_non_empty_text(changes_spec["release_date"], "release_date")
        _require(_ISO_DATE_RE.fullmatch(raw_date) is not None,
                 f"release_date must be YYYY-MM-DD: {raw_date!r}")
        try:
            datetime.strptime(raw_date, "%Y-%m-%d")
        except ValueError as error:
            raise GateError(f"release_date is not a valid calendar date: {raw_date!r}") from error
        release_date = raw_date

    compatibility_lines = _format_compatibility_lines(changes_spec.get("compatibility"))

    raw_changes = changes_spec.get("changes")
    _require(type(raw_changes) is list, "changes must be a list")

    seen_ids: set[str] = set()
    grouped: dict[str, dict[str, list[tuple[str, str]]]] = {}
    verified_count = 0

    for index, entry in enumerate(raw_changes):
        _require(type(entry) is dict, f"changes[{index}] must be a JSON object")
        change_id = _validate_non_empty_text(entry.get("id"), f"changes[{index}].id")
        _require(change_id not in seen_ids, f"duplicate change id: {change_id}")
        seen_ids.add(change_id)

        milestone_raw = _validate_non_empty_text(entry.get("milestone"), f"changes[{index}].milestone")
        milestone = match_required_milestone(milestone_raw) or milestone_raw

        category_raw = _validate_non_empty_text(entry.get("category"), f"changes[{index}].category")
        category = _CANONICAL_CATEGORIES.get(category_raw.casefold(), category_raw)

        summary = _validate_non_empty_text(entry.get("summary"), f"changes[{index}].summary")
        summary = " ".join(summary.splitlines()).strip()
        _require(bool(summary), f"changes[{index}].summary must not be blank")

        verified = entry.get("verified")
        _require(type(verified) is bool, f"changes[{index}].verified must be a boolean")
        if not verified:
            continue

        verified_count += 1
        grouped.setdefault(category, {}).setdefault(milestone, []).append((change_id, summary))

    _require(verified_count > 0, "at least one verified change is required to generate release notes")

    lines: list[str] = [
        f"# Luminumbra v{version}",
        "",
        f"- **Version:** `{version}`",
        f"- **Tag:** `v{version}`",
    ]
    if release_date is not None:
        lines.append(f"- **Release date:** `{release_date}`")
    lines.extend([
        f"- **Verified changes:** {verified_count}",
        "",
        "## Compatibility summary",
        "",
        *compatibility_lines,
        "",
        "## Verified changes",
    ])

    for category in sorted(grouped, key=_category_sort_key):
        lines.extend(["", f"### {category}"])
        milestones = grouped[category]
        for milestone in sorted(milestones, key=_milestone_sort_key):
            lines.extend(["", f"#### {milestone}", ""])
            items = sorted(
                milestones[milestone],
                key=lambda item: (item[0].casefold(), item[0], item[1].casefold(), item[1]),
            )
            for change_id, summary in items:
                lines.append(f"- **{change_id}:** {summary}")

    body = "\n".join(lines) + "\n"
    _require(
        len(body) <= NOTES_BODY_LIMIT,
        f"generated release notes exceed {NOTES_BODY_LIMIT} characters ({len(body)})",
    )
    return body


def plan_patch_release(base_tag: Any, next_version: Any) -> dict[str, Any]:
    """Validate a clean semver patch increment and emit a deterministic dry-run plan."""
    _require(type(base_tag) is str, "base tag must be a string")
    base_match = _CLEAN_FINAL_TAG_RE.fullmatch(base_tag)
    _require(
        base_match is not None,
        f"base tag must be a clean final tag 'vX.Y.Z' without prerelease or whitespace: {base_tag!r}",
    )

    _require(type(next_version) is str, "next version must be a string")
    next_match = _CORE_SEMVER_RE.fullmatch(next_version)
    _require(
        next_match is not None,
        f"next version must be a clean final semver 'X.Y.Z' without leading 'v' or prerelease: {next_version!r}",
    )

    base_major, base_minor, base_patch = (int(base_match.group(i)) for i in (1, 2, 3))
    next_major, next_minor, next_patch = (int(next_match.group(i)) for i in (1, 2, 3))
    base_version = f"{base_major}.{base_minor}.{base_patch}"

    _require(
        (next_major, next_minor, next_patch) != (base_major, base_minor, base_patch),
        f"next version {next_version} must advance beyond base tag {base_tag}",
    )
    _require(
        next_major == base_major and next_minor == base_minor,
        f"patch dry-run refuses major/minor jump from {base_version} to {next_version}; expected {base_major}.{base_minor}.{base_patch + 1}",
    )
    _require(
        next_patch == base_patch + 1,
        f"patch dry-run requires exact +1 patch increment from {base_version} to {base_major}.{base_minor}.{base_patch + 1}, got {next_version}",
    )

    next_tag = f"v{next_version}"
    release_branch = f"release/{next_tag}"
    gate_record = f"docs/release-gates/{next_tag}.json"
    notes_path = f"docs/release-notes-{next_tag}.md"
    verdicts_dir = f"docs/release-gates/verdicts/{next_tag}"

    return {
        "schema_version": 1,
        "dry_run": True,
        "mutates_git": False,
        "mutates_remotes": False,
        "base_tag": base_tag,
        "base_version": base_version,
        "next_tag": next_tag,
        "next_version": next_version,
        "release_branch": release_branch,
        "release_gate_record": gate_record,
        "release_notes_path": notes_path,
        "verdicts_dir": verdicts_dir,
        "steps": [
            {
                "id": "branch-from-base-tag",
                "description": f"Create maintenance branch {release_branch} from verified tag {base_tag}",
                "mutates_remote": False,
            },
            {
                "id": "prepare-patch-version",
                "description": f"Set VERSION to {next_version} and commit curated {notes_path}",
                "mutates_remote": False,
            },
            {
                "id": "qualify-patch-gates",
                "description": f"Run required CI and native verification, then commit {gate_record} and {verdicts_dir}/",
                "mutates_remote": False,
            },
            {
                "id": "tag-and-publish-patch",
                "description": f"Create signed annotated tag {next_tag} on main, verify SBOM and binary packages, and publish",
                "mutates_remote": False,
            },
        ],
    }


def _format_json(payload: dict[str, Any]) -> str:
    return json.dumps(payload, indent=2, sort_keys=True) + "\n"


def _write_output(text: str, output_path: Path | None) -> None:
    if output_path is None:
        sys.stdout.write(text)
        return
    _require(not output_path.is_symlink(), f"refusing to write through symlink: {output_path}")
    with output_path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--check-milestones",
        type=Path,
        metavar="JSON",
        help="Validate prerequisite milestones through v0.9.0 (including Body controller A and B).",
    )
    mode.add_argument(
        "--check-rc",
        type=Path,
        metavar="JSON",
        help="Validate RC cadence, zero open P0/P1 blockers, and green gate receipts.",
    )
    mode.add_argument(
        "--generate-notes",
        type=Path,
        metavar="CHANGES_JSON",
        help="Generate deterministic Markdown release notes from verified changes.",
    )
    mode.add_argument(
        "--dry-run-patch",
        action="store_true",
        help="Validate a semver patch increment and emit a deterministic dry-run plan JSON.",
    )
    parser.add_argument(
        "--base-tag",
        help="Clean final base tag (e.g. v1.0.0) for --dry-run-patch.",
    )
    parser.add_argument(
        "--next-version",
        help="Clean next patch version (e.g. 1.0.1) for --dry-run-patch.",
    )
    parser.add_argument(
        "--output",
        type=Path,
        help="Optional file path for UTF-8 LF output instead of stdout.",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.dry_run_patch:
        if not args.base_tag or not args.next_version:
            parser.error("--dry-run-patch requires --base-tag and --next-version")
    elif args.base_tag is not None or args.next_version is not None:
        parser.error("--base-tag and --next-version are only valid with --dry-run-patch")

    try:
        if args.check_milestones is not None:
            result = validate_milestones(read_json_file(args.check_milestones))
            _write_output(_format_json(result), args.output)
        elif args.check_rc is not None:
            result = validate_rc_cadence(read_json_file(args.check_rc))
            _write_output(_format_json(result), args.output)
        elif args.generate_notes is not None:
            notes = generate_release_notes(read_json_file(args.generate_notes))
            _write_output(notes, args.output)
        else:
            plan = plan_patch_release(args.base_tag, args.next_version)
            _write_output(_format_json(plan), args.output)
    except (GateError, OSError) as error:
        print(f"v1_milestone_gate: FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
