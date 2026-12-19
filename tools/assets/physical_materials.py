#!/usr/bin/env python3
"""Validate a luminumbra.physical_materials.v1 registry offline.

Runs the same checks as the engine loader (PhysicalMaterialRegistry::Parse): closed
objects, strict ranges, identifier regex, unique sorted IDs and the fixed acoustic band
set. Unlike the loader, which stops at the first violation, this reports every one.
Standard library only.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
from pathlib import Path
from typing import Any

SCHEMA = "luminumbra.physical_materials.v1"
ID_RE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
MAX_BYTES = 1024 * 1024
MAX_MATERIALS = 4096
ACOUSTIC_CLASSES = (
    "wood", "stone", "ceramic", "metal", "glass", "hard_organic", "soft_organic", "earth",
)
BANDS = (
    ("low", (0, 800), 400),
    ("mid", (800, 8000), 2500),
    ("high", (8000, 24000), 15000),
)
TOP_KEYS = (
    "schema", "summary", "acoustic_bands", "break_energy_reference_mass_kg",
    "reference_sources", "materials",
)
MATERIAL_KEYS = (
    "id", "physics", "audio", "acoustics", "burn", "wetness", "break_energy_j",
    "albedo_linear_luminance", "decal_class", "transparent", "translucency",
)
BURN_KEYS = ("flammable", "fuel_milli", "moisture_milli", "burn_ticks", "ignition_radius_m")


class RegistryError(ValueError):
    """Raised when a registry file cannot be read or fails validation."""


def _reject_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise RegistryError(f"duplicate JSON key {key}")
        result[key] = value
    return result


def _reject_constant(name: str) -> Any:
    raise RegistryError(f"non-finite number {name}")


def strict_loads(text: str) -> Any:
    """Parse JSON refusing duplicate keys, NaN/Infinity, and embedded zero bytes."""
    if "\x00" in text:
        raise RegistryError("embedded zero byte")
    if len(text.encode("utf-8")) > MAX_BYTES:
        raise RegistryError("empty or oversized document")
    if not text.strip():
        raise RegistryError("empty or oversized document")
    try:
        return json.loads(text, object_pairs_hook=_reject_duplicates, parse_constant=_reject_constant)
    except json.JSONDecodeError as error:
        raise RegistryError(f"invalid JSON: {error}") from error


def canonical_digest(document: Any) -> str:
    """SHA-256 of the key-sorted, formatting-free document (an offline fingerprint; it is not byte-compatible with the engine digest)."""
    text = json.dumps(document, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


class _Checker:
    def __init__(self) -> None:
        self.errors: list[str] = []

    def fail(self, path: str, what: str) -> None:
        self.errors.append(f"{path or '/'}: {what}")

    def obj(self, value: Any, path: str, keys: tuple[str, ...]) -> bool:
        if not isinstance(value, dict):
            self.fail(path, "expected an object")
            return False
        for key in value:
            if key not in keys:
                self.fail(path, f"unknown key {key}")
        for key in keys:
            if key not in value:
                self.fail(path, f"missing key {key}")
        return all(key in value for key in keys)

    def number(self, value: Any, path: str, lo: float, hi: float, exclusive_lo: bool = False) -> None:
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            self.fail(path, "expected a number")
            return
        if not math.isfinite(value):
            self.fail(path, "expected a finite number")
        elif (value <= lo) if exclusive_lo else (value < lo):
            self.fail(path, "value below range")
        elif value > hi:
            self.fail(path, "value above range")

    def count(self, value: Any, path: str, lo: int, hi: int) -> None:
        if isinstance(value, bool) or not isinstance(value, int) or value < 0:
            self.fail(path, "expected an unsigned integer")
        elif not lo <= value <= hi:
            self.fail(path, "value out of range")

    def ident(self, value: Any, path: str) -> None:
        if not isinstance(value, str):
            self.fail(path, "expected a string")
        elif not ID_RE.fullmatch(value):
            self.fail(path, "identifier must match ^[a-z][a-z0-9_]{0,63}$")

    def bands(self, value: Any, path: str) -> None:
        if not isinstance(value, list) or len(value) != len(BANDS):
            self.fail(path, "expected three band values")
            return
        for index, item in enumerate(value):
            self.number(item, f"{path}/{index}", 0.0, 1.0)

    def sound(self, value: Any, path: str) -> None:
        if not self.obj(value, path, ("event", "fallback")):
            return
        self.ident(value["event"], f"{path}/event")
        fallback = value["fallback"]
        if self.obj(fallback, f"{path}/fallback", ("event", "gain_db", "pitch_ratio")):
            self.ident(fallback["event"], f"{path}/fallback/event")
            self.number(fallback["gain_db"], f"{path}/fallback/gain_db", -24.0, 6.0)
            self.number(fallback["pitch_ratio"], f"{path}/fallback/pitch_ratio", 0.5, 2.0)

    def band_table(self, value: Any) -> None:
        if not isinstance(value, list) or len(value) != len(BANDS):
            self.fail("/acoustic_bands", "expected exactly three bands")
            return
        for index, (name, edges, reference) in enumerate(BANDS):
            path = f"/acoustic_bands/{index}"
            band = value[index]
            if not self.obj(band, path, ("name", "range_hz", "reference_hz")):
                continue
            if band["name"] != name:
                self.fail(f"{path}/name", "unexpected band")
            if band["range_hz"] != list(edges) or any(
                isinstance(v, bool) or not isinstance(v, int) for v in band["range_hz"]
            ):
                self.fail(f"{path}/range_hz", "band edges differ from the fixed set")
            if isinstance(band["reference_hz"], bool) or band["reference_hz"] != reference:
                self.fail(f"{path}/reference_hz", "band reference differs from the fixed set")

    def material(self, value: Any, path: str) -> None:
        if not self.obj(value, path, MATERIAL_KEYS):
            return
        self.ident(value["id"], f"{path}/id")
        physics = value["physics"]
        if self.obj(physics, f"{path}/physics", ("friction", "restitution", "density_kg_m3")):
            self.number(physics["friction"], f"{path}/physics/friction", 0.0, 2.0)
            self.number(physics["restitution"], f"{path}/physics/restitution", 0.0, 1.0)
            self.number(physics["density_kg_m3"], f"{path}/physics/density_kg_m3", 0.0, 25000.0, True)
        audio = value["audio"]
        if self.obj(audio, f"{path}/audio", ("acoustic_class", "footstep", "impact", "scrape")):
            if audio["acoustic_class"] not in ACOUSTIC_CLASSES:
                self.fail(f"{path}/audio/acoustic_class", f"unknown acoustic class {audio['acoustic_class']}")
            for name in ("footstep", "impact", "scrape"):
                self.sound(audio[name], f"{path}/audio/{name}")
        acoustics = value["acoustics"]
        if self.obj(acoustics, f"{path}/acoustics", ("absorption", "scattering", "transmission")):
            for name in ("absorption", "scattering", "transmission"):
                self.bands(acoustics[name], f"{path}/acoustics/{name}")
        self.burn(value["burn"], f"{path}/burn")
        wet = value["wetness"]
        keys = ("darkening", "roughness_delta", "drying_rate_per_s")
        if isinstance(wet, dict) and "retention" in wet:
            keys += ("retention",)
            self.number(wet["retention"], f"{path}/wetness/retention", 0.0, 1.0)
        if self.obj(wet, f"{path}/wetness", keys):
            self.number(wet["darkening"], f"{path}/wetness/darkening", 0.0, 1.0)
            self.number(wet["roughness_delta"], f"{path}/wetness/roughness_delta", -1.0, 1.0)
            self.number(wet["drying_rate_per_s"], f"{path}/wetness/drying_rate_per_s", 0.0, 1.0, True)
        self.number(value["break_energy_j"], f"{path}/break_energy_j", 0.0, 1.0e7, True)
        albedo = value["albedo_linear_luminance"]
        if not isinstance(albedo, list) or len(albedo) != 2:
            self.fail(f"{path}/albedo_linear_luminance", "expected [min, max]")
        else:
            before = len(self.errors)
            self.number(albedo[0], f"{path}/albedo_linear_luminance/0", 0.0, 1.0)
            self.number(albedo[1], f"{path}/albedo_linear_luminance/1", 0.0, 1.0)
            if len(self.errors) == before and albedo[0] > albedo[1]:
                self.fail(f"{path}/albedo_linear_luminance", "min exceeds max")
        self.ident(value["decal_class"], f"{path}/decal_class")
        if not isinstance(value["transparent"], bool):
            self.fail(f"{path}/transparent", "expected a boolean")
        self.number(value["translucency"], f"{path}/translucency", 0.0, 1.0)

    def burn(self, burn: Any, path: str) -> None:
        if not isinstance(burn, dict) or not isinstance(burn.get("flammable"), bool):
            self.fail(path, "expected flammable boolean")
            return
        if not burn["flammable"]:
            self.obj(burn, path, ("flammable",))
            return
        if self.obj(burn, path, BURN_KEYS):
            self.count(burn["fuel_milli"], f"{path}/fuel_milli", 1, 1000)
            self.count(burn["moisture_milli"], f"{path}/moisture_milli", 0, 1000)
            self.count(burn["burn_ticks"], f"{path}/burn_ticks", 1, 1000000)
            self.number(burn["ignition_radius_m"], f"{path}/ignition_radius_m", 0.0, 50.0, True)


def validate(document: Any) -> list[str]:
    """Return every violation in a parsed registry (empty when valid)."""
    check = _Checker()
    if not check.obj(document, "", TOP_KEYS):
        return check.errors
    if document["schema"] != SCHEMA:
        check.fail("/schema", "unsupported schema")
    if not isinstance(document["summary"], str) or not document["summary"]:
        check.fail("/summary", "expected text")
    check.band_table(document["acoustic_bands"])
    reference_mass = document["break_energy_reference_mass_kg"]
    if isinstance(reference_mass, bool) or reference_mass != 1 or not isinstance(reference_mass, int):
        check.fail("/break_energy_reference_mass_kg", "reference mass must be 1")
    sources = document["reference_sources"]
    if not isinstance(sources, list) or not sources:
        check.fail("/reference_sources", "expected citations")
    elif any(not isinstance(item, str) or not item for item in sources):
        check.fail("/reference_sources", "expected text")
    materials = document["materials"]
    if not isinstance(materials, list) or not 1 <= len(materials) <= MAX_MATERIALS:
        check.fail("/materials", "expected 1 to 4096 materials")
        return check.errors
    previous: str | None = None
    seen: set[str] = set()
    for index, material in enumerate(materials):
        path = f"/materials/{index}"
        check.material(material, path)
        identifier = material.get("id") if isinstance(material, dict) else None
        if isinstance(identifier, str):
            if identifier in seen:
                check.fail(f"{path}/id", "duplicate material id")
            elif previous is not None and identifier < previous:
                check.fail(f"{path}/id", "materials must be sorted by id")
            seen.add(identifier)
            previous = identifier
    return check.errors


def check_bank(document: dict[str, Any], bank_text: str) -> list[str]:
    """Every fallback must be a shipped bank event, so no material is silent."""
    bank = json.loads(bank_text.lstrip("﻿"))
    events = bank.get("events", {})
    errors = []
    for material in document["materials"]:
        for name in ("footstep", "impact", "scrape"):
            fallback = material["audio"][name]["fallback"]["event"]
            if fallback not in events:
                errors.append(f"{material['id']}: {name} fallback {fallback} is not a bank event")
    return errors


def load_registry(path: Path) -> dict[str, dict[str, Any]]:
    """Validate a registry file and return its materials keyed by ID."""
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as error:
        raise RegistryError(f"cannot read registry: {error}") from error
    document = strict_loads(text)
    errors = validate(document)
    if errors:
        raise RegistryError("; ".join(errors))
    return {material["id"]: material for material in document["materials"]}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("registry", type=Path)
    parser.add_argument("--bank", type=Path, help="sound bank JSON; fallbacks must be bank events")
    parser.add_argument("--json", action="store_true", help="print a machine-readable report")
    args = parser.parse_args(argv)
    errors: list[str] = []
    digest = None
    try:
        document = strict_loads(args.registry.read_text(encoding="utf-8"))
        errors = validate(document)
        if not errors:
            digest = canonical_digest(document)
            if args.bank:
                errors = check_bank(document, args.bank.read_text(encoding="utf-8"))
    except (RegistryError, OSError, ValueError) as error:
        errors = [str(error)]
    report = {"valid": not errors, "digest": digest, "errors": errors}
    if args.json:
        json.dump(report, sys.stdout, sort_keys=True)
        sys.stdout.write("\n")
    else:
        for error in errors:
            print(error, file=sys.stderr)
        print("valid" if not errors else f"{len(errors)} violation(s)")
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
