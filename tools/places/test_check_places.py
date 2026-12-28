#!/usr/bin/env python3
"""Tests for check_places.py: a clean arrangement passes, and each look-guide limit fails on its own fault."""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_places as cp  # noqa: E402
import places_common as pc  # noqa: E402

LIMITS = pc.load_limits()
PLACE = {
    "schema": pc.PLACE_SCHEMA, "id": "fixture", "region": "wetland", "kind": "home", "users": ["x"],
    "making_level": 1, "extent_mm": [6000, 6000],
    "spots": [{"id": "door", "kind": "door", "x_mm": -4000, "z_mm": 0, "yaw_deg": 0, "radius_mm": 900, "groups": []}],
    "lines": [{"id": "walk", "width_mm": 900, "points": [[-4000, 0], [1500, 0]]}],
    "calm": [{"id": "quiet", "x_mm": 0, "z_mm": -3500, "radius_mm": 800}],
    "hidden": [{"id": "nook", "x_mm": 4500, "z_mm": -4500, "radius_mm": 500, "tags": ["t"], "min": 1, "max": 1}],
    "plant_groups": [], "wear": [{"id": "w1", "kind": "trodden", "at": "walk", "radius_mm": 450, "strength": 100, "count": 2}],
    "views": [{"id": "v1", "x_mm": -3500, "z_mm": 0, "yaw_deg": 90, "fov_deg": 180, "range_mm": 9000, "plants": "required"}],
}
KINDS = ["raincomb", "hollow-reed", "ribbon-weed", "fibre-plant", "glass-sedge", "tile-back"]


def thing(i, kind, ref, x, z, **extra):
    base = {"id": i, "group": "g", "spot": "door", "kind": kind, "ref": ref, "layer": "now",
            "x_mm": x, "y_mm": 0, "z_mm": z, "radius_mm": 150, "small": kind != "plant",
            "hidden": False, "support": "ground", "support_y_mm": 0, "ground_min_mm": 0,
            "ground_max_mm": 0, "sink_mm": 60, "age": 10, "scale_permille": 1000,
            "lean_deg": 0, "state": "none"}
    base.update(extra)
    return base


def good():
    things = []
    layers = ["past", "recent", "now"]
    for i in range(12):
        things.append(thing(100 + i, "kit", f"part-{i}", 2000 + 350 * i % 2000, 3000 + 400 * (i // 6),
                            layer=layers[i % 3]))
    for i, kind in enumerate(KINDS):
        things.append(thing(200 + i, "plant", kind, 2500 + 400 * i, -2500, group="pg", age=20 * i,
                            scale_permille=800 + 60 * i, lean_deg=3 * i, small=False))
    things.append(thing(300, "item", "stone", 4500, -4500, hidden=True, spot="nook", layer="past"))
    return {"schema": pc.ARRANGEMENT_SCHEMA, "place": "fixture", "seed": 1,
            "site": {"x_mm": 0, "z_mm": 0, "quarter_turns": 0}, "things": things,
            "groups": [{"id": "g", "placed": 12, "min": 12, "max": 12}],
            "wear": [{"source": "w1", "kind": "trodden", "x_mm": 0, "z_mm": 0, "radius_mm": 450, "strength": 100}]}


def run(arrangement=None, place=None):
    return cp.check(place or PLACE, arrangement or good(), LIMITS)


class CheckPlacesTest(unittest.TestCase):
    def failures(self, mutate=None, place_mutate=None):
        arrangement = good()
        place = copy.deepcopy(PLACE)
        if mutate:
            mutate(arrangement)
        if place_mutate:
            place_mutate(place)
        return run(arrangement, place)[0]

    def assertFails(self, text, **kwargs):
        failures = self.failures(**kwargs)
        self.assertTrue(any(text in f for f in failures), f"expected {text!r} in {failures}")

    def test_clean_arrangement_passes_and_counts(self):
        failures, metrics = run()
        self.assertEqual(failures, [])
        self.assertEqual(metrics["views"]["v1"]["small"], 12)
        self.assertEqual(metrics["views"]["v1"]["plant_kinds"], 6)

    def test_too_few_small_things_per_view(self):
        self.assertFails("small things", mutate=lambda a: a["things"].__delitem__(slice(0, 3)))

    def test_hidden_things_do_not_count_as_seen(self):
        def hide(a):
            for t in a["things"][:3]:
                t["hidden"] = True
        self.assertFails("small things", mutate=hide)

    def test_too_few_plant_kinds(self):
        def same_kind(a):
            for t in a["things"]:
                if t["kind"] == "plant" and t["ref"] != "raincomb":
                    t["ref"] = "hollow-reed" if t["id"] % 2 else "raincomb"
        self.assertFails("plant kinds", mutate=same_kind)

    def test_repeated_plants(self):
        def repeat(a):
            plants = [t for t in a["things"] if t["kind"] == "plant"]
            for key in ("age", "scale_permille", "lean_deg"):
                plants[1][key] = plants[0][key]
            plants[1]["ref"] = plants[0]["ref"]
        self.assertFails("repeated plants", mutate=repeat)

    def test_small_variation_inside_a_bucket_still_repeats(self):
        def nearly(a):
            plants = [t for t in a["things"] if t["kind"] == "plant"]
            plants[1].update(ref=plants[0]["ref"], age=plants[0]["age"] + 1,
                             scale_permille=plants[0]["scale_permille"] + 10)
            plants[1]["lean_deg"] = plants[0]["lean_deg"]
        self.assertFails("repeated plants", mutate=nearly)

    def test_missing_time_layer(self):
        def no_past(a):
            for t in a["things"]:
                if t["layer"] == "past":
                    t["layer"] = "now"
        self.assertFails("no past thing", mutate=no_past)

    def test_thing_blocks_walking_line(self):
        def block(a):
            a["things"][0].update(x_mm=-1000, z_mm=300)
        self.assertFails("blocks line walk", mutate=block)

    def test_thing_blocks_door(self):
        self.assertFails("blocks door", mutate=lambda a: a["things"][0].update(x_mm=-4000, z_mm=1000))

    def test_hidden_thing_on_a_walking_line_is_refused_too(self):
        self.assertFails(
            "blocks line", mutate=lambda a: a["things"][0].update(x_mm=-1000, z_mm=0, hidden=True))

    def test_thing_in_calm_area(self):
        self.assertFails("calm area", mutate=lambda a: a["things"][0].update(x_mm=0, z_mm=-3500))

    def test_surface_things_may_sit_over_a_line(self):
        def on_surface(a):
            a["things"][0].update(x_mm=-1000, z_mm=0, support="surface", support_y_mm=700, y_mm=700)
        self.assertEqual(self.failures(mutate=on_surface), [])

    def test_floating_thing(self):
        self.assertFails("floats", mutate=lambda a: a["things"][0].update(y_mm=200))

    def test_item_on_the_ground_under_its_centre_of_a_slope_passes(self):
        def slope(a):
            a["things"][0].update(kind="item", ref="stone", y_mm=40, support_y_mm=40,
                                  ground_min_mm=0, ground_max_mm=50)
        self.assertEqual(self.failures(mutate=slope), [])

    def test_item_above_the_ground_under_its_centre_floats(self):
        def lifted(a):
            a["things"][0].update(kind="item", ref="stone", y_mm=200, support_y_mm=40,
                                  ground_min_mm=0, ground_max_mm=50)
        self.assertFails("floats", mutate=lifted)

    def test_a_thing_that_is_not_an_item_lifted_to_the_high_ground_is_refused(self):
        # It rests at the highest ground of its footprint: y equals its support, so it does not
        # "float" by that measure, but only items may stand above the lowest ground.
        def lifted(a):
            a["things"][0].update(y_mm=50, support_y_mm=50, ground_min_mm=0, ground_max_mm=50)
        self.assertFails("lowest ground", mutate=lifted)

    def test_support_outside_the_ground_span_is_refused(self):
        def outside(a):
            a["things"][0].update(kind="item", ref="stone", y_mm=300, support_y_mm=300,
                                  ground_min_mm=0, ground_max_mm=50)
        self.assertFails("outside the ground", mutate=outside)

    def test_sunk_thing(self):
        def sink(a):
            a["things"][0].update(y_mm=-300, support_y_mm=-300, ground_min_mm=-300, ground_max_mm=0)
        self.assertFails("is sunk", mutate=sink)

    def test_slope_inside_sink_allowance_passes(self):
        def slope(a):
            a["things"][0].update(y_mm=-50, support_y_mm=-50, ground_min_mm=-50, ground_max_mm=0)
        self.assertEqual(self.failures(mutate=slope), [])

    def test_item_off_its_surface(self):
        def off(a):
            a["things"][0].update(support="surface", support_y_mm=700, y_mm=0)
        self.assertFails("off its surface", mutate=off)

    def test_dropped_group(self):
        self.assertFails("below minimum", mutate=lambda a: a["groups"][0].update(placed=9))

    def test_hidden_find_missing_or_outside(self):
        self.assertFails("finds, need", mutate=lambda a: a["things"].pop())
        self.assertFails("outside nook", mutate=lambda a: a["things"][-1].update(x_mm=3500))

    def test_hidden_finds_include_a_real_item(self):
        def kit(a):
            a["things"][-1].update(kind="kit", ref="sealed-jar")
        self.assertFails("real item", mutate=kit)

    def test_wear_without_stamps(self):
        self.assertFails("produced no stamps", mutate=lambda a: a.update(wear=[]))

    def test_outside_the_place(self):
        self.assertFails("outside the place", mutate=lambda a: a["things"][0].update(x_mm=9000))

    def test_non_identity_site_is_refused(self):
        a = good()
        a["site"]["quarter_turns"] = 1
        with self.assertRaises(ValueError):
            run(a)

    def test_command_line_exit_codes(self):
        with tempfile.TemporaryDirectory() as tmp:
            place, arrangement = Path(tmp) / "p.json", Path(tmp) / "a.json"
            place.write_text(json.dumps(PLACE), encoding="utf-8")
            arrangement.write_text(json.dumps(good()), encoding="utf-8")
            tool = str(Path(cp.__file__))
            ok = subprocess.run([sys.executable, "-I", "-B", tool, str(place), str(arrangement)],
                                capture_output=True, text=True)
            self.assertEqual(ok.returncode, 0, ok.stderr)
            bad = good()
            bad["things"][0]["y_mm"] = 500
            arrangement.write_text(json.dumps(bad), encoding="utf-8")
            fail = subprocess.run([sys.executable, "-I", "-B", tool, str(place), str(arrangement)],
                                  capture_output=True, text=True)
            self.assertEqual(fail.returncode, 1)
            self.assertIn("floats", fail.stderr)
            arrangement.write_text("{", encoding="utf-8")
            broken = subprocess.run([sys.executable, "-I", "-B", tool, str(place), str(arrangement)],
                                    capture_output=True, text=True)
            self.assertEqual(broken.returncode, 2)


if __name__ == "__main__":
    unittest.main()
