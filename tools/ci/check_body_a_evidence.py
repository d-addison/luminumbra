#!/usr/bin/env python3
"""Check that the Body A exit evidence is complete, current and reviewed.

The evidence index names every cell of the qualification matrix, two repeat
digests per cell, and the native eye/observer frame pairs with their review.
This tool only verifies an index. It never produces evidence, and a pass means
the matrix is whole, not that anyone looked at a picture on its behalf.

    check_body_a_evidence.py INDEX.json --commit SHA
"""

from __future__ import annotations

import argparse
import hashlib
import itertools
import json
import math
import re
import struct
import sys
from pathlib import Path
from typing import Any

SCHEMA = "luminumbra.body_a_evidence.v1"
ROOT = Path(__file__).resolve().parents[2]
SYSTEM_CONFIG = "src/luminumbra_common/core/SystemConfig.h"

PRESETS = ("balanced", "agile", "milsim")
SCHEMES = ("directional", "five_way", "simple")
OWNERS = ("player", "npc")
STATIONS = (
    "idle",
    "flat",
    "stairs",
    "slope",
    "platform",
    "wall",
    "kerb",
    "low roof",
    "ledge",
    "waterline",
    "rotating socket",
)
SEEDS = (17, 41, 97)
WIRES = ("0-0-0/0", "2-1-20/3", "5-2-10/7")
CLIENTS = (1, 2, 3, 4)
VIEWS = (
    "stance",
    "peek",
    "ads",
    "carry",
    "wall_stop",
    "traversal",
    "planted_feet",
    "lod",
    "swim",
    "reactions",
    "knockdown_proxy",
    "recovery",
)

HEX64 = re.compile(r"[0-9a-f]{64}\Z")
PNG = b"\x89PNG\r\n\x1a\n"


class EvidenceError(Exception):
    """The first defect found, named by its cell."""


def expected_cells() -> list[str]:
    course = (f"course/{p}/{s}/{o}" for p, s, o in itertools.product(PRESETS, STATIONS, OWNERS))
    feel = (f"feel/{p}/{s}/{o}" for p, s, o in itertools.product(PRESETS, SCHEMES, OWNERS))
    soak = (f"soak/{s}/{w}/{c}" for s, w, c in itertools.product(SEEDS, WIRES, CLIENTS))
    return [*course, *feel, *soak]


def current_pins(root: Path = ROOT) -> dict[str, int]:
    text = (root / SYSTEM_CONFIG).read_text(encoding="utf-8")
    pins = {}
    for key, name in (
        ("authority_rules_revision", "kAuthorityRulesRevision"),
        ("non_regional_authority_rules_revision", "kNonRegionalAuthorityRulesRevision"),
    ):
        match = re.search(rf"\b{name}\s*=\s*(\d+)\s*;", text)
        if not match:
            raise EvidenceError(f"pins: {name} is not declared in {SYSTEM_CONFIG}")
        pins[key] = int(match.group(1))
    return pins


def _object(value: Any, where: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise EvidenceError(f"{where}: expected an object")
    return value


def _exact(items: Any, expected: list[str], where: str) -> dict[str, dict[str, Any]]:
    """Index items by id and require exactly the expected set."""
    if not isinstance(items, list):
        raise EvidenceError(f"{where}: expected a list")
    found: dict[str, dict[str, Any]] = {}
    for item in items:
        name = _object(item, where).get("id")
        if not isinstance(name, str) or name not in expected:
            raise EvidenceError(f"{where}: unexpected id {name!r}")
        if name in found:
            raise EvidenceError(f"{where}: {name} appears twice")
        found[name] = item
    for name in expected:
        if name not in found:
            raise EvidenceError(f"{where}: {name} is missing")
    return found


def _check_cell(name: str, cell: dict[str, Any]) -> None:
    failure = cell.get("first_failure", "absent")
    if failure is not None:
        raise EvidenceError(f"{name}: first failure {failure!r}")
    digests = cell.get("repeat_digests")
    if (
        not isinstance(digests, list)
        or len(digests) != 2
        or not all(isinstance(d, str) and HEX64.match(d) for d in digests)
    ):
        raise EvidenceError(f"{name}: needs two sha256 repeat digests")
    if digests[0] != digests[1]:
        raise EvidenceError(f"{name}: the repeats differ")
    runs = cell.get("runs")
    if not isinstance(runs, list) or len(runs) != 2 or len({str(r) for r in runs}) != 2:
        raise EvidenceError(f"{name}: the repeats must come from two different runs")
    counts = _object(cell.get("counts"), f"{name} counts")
    if not counts:
        raise EvidenceError(f"{name}: no counts")
    for key, value in counts.items():
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise EvidenceError(f"{name}: count {key} is not a number")
        if not math.isfinite(value) or value < 0:
            raise EvidenceError(f"{name}: count {key} is {value}")
    if counts.get("samples", 0) <= 0:
        raise EvidenceError(f"{name}: no samples")


def _check_image(name: str, image: Any, base: Path, commit: str) -> str:
    image = _object(image, name)
    relative = image.get("path")
    if not isinstance(relative, str) or Path(relative).is_absolute() or ".." in Path(relative).parts:
        raise EvidenceError(f"{name}: the image path must stay beside the index")
    if image.get("commit") != commit:
        raise EvidenceError(f"{name}: stale image from {image.get('commit')!r}")
    try:
        data = (base / relative).read_bytes()
    except OSError as error:
        raise EvidenceError(f"{name}: cannot read {relative}: {error.strerror}") from error
    if len(data) < 33 or not data.startswith(PNG) or data[12:16] != b"IHDR":
        raise EvidenceError(f"{name}: {relative} is empty or not a PNG")
    if 0 in struct.unpack(">II", data[16:24]):
        raise EvidenceError(f"{name}: {relative} has no pixels")
    digest = hashlib.sha256(data).hexdigest()
    if image.get("sha256") != digest:
        raise EvidenceError(f"{name}: {relative} does not match its sha256")
    return digest


def _check_view(name: str, view: dict[str, Any], base: Path, index: dict[str, Any]) -> None:
    commit = index["commit"]
    eye = _check_image(f"{name} eye", view.get("eye"), base, commit)
    observer = _check_image(f"{name} observer", view.get("observer"), base, commit)
    if eye == observer:
        raise EvidenceError(f"{name}: eye and observer are the same image")
    for key in ("tick", "contacts"):
        if not isinstance(view.get(key), int) or isinstance(view[key], bool) or view[key] < 0:
            raise EvidenceError(f"{name}: {key} is missing")
    review = _object(view.get("review"), f"{name} review")
    reviewer = review.get("reviewer")
    if not isinstance(reviewer, str) or not reviewer.strip():
        raise EvidenceError(f"{name}: unreviewed")
    if reviewer.strip().casefold() == str(index.get("producer", "")).strip().casefold():
        raise EvidenceError(f"{name}: the producer cannot review their own capture")
    if review.get("verdict") != "approved" or review.get("native") is not True:
        raise EvidenceError(f"{name}: no native approval")
    if review.get("sha256") != [eye, observer]:
        raise EvidenceError(f"{name}: the review is of other images")


def check(index: Any, base: Path, commit: str, pins: dict[str, int]) -> dict[str, int]:
    """Raise EvidenceError at the first defect, or return the matrix size."""
    index = _object(index, "index")
    if index.get("schema") != SCHEMA:
        raise EvidenceError(f"index: schema is {index.get('schema')!r}")
    if index.get("commit") != commit:
        raise EvidenceError(f"index: evidence is for {index.get('commit')!r}, not {commit!r}")
    if not isinstance(index.get("producer"), str) or not index["producer"].strip():
        raise EvidenceError("index: no producer")
    if index.get("pins") != pins:
        raise EvidenceError(f"pins: {index.get('pins')!r} is not {pins!r}")
    cells = _exact(index.get("cells"), expected_cells(), "cells")
    for name, cell in cells.items():
        _check_cell(name, cell)
    views = _exact(index.get("views"), [f"view/{v}" for v in VIEWS], "views")
    for name, view in views.items():
        _check_view(name, view, base, index)
    return {"cells": len(cells), "views": len(views)}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("index", type=Path)
    parser.add_argument("--commit", required=True, help="the commit the evidence must describe")
    args = parser.parse_args(argv)
    try:
        index = json.loads(args.index.read_text(encoding="utf-8"))
        size = check(index, args.index.resolve().parent, args.commit, current_pins())
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        print(f"body A evidence: cannot read the index: {error}", file=sys.stderr)
        return 1
    except EvidenceError as error:
        print(f"body A evidence: {error}", file=sys.stderr)
        return 1
    print(f"body A evidence: {size['cells']} cells and {size['views']} reviewed views")
    return 0


if __name__ == "__main__":
    sys.exit(main())
