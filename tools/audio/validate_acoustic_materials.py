#!/usr/bin/env python3
"""Validate a luminumbra.acoustic_materials.v1 acoustic material table offline.

Enforces the same closed-object, required-material, identifier, and finite
three-band [0.0, 1.0] rules as the client AcousticMaterialTable loader.
Standard library only.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_RELATIVE_PATH = Path("data") / "audio" / "acoustic_materials.json"

SCHEMA = "luminumbra.acoustic_materials.v1"
DEFAULT_DYNAMIC_MATERIAL = "dynamic_body"
ID_RE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
MAX_BYTES = 1024 * 1024
MAX_MATERIALS = 4096

TOP_KEYS = ("schema", "bands", "default_dynamic_material", "materials")
BAND_RANGE_SPECS: tuple[tuple[str, list[int]], ...] = (
    ("low_hz", [0, 800]),
    ("mid_hz", [800, 8000]),
    ("high_hz", [8000, 24000]),
)
REQUIRED_MATERIAL_IDS = (
    "dynamic_body",
    "foliage",
    "glass",
    "snow",
    "soil",
    "stone",
    "water",
    "wood",
)
MATERIAL_KEYS = ("absorption", "scattering", "transmission")
BAND_KEYS = ("low", "mid", "high")


class AcousticMaterialsError(ValueError):
    """Raised when an acoustic material table cannot be read or fails parsing."""


def _reject_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise AcousticMaterialsError(f"duplicate JSON key '{key}'")
        result[key] = value
    return result


def _reject_constant(name: str) -> Any:
    raise AcousticMaterialsError(f"non-finite number '{name}'")


def strict_loads(text: str) -> Any:
    """Parse JSON refusing duplicate keys, NaN/Infinity, NUL bytes, and oversized payloads."""
    if "\x00" in text:
        raise AcousticMaterialsError("embedded zero byte")
    raw_size = len(text.encode("utf-8"))
    if raw_size == 0 or raw_size > MAX_BYTES or not text.strip():
        raise AcousticMaterialsError("empty or oversized document")
    try:
        return json.loads(
            text,
            object_pairs_hook=_reject_duplicates,
            parse_constant=_reject_constant,
        )
    except json.JSONDecodeError as error:
        raise AcousticMaterialsError(f"invalid JSON: {error}") from error


class _Checker:
    def __init__(self) -> None:
        self.errors: list[str] = []

    def fail(self, path: str, what: str) -> None:
        self.errors.append(f"{path or '/'}: {what}")

    def closed_object(self, value: Any, path: str, expected_keys: tuple[str, ...]) -> bool:
        if not isinstance(value, dict):
            self.fail(path, "expected an object")
            return False
        for key in value:
            if key not in expected_keys:
                self.fail(path, f"unknown key '{key}'")
        for key in expected_keys:
            if key not in value:
                self.fail(path, f"missing key '{key}'")
        return all(key in value for key in expected_keys)

    def unit_number(self, value: Any, path: str) -> None:
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            self.fail(path, "expected a finite number in [0.0, 1.0]")
            return
        if not math.isfinite(value):
            self.fail(path, "expected a finite number")
        elif value < 0.0 or value > 1.0:
            self.fail(path, "value out of range [0.0, 1.0]")

    def check_band_ranges(self, value: Any) -> None:
        band_keys = tuple(name for name, _ in BAND_RANGE_SPECS)
        if not self.closed_object(value, "/bands", band_keys):
            return
        for key, expected in BAND_RANGE_SPECS:
            entry = value[key]
            path = f"/bands/{key}"
            if (
                not isinstance(entry, list)
                or len(entry) != 2
                or any(isinstance(item, bool) or not isinstance(item, int) for item in entry)
                or entry != expected
            ):
                self.fail(path, f"expected fixed band range {expected}")

    def check_three_bands(self, value: Any, path: str) -> None:
        if not self.closed_object(value, path, BAND_KEYS):
            return
        for band in BAND_KEYS:
            self.unit_number(value[band], f"{path}/{band}")

    def check_material(self, material_id: Any, value: Any) -> None:
        path = f"/materials/{material_id}"
        if not isinstance(material_id, str) or not ID_RE.fullmatch(material_id):
            self.fail(path, "material id must match ^[a-z][a-z0-9_]{0,63}$")
        if not self.closed_object(value, path, MATERIAL_KEYS):
            return
        for prop in MATERIAL_KEYS:
            self.check_three_bands(value[prop], f"{path}/{prop}")


def validate(document: Any) -> list[str]:
    """Return every violation found in a parsed acoustic material table."""
    checker = _Checker()
    if not checker.closed_object(document, "", TOP_KEYS):
        return checker.errors

    if document["schema"] != SCHEMA:
        checker.fail("/schema", f"expected '{SCHEMA}'")

    checker.check_band_ranges(document["bands"])

    default_dynamic = document["default_dynamic_material"]
    if default_dynamic != DEFAULT_DYNAMIC_MATERIAL:
        checker.fail(
            "/default_dynamic_material",
            f"expected '{DEFAULT_DYNAMIC_MATERIAL}' (dynamic bodies must not default to another material)",
        )

    materials = document["materials"]
    if not isinstance(materials, dict):
        checker.fail("/materials", "expected an object")
        return checker.errors
    if not 1 <= len(materials) <= MAX_MATERIALS:
        checker.fail("/materials", f"expected between 1 and {MAX_MATERIALS} materials")
        return checker.errors

    for required_id in REQUIRED_MATERIAL_IDS:
        if required_id not in materials:
            checker.fail("/materials", f"missing required material '{required_id}'")

    for material_id, entry in materials.items():
        checker.check_material(material_id, entry)

    return checker.errors


def validate_file(path: Path) -> list[str]:
    """Read, parse, and validate one acoustic material table file."""
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as error:
        return [f"cannot read '{path}': {error}"]
    try:
        document = strict_loads(text)
    except AcousticMaterialsError as error:
        return [str(error)]
    return validate(document)


def resolve_target_path(root: Path, explicit_file: Path | None) -> Path:
    if explicit_file is not None:
        return explicit_file
    return root / DEFAULT_RELATIVE_PATH


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--root",
        type=Path,
        default=ROOT,
        help="repository root containing data/audio/acoustic_materials.json",
    )
    parser.add_argument(
        "--file",
        type=Path,
        default=None,
        help="explicit path to an acoustic_materials.json file to validate",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="emit a machine-readable JSON validation report",
    )
    args = parser.parse_args(argv)
    target = resolve_target_path(args.root, args.file)
    errors = validate_file(target)

    if args.json:
        json.dump(
            {"valid": not errors, "file": target.as_posix(), "errors": errors},
            sys.stdout,
            sort_keys=True,
        )
        sys.stdout.write("\n")
    else:
        for error in errors:
            print(error, file=sys.stderr)
        print("valid" if not errors else f"{len(errors)} violation(s)")

    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
