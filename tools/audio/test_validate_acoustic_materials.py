#!/usr/bin/env python3
"""Contract tests for the acoustic material table validator and shipped data."""

from __future__ import annotations

import copy
import importlib.util
import io
import json
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHIPPED_FILE = ROOT / "data" / "audio" / "acoustic_materials.json"

_VALIDATOR_PATH = Path(__file__).resolve().with_name("validate_acoustic_materials.py")
_SPEC = importlib.util.spec_from_file_location("validate_acoustic_materials", _VALIDATOR_PATH)
assert _SPEC is not None and _SPEC.loader is not None
validator = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(validator)


def _load_shipped_document() -> dict:
    return validator.strict_loads(SHIPPED_FILE.read_text(encoding="utf-8"))


class AcousticMaterialsContractTests(unittest.TestCase):
    def test_shipped_table_is_valid_and_physically_ordered(self) -> None:
        errors = validator.validate_file(SHIPPED_FILE)
        self.assertEqual(errors, [], f"Shipped acoustic materials failed validation: {errors}")

        document = _load_shipped_document()
        materials = document["materials"]
        for required_id in validator.REQUIRED_MATERIAL_IDS:
            self.assertIn(required_id, materials)

        stone = materials["stone"]
        foliage = materials["foliage"]
        snow = materials["snow"]
        glass = materials["glass"]
        dynamic_body = materials["dynamic_body"]

        self.assertGreater(foliage["absorption"]["high"], stone["absorption"]["high"])
        self.assertGreater(snow["absorption"]["high"], stone["absorption"]["high"])
        self.assertGreater(glass["transmission"]["mid"], stone["transmission"]["mid"])
        self.assertNotEqual(dynamic_body, stone)
        self.assertGreater(dynamic_body["absorption"]["high"], stone["absorption"]["high"])

    def test_cli_accepts_shipped_root_and_explicit_file(self) -> None:
        stdout = io.StringIO()
        stderr = io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            rc_root = validator.main(["--root", str(ROOT)])
        self.assertEqual(rc_root, 0, stderr.getvalue())

        stdout = io.StringIO()
        stderr = io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            rc_file = validator.main(["--file", str(SHIPPED_FILE), "--json"])
        self.assertEqual(rc_file, 0, stderr.getvalue())
        report = json.loads(stdout.getvalue())
        self.assertTrue(report["valid"])
        self.assertEqual(report["errors"], [])

    def test_rejects_missing_band(self) -> None:
        document = _load_shipped_document()
        del document["materials"]["stone"]["absorption"]["high"]
        errors = validator.validate(document)
        self.assertTrue(any("missing key 'high'" in err for err in errors), errors)

    def test_rejects_non_finite_nan_and_infinity(self) -> None:
        shipped_text = SHIPPED_FILE.read_text(encoding="utf-8")
        for token in ("NaN", "Infinity", "-Infinity"):
            with self.subTest(token=token):
                corrupted = shipped_text.replace("0.04", token, 1)
                with self.assertRaises(validator.AcousticMaterialsError):
                    validator.strict_loads(corrupted)

        for value in (float("nan"), float("inf"), float("-inf")):
            with self.subTest(value=value):
                document = _load_shipped_document()
                document["materials"]["stone"]["absorption"]["mid"] = value
                errors = validator.validate(document)
                self.assertTrue(any("finite" in err for err in errors), errors)

    def test_rejects_out_of_range_values(self) -> None:
        for bad_value in (-0.001, 1.001, -1.0, 2.5):
            with self.subTest(bad_value=bad_value):
                document = _load_shipped_document()
                document["materials"]["wood"]["scattering"]["low"] = bad_value
                errors = validator.validate(document)
                self.assertTrue(any("out of range" in err for err in errors), errors)

    def test_rejects_boolean_as_band_coefficient(self) -> None:
        document = _load_shipped_document()
        document["materials"]["glass"]["transmission"]["low"] = True
        errors = validator.validate(document)
        self.assertTrue(any("expected a finite number" in err for err in errors), errors)

    def test_rejects_missing_required_material(self) -> None:
        for required_id in validator.REQUIRED_MATERIAL_IDS:
            with self.subTest(required_id=required_id):
                document = _load_shipped_document()
                del document["materials"][required_id]
                errors = validator.validate(document)
                self.assertTrue(
                    any(f"missing required material '{required_id}'" in err for err in errors),
                    errors,
                )

    def test_rejects_unknown_schema(self) -> None:
        document = _load_shipped_document()
        document["schema"] = "luminumbra.acoustic_materials.v99"
        errors = validator.validate(document)
        self.assertTrue(any("/schema" in err for err in errors), errors)

    def test_rejects_unknown_fields_at_every_level(self) -> None:
        root_extra = _load_shipped_document()
        root_extra["extra_root"] = 1
        self.assertTrue(
            any("unknown key 'extra_root'" in err for err in validator.validate(root_extra))
        )

        mat_extra = _load_shipped_document()
        mat_extra["materials"]["stone"]["extra_prop"] = {"low": 0.1, "mid": 0.1, "high": 0.1}
        self.assertTrue(
            any("unknown key 'extra_prop'" in err for err in validator.validate(mat_extra))
        )

        band_extra = _load_shipped_document()
        band_extra["materials"]["stone"]["absorption"]["ultra"] = 0.5
        self.assertTrue(
            any("unknown key 'ultra'" in err for err in validator.validate(band_extra))
        )

    def test_rejects_stone_as_default_dynamic_material(self) -> None:
        document = _load_shipped_document()
        document["default_dynamic_material"] = "stone"
        errors = validator.validate(document)
        self.assertTrue(any("/default_dynamic_material" in err for err in errors), errors)

    def test_rejects_duplicate_json_keys(self) -> None:
        duplicate_text = (
            '{"schema": "luminumbra.acoustic_materials.v1", '
            '"schema": "luminumbra.acoustic_materials.v1"}'
        )
        with self.assertRaises(validator.AcousticMaterialsError):
            validator.strict_loads(duplicate_text)

    def test_rejects_invalid_material_identifier(self) -> None:
        document = _load_shipped_document()
        document["materials"]["Invalid-Name"] = copy.deepcopy(document["materials"]["stone"])
        errors = validator.validate(document)
        self.assertTrue(any("material id must match" in err for err in errors), errors)

    def test_cli_returns_nonzero_on_invalid_file(self) -> None:
        document = _load_shipped_document()
        del document["materials"]["snow"]["absorption"]["low"]
        with tempfile.TemporaryDirectory() as tmp:
            bad_path = Path(tmp) / "acoustic_materials.json"
            bad_path.write_text(json.dumps(document), encoding="utf-8")
            stdout = io.StringIO()
            stderr = io.StringIO()
            with redirect_stdout(stdout), redirect_stderr(stderr):
                rc = validator.main(["--file", str(bad_path)])
            self.assertEqual(rc, 1)
            self.assertIn("missing key 'low'", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
