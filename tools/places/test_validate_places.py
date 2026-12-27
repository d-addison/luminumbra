#!/usr/bin/env python3
"""Tests for validate_places.py and the four example places."""

from __future__ import annotations

import copy
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import places_common as pc  # noqa: E402
import validate_places as vp  # noqa: E402

LIMITS = pc.load_limits()
TABLES = {name: t for name, t in pc.load_tables().items()}
PLACES = pc.load_places()
ITEMS = pc.item_names()


def place_errors(place):
    report = vp.Report()
    vp.validate_place(place, TABLES, LIMITS, "p", report)
    return report.errors


def table_errors(table):
    report = vp.Report()
    vp.validate_table(table, LIMITS, ITEMS, "t", report)
    return report.errors


class ExamplePlaces(unittest.TestCase):
    def test_all_data_validates(self):
        self.assertEqual(vp.validate_all(pc.PLACES_DIR, pc.PLACES_DIR / "tables", pc.LIMITS_PATH), [])

    def test_four_places_in_four_regions_and_kinds(self):
        self.assertEqual(sorted(p["kind"] for p in PLACES.values()), ["camp", "home", "ruin", "workshop"])
        self.assertEqual(len({p["region"] for p in PLACES.values()}), 4)

    def test_every_place_has_the_look_guide_parts(self):
        for place in PLACES.values():
            kinds = {s["kind"] for s in place["spots"]}
            self.assertTrue({"fire", "bed", "store", "ruin_machine"} & kinds, place["id"])
            self.assertTrue(kinds & {"door", "path"}, place["id"])
            self.assertTrue({w["kind"] for w in place["wear"]} >= {"trodden", "dust"}, place["id"])
            self.assertTrue(place["calm"] and place["hidden"], place["id"])

    def test_placeholders_are_all_flagged_and_items_are_real(self):
        for table in TABLES.values():
            for entry in table["entries"]:
                if entry["kind"] == "item":
                    self.assertIn(entry["item"], ITEMS)
                    self.assertFalse(entry["placeholder"])
                else:
                    self.assertTrue(entry["placeholder"], entry["id"])

    def test_ring_tree_is_never_filler(self):
        for table in TABLES.values():
            for entry in table["entries"]:
                self.assertNotEqual(entry.get("plant"), "ring-tree")

    def test_schemas_accept_the_data(self):
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is not installed; the strict validator above still ran")
        for name, docs in (("place", PLACES.values()), ("place-table", TABLES.values())):
            schema = pc.load_json(pc.ROOT / "docs" / "schemas" / f"{name}.v1.schema.json")
            validator = jsonschema.Draft202012Validator(schema)
            for doc in docs:
                self.assertEqual([e.message for e in validator.iter_errors(doc)], [], doc["id"])


class PlaceFaults(unittest.TestCase):
    def setUp(self):
        self.place = copy.deepcopy(PLACES["net-mender-home"])

    def assertFault(self, text, mutate):
        mutate(self.place)
        errors = place_errors(self.place)
        self.assertTrue(any(text in e for e in errors), f"expected {text!r} in {errors}")

    def test_baseline_is_clean(self):
        self.assertEqual(place_errors(self.place), [])

    def test_unknown_key(self):
        self.assertFault("unknown key", lambda p: p.update(story="x"))

    def test_unknown_region(self):
        self.assertFault("region must be", lambda p: p.update(region="moon"))

    def test_spot_outside_extent(self):
        self.assertFault("x_mm", lambda p: p["spots"][1].update(x_mm=99999))

    def test_duplicate_id(self):
        self.assertFault("already used", lambda p: p["spots"][1].update(id="door"))

    def test_group_without_matching_table_entries(self):
        self.assertFault("fewer than 3", lambda p: p["spots"][1]["groups"][0].update(tags=["no_such_tag"]))

    def test_group_for_another_region_has_no_entries(self):
        self.assertFault("fewer than 3", lambda p: p.update(region="desert"))

    def test_surface_group_needs_a_top(self):
        def flat(p):
            p["spots"][3]["surface_mm"] = 0
        self.assertFault("surface_mm above 0", flat)

    def test_unreachable_work_spot(self):
        def cut(p):
            p["lines"] = [line for line in p["lines"] if line["id"] != "to-bed"]
        self.assertFault("no walking line joins 'bed'", cut)

    def test_line_touching_nothing(self):
        def stray(p):
            p["lines"].append({"id": "stray", "width_mm": 900, "points": [[8000, -5000], [9000, -5000]]})
        self.assertFault("touches no spot", stray)

    def test_calm_area_on_a_line(self):
        self.assertFault("lies on line", lambda p: p["calm"][0].update(x_mm=-2500, z_mm=0))

    def test_calm_area_over_work_things(self):
        self.assertFault("overlaps the things", lambda p: p["calm"][0].update(x_mm=3500, z_mm=-3000))

    def test_hidden_spot_on_a_line(self):
        self.assertFault("lies on line", lambda p: p["hidden"][0].update(x_mm=-2500, z_mm=0))

    def test_plant_kind_not_accepted(self):
        def bad(p):
            p["plant_groups"][0]["kinds"][0] = "oak"
        self.assertFault("kinds must be", bad)

    def test_ring_tree_refused_as_filler(self):
        def tree(p):
            p["plant_groups"][0]["kinds"][0] = "ring-tree"
        self.assertFault("kinds must be", tree)

    def test_plant_group_with_too_few_kinds(self):
        self.assertFault("kinds must be", lambda p: p["plant_groups"][0].update(kinds=p["plant_groups"][0]["kinds"][:4]))

    def test_view_with_too_few_guaranteed_things(self):
        def thin(p):
            for spot in p["spots"]:
                for group in spot["groups"]:
                    group["min"] = 0
        self.assertFault("guaranteed small things", thin)

    def test_view_with_too_few_guaranteed_plant_kinds(self):
        # A narrow view that sees no plant group at all.
        self.place["views"][2].update(yaw_deg=90, fov_deg=30)
        errors = place_errors(self.place)
        self.assertTrue(any("guaranteed plant kinds" in e for e in errors), errors)

    def test_reaction_must_name_a_spot_or_line(self):
        self.assertFault("is not a spot or line",
                         lambda p: p["plant_groups"][0]["reactions"][0].update(near="nowhere"))

    def test_wear_needs_trodden_and_dust(self):
        def drop(p):
            p["wear"] = [w for w in p["wear"] if w["kind"] != "dust"]
        self.assertFault("'dust'", drop)

    def test_view_set_needs_a_plants_view(self):
        def none(p):
            for v in p["views"]:
                v["plants"] = "none"
        self.assertFault("require plants", none)

    def test_door_clearance(self):
        def crowd(p):
            p["spots"][2].update(x_mm=-4500, z_mm=1500)
        self.assertFault("too close to door", crowd)


class TableFaults(unittest.TestCase):
    def setUp(self):
        self.table = copy.deepcopy(TABLES["home"])

    def assertFault(self, text, mutate):
        mutate(self.table["entries"])
        errors = table_errors(self.table)
        self.assertTrue(any(text in e for e in errors), f"expected {text!r} in {errors}")

    def test_baseline_is_clean(self):
        self.assertEqual(table_errors(self.table), [])

    def test_item_must_exist(self):
        item = next(e for e in self.table["entries"] if e["kind"] == "item")
        self.assertFault("not in the item catalogue", lambda es: item.update(item="golden-egg"))

    def test_item_is_never_a_placeholder(self):
        item = next(e for e in self.table["entries"] if e["kind"] == "item")
        self.assertFault("never a placeholder", lambda es: item.update(placeholder=True))

    def test_kit_must_say_placeholder(self):
        kit = next(e for e in self.table["entries"] if e["kind"] == "kit")
        self.assertFault("placeholder true", lambda es: kit.update(placeholder=False))

    def test_duplicate_entry_id(self):
        self.assertFault("duplicate id", lambda es: es[1].update(id=es[0]["id"]))

    def test_small_thing_too_wide(self):
        kit = next(e for e in self.table["entries"] if e["kind"] == "kit")
        self.assertFault("wider than", lambda es: kit.update(radius_mm=900))

    def test_unknown_entry_key(self):
        self.assertFault("unknown key", lambda es: es[0].update(story="x"))

    def test_plants_must_be_accepted(self):
        table = copy.deepcopy(TABLES["plants"])
        table["entries"][0]["plant"] = "ring-tree"
        self.assertTrue(any("accepted plant" in e for e in table_errors(table)))


if __name__ == "__main__":
    unittest.main()
