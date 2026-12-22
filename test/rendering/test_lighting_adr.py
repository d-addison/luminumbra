"""Check the lighting decision record and exercise invalid edits in memory."""

import json
import re
import unittest
from pathlib import Path


RECORD = Path(__file__).resolve().parents[2] / "docs" / "lighting-adr.md"
FALLBACKS = {"Low": "unsupported", "High": "Low", "Ultra-RT": "High"}
LIST_FIELDS = ("required_capabilities", "enabled_effects")


def read_table(markdown):
    blocks = re.findall(r"^```json\n(.*?)^```$", markdown, re.MULTILINE | re.DOTALL)
    if len(blocks) != 1:
        raise ValueError("expected exactly one JSON block in the lighting record")
    return json.loads(blocks[0])


def validate(table):
    if not isinstance(table, dict) or not isinstance(table.get("tiers"), list):
        raise ValueError("expected a tiers array")
    if table.get("denoiser_order") != ["NRD", "DLSS Ray Reconstruction"]:
        raise ValueError("denoiser_order must put NRD first and DLSS Ray Reconstruction second")

    seen = set()
    for row in table["tiers"]:
        if not isinstance(row, dict):
            raise ValueError("expected a tier object")
        tier = row.get("tier")
        if not isinstance(tier, str) or tier not in FALLBACKS or tier in seen:
            raise ValueError(f"missing, unknown or duplicate tier {tier!r}")
        seen.add(tier)
        if row.get("fallback") != FALLBACKS[tier]:
            raise ValueError(f"{tier} requires fallback {FALLBACKS[tier]}")
        for field in LIST_FIELDS:
            values = row.get(field)
            if not isinstance(values, list) or not values or not all(
                isinstance(value, str) and value.strip() for value in values
            ):
                raise ValueError(f"{tier} requires a non-empty list of names in {field}")
    if missing := FALLBACKS.keys() - seen:
        raise ValueError(f"missing tiers: {sorted(missing)}")


class LightingAdrContract(unittest.TestCase):
    def setUp(self):
        self.markdown = RECORD.read_text(encoding="utf-8")
        self.table = read_table(self.markdown)

    def test_checked_in_record(self):
        validate(self.table)

    def test_only_the_bonus_tier_requires_ray_tracing(self):
        for row in self.table["tiers"]:
            with self.subTest(tier=row["tier"]):
                capabilities = set(row["required_capabilities"])
                effects = set(row["enabled_effects"])
                self.assertIn("clustered_local_lights", effects)
                rt_features = {"hardware_ray_tracing", "acceleration_structures"}
                rt_effects = {"rt_shadows", "rt_reflections", "rt_gi"}
                if row["tier"] == "Ultra-RT":
                    self.assertLessEqual(rt_features, capabilities)
                    self.assertLessEqual(rt_effects, effects)
                else:
                    self.assertFalse(rt_features & capabilities)
                    self.assertFalse(rt_effects & effects)

    def test_missing_or_ambiguous_table(self):
        for text in ("", self.markdown + "\n" + self.markdown):
            with self.assertRaisesRegex(ValueError, "exactly one JSON block"):
                read_table(text)

    def test_each_tier_is_required_once(self):
        rows = self.table["tiers"]
        for row in rows:
            with self.subTest(tier=row["tier"]):
                remaining = [other for other in rows if other is not row]
                with self.assertRaisesRegex(ValueError, "missing tiers"):
                    validate(dict(self.table, tiers=remaining))
                with self.assertRaisesRegex(ValueError, "duplicate tier"):
                    validate(dict(self.table, tiers=rows + [row]))

    def test_each_field_is_required(self):
        for index, row in enumerate(self.table["tiers"]):
            for field in ("tier", "fallback", *LIST_FIELDS):
                with self.subTest(tier=row["tier"], field=field):
                    table = read_table(self.markdown)
                    del table["tiers"][index][field]
                    with self.assertRaisesRegex(ValueError, field):
                        validate(table)

    def test_fallback_must_lead_down_to_the_floor(self):
        row = next(row for row in self.table["tiers"] if row["tier"] == "High")
        for invalid in (None, "", "  ", "High", "Ultra-RT", "unknown"):
            with self.subTest(fallback=invalid), self.assertRaisesRegex(ValueError, "fallback"):
                row["fallback"] = invalid
                validate(self.table)

    def test_capabilities_and_effects_require_names(self):
        for field in LIST_FIELDS:
            for invalid in ([], "raster", ["  "], ["raster", None]):
                with self.subTest(field=field, value=invalid), self.assertRaisesRegex(
                    ValueError, field
                ):
                    table = read_table(self.markdown)
                    table["tiers"][0][field] = invalid
                    validate(table)

    def test_denoiser_order_is_required(self):
        order = self.table.pop("denoiser_order")
        with self.assertRaisesRegex(ValueError, "denoiser_order"):
            validate(self.table)
        for invalid in (order[::-1], ["NRD"], [], None):
            with self.subTest(order=invalid), self.assertRaisesRegex(ValueError, "denoiser_order"):
                validate(dict(self.table, denoiser_order=invalid))


if __name__ == "__main__":
    unittest.main()
