#!/usr/bin/env python3
"""Tests for the physical material registry validator."""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))

import physical_materials as pm  # noqa: E402

REGISTRY = ROOT / "data" / "common" / "physical_materials.json"
BANK = ROOT / "data" / "audio" / "sfx_main.bank.json"


def shipped() -> dict:
    return pm.strict_loads(REGISTRY.read_text(encoding="utf-8"))


class ShippedRegistryTests(unittest.TestCase):
    def test_shipped_registry_is_valid(self) -> None:
        document = shipped()
        self.assertEqual(pm.validate(document), [])
        self.assertTrue(16 <= len(document["materials"]) <= 24)

    def test_fallbacks_are_real_bank_events(self) -> None:
        self.assertEqual(pm.check_bank(shipped(), BANK.read_text(encoding="utf-8")), [])

    def test_unknown_fallback_is_refused(self) -> None:
        document = shipped()
        document["materials"][0]["audio"]["impact"]["fallback"]["event"] = "no_such_event"
        errors = pm.check_bank(document, BANK.read_text(encoding="utf-8"))
        self.assertEqual(len(errors), 1)
        self.assertIn("no_such_event", errors[0])

    def test_digest_is_formatting_independent_and_value_sensitive(self) -> None:
        document = shipped()
        reformatted = pm.strict_loads(json.dumps(document, indent=7))
        self.assertEqual(pm.canonical_digest(document), pm.canonical_digest(reformatted))
        document["materials"][0]["physics"]["friction"] = 0.123
        self.assertNotEqual(pm.canonical_digest(document), pm.canonical_digest(reformatted))

    def test_load_registry_returns_materials_by_id(self) -> None:
        materials = pm.load_registry(REGISTRY)
        self.assertIn("wood_dry", materials)
        self.assertEqual(materials["wood_dry"]["burn"]["fuel_milli"], 900)


class RefusalTests(unittest.TestCase):
    def mutate(self, edit) -> list[str]:
        document = copy.deepcopy(shipped())
        edit(document)
        return pm.validate(document)

    def assertRefused(self, edit, fragment: str) -> None:
        errors = self.mutate(edit)
        self.assertTrue(any(fragment in error for error in errors), errors)

    def test_unknown_keys_at_each_level(self) -> None:
        self.assertRefused(lambda d: d.update(extra=1), "unknown key extra")
        self.assertRefused(lambda d: d["materials"][0].update(extra=1), "unknown key extra")
        self.assertRefused(lambda d: d["materials"][0]["physics"].update(extra=1), "unknown key extra")
        self.assertRefused(lambda d: d["acoustic_bands"][0].update(extra=1), "unknown key extra")

    def test_missing_key_and_wrong_type(self) -> None:
        self.assertRefused(lambda d: d["materials"][0].pop("wetness"), "missing key wetness")
        self.assertRefused(lambda d: d["materials"][0]["physics"].update(friction="1"), "expected a number")
        self.assertRefused(lambda d: d["materials"][0].update(transparent=1), "expected a boolean")

    def test_out_of_range_values(self) -> None:
        self.assertRefused(lambda d: d["materials"][0]["physics"].update(friction=-0.1), "below range")
        self.assertRefused(lambda d: d["materials"][0]["physics"].update(restitution=1.5), "above range")
        self.assertRefused(lambda d: d["materials"][0]["physics"].update(density_kg_m3=0), "below range")
        self.assertRefused(lambda d: d["materials"][0]["acoustics"]["absorption"].__setitem__(0, 1.2), "above range")
        self.assertRefused(lambda d: d["materials"][0]["acoustics"].update(scattering=[0.1, 0.2]), "three band values")
        self.assertRefused(lambda d: d["materials"][0].update(break_energy_j=0), "below range")
        self.assertRefused(lambda d: d["materials"][0].update(albedo_linear_luminance=[0.9, 0.1]), "min exceeds max")

    def test_water_retention(self) -> None:
        for value in (0, 0.25, 1):
            self.assertEqual(self.mutate(lambda d: d["materials"][0]["wetness"].update(retention=value)), [])
        for value in (-0.01, 1.01, True, "high"):
            self.assertRefused(lambda d: d["materials"][0]["wetness"].update(retention=value), "retention")
        legacy = shipped()
        legacy["materials"][0]["wetness"].pop("retention", None)
        self.assertEqual(pm.validate(legacy), [])
        registry = {row["id"]: row for row in shipped()["materials"]}
        self.assertGreater(registry["soil"]["wetness"]["retention"], registry["steel"]["wetness"]["retention"])
        finishes = json.loads((ROOT / "tools/blender/kit_finish.json").read_text(encoding="utf-8"))
        defaults = finishes["water_retention"]
        self.assertGreater(defaults["matte_dielectric"], defaults["painted_worn_metal"])
        self.assertEqual(defaults["glass"], 0)

    def test_bad_burn_profiles(self) -> None:
        index = next(i for i, m in enumerate(shipped()["materials"]) if m["id"] == "wood_dry")
        self.assertRefused(lambda d: d["materials"][index]["burn"].update(fuel_milli=0), "out of range")
        self.assertRefused(lambda d: d["materials"][index]["burn"].pop("burn_ticks"), "missing key burn_ticks")
        self.assertRefused(lambda d: d["materials"][index]["burn"].update(fuel_milli=1.5), "unsigned integer")
        steel = next(i for i, m in enumerate(shipped()["materials"]) if m["id"] == "steel")
        self.assertRefused(lambda d: d["materials"][steel]["burn"].update(fuel_milli=5), "unknown key fuel_milli")

    def test_bad_identifiers(self) -> None:
        for bad in ("Wood", "1wood", "wood-dry", "", "a" * 65):
            self.assertRefused(lambda d, b=bad: d["materials"][0].update(id=b), "identifier must match")

    def test_duplicate_and_unsorted_ids(self) -> None:
        self.assertRefused(lambda d: d["materials"][1].update(id=d["materials"][0]["id"]), "duplicate material id")
        self.assertRefused(lambda d: d["materials"].reverse(), "sorted by id")

    def test_unknown_acoustic_class_and_band_table(self) -> None:
        self.assertRefused(lambda d: d["materials"][0]["audio"].update(acoustic_class="plasma"), "unknown acoustic class")
        self.assertRefused(lambda d: d["acoustic_bands"].pop(), "exactly three bands")
        self.assertRefused(lambda d: d["acoustic_bands"][1].update(range_hz=[700, 8000]), "fixed set")

    def test_schema_and_reference_mass(self) -> None:
        self.assertRefused(lambda d: d.update(schema="luminumbra.physical_materials.v2"), "unsupported schema")
        self.assertRefused(lambda d: d.update(break_energy_reference_mass_kg=2), "reference mass")
        self.assertRefused(lambda d: d.update(reference_sources=[]), "expected citations")

    def test_non_finite_duplicate_key_and_nul_documents(self) -> None:
        with self.assertRaises(pm.RegistryError):
            pm.strict_loads('{"a": 1, "a": 2}')
        with self.assertRaises(pm.RegistryError):
            pm.strict_loads('{"a": NaN}')
        with self.assertRaises(pm.RegistryError):
            pm.strict_loads('{"a": 1}\x00')
        with self.assertRaises(pm.RegistryError):
            pm.strict_loads("   ")


class CommandLineTests(unittest.TestCase):
    def run_tool(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-B", str(HERE / "physical_materials.py"), *args],
            check=False, capture_output=True, text=True, encoding="utf-8",
        )

    def test_cli_accepts_shipped_registry_with_bank(self) -> None:
        result = self.run_tool(str(REGISTRY), "--bank", str(BANK), "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertTrue(report["valid"])
        self.assertEqual(len(report["digest"]), 64)

    def test_cli_refuses_bad_registry(self) -> None:
        import tempfile
        document = shipped()
        document["materials"][0]["physics"]["friction"] = 9
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "bad.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            result = self.run_tool(str(path), "--json")
        self.assertEqual(result.returncode, 1)
        self.assertFalse(json.loads(result.stdout)["valid"])


if __name__ == "__main__":
    unittest.main()
