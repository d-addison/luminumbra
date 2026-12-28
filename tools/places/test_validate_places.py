#!/usr/bin/env python3
"""Tests for validate_places.py and the four example places."""

from __future__ import annotations

import copy
import json
import shutil
import sys
import tempfile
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

    def test_surface_ring_wider_than_its_top(self):
        def wide(p):
            spot = p["spots"][3]
            group = next(g for g in spot["groups"] if g.get("on") == "surface")
            group["ring_max_mm"] = spot["radius_mm"] + 1
        self.assertFault("must not exceed the spot's radius_mm", wide)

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


def place_errors_with(place, limits):
    report = vp.Report()
    vp.validate_place(place, TABLES, limits, "p", report)
    return report.errors


class IdsAndCaps(unittest.TestCase):
    """The rules the C++ loader holds too: one id once in a place, and bounded counts."""

    def setUp(self):
        self.place = copy.deepcopy(PLACES["net-mender-home"])

    def assertFault(self, text, mutate):
        mutate(self.place)
        errors = place_errors(self.place)
        self.assertTrue(any(text in e for e in errors), f"expected {text!r} in {errors}")

    def test_every_kind_of_id_is_used_once(self):
        cases = {
            "group in one spot": lambda p: p["spots"][1]["groups"][1].update(id=p["spots"][1]["groups"][0]["id"]),
            "group in two spots": lambda p: p["spots"][2]["groups"][0].update(id=p["spots"][1]["groups"][0]["id"]),
            "group like a spot": lambda p: p["spots"][1]["groups"][0].update(id="door"),
            "line": lambda p: p["lines"][1].update(id=p["lines"][0]["id"]),
            "calm": lambda p: p["calm"][1].update(id=p["calm"][0]["id"]),
            "hidden": lambda p: p["hidden"][1].update(id=p["hidden"][0]["id"]),
            "plant group": lambda p: p["plant_groups"][1].update(id=p["plant_groups"][0]["id"]),
            "wear": lambda p: p["wear"][1].update(id=p["wear"][0]["id"]),
            "view": lambda p: p["views"][1].update(id=p["views"][0]["id"]),
            "hidden like a group": lambda p: p["hidden"][0].update(id=p["spots"][1]["groups"][0]["id"]),
            "view like a line": lambda p: p["views"][0].update(id=p["lines"][0]["id"]),
        }
        for name, mutate in cases.items():
            place = copy.deepcopy(PLACES["net-mender-home"])
            mutate(place)
            errors = place_errors(place)
            self.assertTrue(any("already used" in e for e in errors), f"{name}: {errors}")

    def test_the_shipped_counts_are_the_shared_caps(self):
        self.assertEqual(sorted(LIMITS["counts"]), sorted(vp.COUNT_KEYS))
        self.assertEqual(vp._caps(LIMITS)["spots"], LIMITS["counts"]["spots"])

    def test_each_cap_refuses_one_more_than_it_allows(self):
        place = PLACES["net-mender-home"]
        held = {
            "spots": len(place["spots"]),
            "groups_per_spot": max(len(s.get("groups", [])) for s in place["spots"]),
            "groups_per_place": sum(len(s.get("groups", [])) for s in place["spots"]),
            "lines": len(place["lines"]),
            "calm": len(place["calm"]),
            "hidden": len(place["hidden"]),
            "plant_groups": len(place["plant_groups"]),
            "reactions": max(len(g.get("reactions", [])) for g in place["plant_groups"]),
            "wear": len(place["wear"]),
            "views": len(place["views"]),
        }
        for key, count in held.items():
            self.assertGreater(count, 0, key)
            fits = copy.deepcopy(LIMITS)
            fits["counts"][key] = count
            self.assertEqual(place_errors_with(copy.deepcopy(place), fits), [], key)
            tight = copy.deepcopy(LIMITS)
            tight["counts"][key] = count - 1
            errors = place_errors_with(copy.deepcopy(place), tight)
            self.assertTrue(any("at most" in e for e in errors), f"{key}: {errors}")

    def test_a_table_with_too_many_entries_is_refused(self):
        tight = copy.deepcopy(LIMITS)
        tight["counts"]["entries_per_table"] = len(TABLES["home"]["entries"]) - 1
        report = vp.Report()
        vp.validate_table(copy.deepcopy(TABLES["home"]), tight, ITEMS, "t", report)
        self.assertTrue(any("at most" in e for e in report.errors), report.errors)

    def test_the_limits_file_must_name_every_cap(self):
        report = vp.Report()
        broken = copy.deepcopy(LIMITS)
        del broken["counts"]["views"]
        vp.validate_limits(broken, report)
        self.assertTrue(report.errors)
        report = vp.Report()
        broken = copy.deepcopy(LIMITS)
        broken["counts"]["views"] = 0
        vp.validate_limits(broken, report)
        self.assertTrue(report.errors)
        report = vp.Report()
        vp.validate_limits(LIMITS, report)
        self.assertEqual(report.errors, [])

    def test_the_schemas_hold_the_same_caps(self):
        counts = LIMITS["counts"]
        place = pc.load_json(pc.ROOT / "docs" / "schemas" / "place.v1.schema.json")
        table = pc.load_json(pc.ROOT / "docs" / "schemas" / "place-table.v1.schema.json")
        props = place["properties"]
        for key, cap in (("spots", "spots"), ("lines", "lines"), ("calm", "calm"),
                         ("hidden", "hidden"), ("plant_groups", "plant_groups"),
                         ("wear", "wear"), ("views", "views")):
            self.assertEqual(props[key]["maxItems"], counts[cap], key)
        self.assertEqual(place["$defs"]["spot"]["properties"]["groups"]["maxItems"],
                         counts["groups_per_spot"])
        self.assertEqual(place["$defs"]["plant_group"]["properties"]["reactions"]["maxItems"],
                         counts["reactions"])
        self.assertEqual(table["properties"]["entries"]["maxItems"], counts["entries_per_table"])


class AcrossFiles(unittest.TestCase):
    """Table ids, entry ids and place ids are unique over all the files, as in the loader."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="places-test-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        shutil.copytree(pc.PLACES_DIR, self.root / "places")

    def errors(self):
        places = self.root / "places"
        return vp.validate_all(places, places / "tables", places / "limits.json")

    def write(self, relative, doc):
        (self.root / "places" / relative).write_text(json.dumps(doc), encoding="utf-8")

    def test_the_copy_is_clean(self):
        self.assertEqual(self.errors(), [])

    def test_a_table_id_twice(self):
        self.write("tables/z-again.json", TABLES["home"])
        self.assertTrue(any("table id" in e for e in self.errors()), self.errors())

    def test_an_entry_id_in_two_tables(self):
        other = copy.deepcopy(TABLES["camp"])
        other["id"] = "z-other"
        other["entries"] = [copy.deepcopy(TABLES["home"]["entries"][0])]
        self.write("tables/z-other.json", other)
        self.assertTrue(any("entry id" in e for e in self.errors()), self.errors())

    def test_a_place_id_twice(self):
        self.write("z-again.json", PLACES["net-mender-home"])
        self.assertTrue(any("place id" in e for e in self.errors()), self.errors())

    def test_more_files_than_the_caps_allow(self):
        limits = copy.deepcopy(LIMITS)
        limits["counts"]["tables"] = 2
        self.write("limits.json", limits)
        self.assertTrue(any("table files" in e for e in self.errors()), self.errors())
        limits["counts"]["tables"] = LIMITS["counts"]["tables"]
        limits["counts"]["places"] = 3
        self.write("limits.json", limits)
        self.assertTrue(any("place files" in e for e in self.errors()), self.errors())


if __name__ == "__main__":
    unittest.main()
