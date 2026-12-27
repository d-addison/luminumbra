#!/usr/bin/env python3
"""Tests for hand_standard.py: crafted good and bad hands and items.

Every bad case breaks exactly one rule of the shared hand standard and must be named in plain
words; every good case must pass untouched, so a checker that says nothing or everything fails.
"""
from __future__ import annotations

import copy
import json
import math
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import hand_standard as hs  # noqa: E402
import item_fixtures  # noqa: E402

STD = hs.load_standard()
GRIP = STD["grip_point"]["offset_from_wrist_mm"]


def mirrored(vector, side):
    return vector if side == "r" else [-vector[0], vector[1], vector[2]]


SEGMENT_MM = 40.0   # three joints, two 40 mm segments: long enough for hold wrap and pointer reach


def hand_nodes(side, grip_shift=(0, 0, 0), grip_turn_deg=0.0, palm_scale=1.0, drop=(), names=None):
    """Joints of one hand as (name, parent, translation in mm, rotation) rows.

    Forearm at the origin with identity rotation, wrist 250 mm down it. The three non-thumb digit
    roots follow the accepted layout (65.6 mm across); palm_scale widens that spread about its
    middle. Each digit is three joints in a straight line down the hand.
    """
    names = names or {"pointer": "pointer", "hold": "hold", "follower": "hold_f1"}
    roots = {names["pointer"]: (6.5, -87.5, 47.0), names["hold"]: (-4.7, -92.5, 16.5),
             names["follower"]: (-11.0, -97.8, -15.3)}
    centre = [sum(v[i] for v in roots.values()) / 3 for i in range(3)]
    rows = [(f"forearm_{side}", None, (0, 0, 0), None), (f"hand_{side}", f"forearm_{side}",
                                                          (0, -250.0, 0), None)]
    half = math.radians(grip_turn_deg) / 2
    turn = [0, 0, math.sin(half) * (1 if side == "r" else -1), math.cos(half)]
    grip = [GRIP[i] + grip_shift[i] for i in range(3)]
    rows.append((f"grip_{side}", f"hand_{side}", tuple(mirrored(grip, side)), turn))
    digits = {digit: tuple(centre[i] + (root[i] - centre[i]) * palm_scale for i in range(3))
              for digit, root in roots.items()}
    digits["thumb"] = (30.0, -70.0, 25.0)
    for digit, root in digits.items():
        for n in (1, 2, 3):
            rows.append((f"{digit}_{n}_{side}", f"hand_{side}" if n == 1 else f"{digit}_{n - 1}_{side}",
                         tuple(mirrored(root, side)) if n == 1 else (0, -SEGMENT_MM, 0), None))
    return [row for row in rows if row[0] not in drop]


def skeleton(drop=(), legacy_names=False, **moves):
    """A Skeleton for both hands; moves={'r': {...}} changes one side (see hand_nodes)."""
    names = {"pointer": "index", "hold": "middle", "follower": "ring"} if legacy_names else None
    rows = []
    for side in "rl":
        rows += hand_nodes(side, drop=drop, names=names, **moves.get(side, {}))
    position = {row[0]: i for i, row in enumerate(rows)}
    nodes = []
    for name, parent, translation, rotation in rows:
        node = {"name": name, "translation": [v / 1000 for v in translation]}
        if rotation:
            node["rotation"] = rotation
        nodes.append(node)
    for name, parent, _, _ in rows:
        if parent in position:
            nodes[position[parent]].setdefault("children", []).append(position[name])
    return hs.Skeleton({"nodes": nodes})


class SkeletonCases(unittest.TestCase):
    def check(self, sk, legacy=False):
        findings, numbers = hs.check_skeleton(sk, STD, "test people", legacy)
        return findings, numbers

    def faults(self, sk, legacy=False):
        return "\n".join(self.check(sk, legacy)[0].faults)

    def test_standard_hands_pass_and_measure_as_built(self):
        findings, numbers = self.check(skeleton())
        self.assertEqual(findings.faults, [])
        right = numbers["r"]
        for i in range(3):
            self.assertAlmostEqual(right["grip_offset_mm"][i], GRIP[i], places=3)
        self.assertAlmostEqual(right["palm_width_mm"], STD["palm"]["width_mm"], delta=1.0)
        left = numbers["l"]
        self.assertAlmostEqual(left["grip_offset_mm"][0], -GRIP[0], places=3)

    def test_grip_in_the_wrong_place_is_named_for_that_side_only(self):
        text = self.faults(skeleton(r={"grip_shift": (11, 0, 0)}))
        self.assertIn("grip_r sits", text)
        self.assertIn("from the standard place", text)
        self.assertNotIn("grip_l sits", text)

    def test_small_grip_offset_inside_tolerance_passes(self):
        self.assertEqual(self.faults(skeleton(r={"grip_shift": (3, 0, 0)})), "")

    def test_left_grip_copied_without_mirroring_fails(self):
        text = self.faults(skeleton(l={"grip_shift": (2 * GRIP[0], 0, 0)}))
        self.assertIn("grip_l sits", text)

    def test_grip_turned_away_from_the_forearm_direction_fails(self):
        self.assertIn("degrees away from the standard direction",
                      self.faults(skeleton(r={"grip_turn_deg": 20})))

    def test_missing_grip_socket_is_named(self):
        text = self.faults(skeleton(drop=("grip_l",)))
        self.assertIn("grip_l is missing", text)

    def test_palm_twelve_percent_wide_fails_and_eight_percent_passes(self):
        wide = self.faults(skeleton(r={"palm_scale": 1.12}))
        self.assertIn("palm is", wide)
        self.assertIn("wider", wide)
        narrow = self.faults(skeleton(r={"palm_scale": 0.88}))
        self.assertIn("narrower", narrow)
        self.assertEqual(self.faults(skeleton(r={"palm_scale": 1.08})), "")

    def test_each_missing_working_group_is_named(self):
        for group in ("thumb", "pointer", "hold"):
            text = self.faults(skeleton(drop=(f"{group}_3_r",)))
            self.assertIn(f"the {group} group is incomplete, {group}_3_r missing", text)

    def test_delivered_digit_names_fail_strictly_and_pass_as_legacy_with_a_note(self):
        old = skeleton(legacy_names=True)
        self.assertIn("pointer group is incomplete", self.faults(old))
        findings, _ = self.check(old, legacy=True)
        self.assertEqual(findings.faults, [])
        self.assertTrue(any("index/middle/ring" in n for n in findings.notes))

    def test_short_holders_that_cannot_close_around_the_widest_grip_fail(self):
        sk = skeleton()
        for name in ("hold_2_r", "hold_3_r"):
            sk.world[name][:3, 3] = sk.world["hold_1_r"][:3, 3]
        self.assertIn("cannot close around", self.faults(sk))


def prism(width_y, height_z, length=0.2, x0=-0.1):
    """Closed box along X: 12 triangles, positions in metres, centred on y and z."""
    y, z = width_y / 2, height_z / 2
    corners = [(x, yy, zz) for x in (x0, x0 + length) for yy in (-y, y) for zz in (-z, z)]
    quads = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
    triangles = [t for a, b, c, d in quads for t in ((a, b, c), (a, c, d))]
    return corners, triangles


def item_model(path, handle=(0.034, 0.034), socket=(0.0, 0.0, 0.0), control=None,
               handle_name="Handle", socket_name="grip_r"):
    """A GLB with one box handle along X, an empty grip node and an optional small control box
    centred at control (metres)."""
    blob = bytearray()
    doc = {"asset": {"version": "2.0"}, "scenes": [{"nodes": []}], "scene": 0, "nodes": [],
           "meshes": [], "accessors": [], "bufferViews": []}

    def add_mesh(corners, triangles):
        pos = struct.pack("<" + "f" * 3 * len(corners), *[c for p in corners for c in p])
        idx = struct.pack("<" + "H" * 3 * len(triangles), *[i for t in triangles for i in t])
        for data, target in ((pos, 34962), (idx, 34963)):
            blob.extend(bytes(-len(blob) % 4))
            doc["bufferViews"].append({"buffer": 0, "byteOffset": len(blob),
                                       "byteLength": len(data), "target": target})
            blob.extend(data)
        base = len(doc["accessors"])
        lows = [min(p[i] for p in corners) for i in range(3)]
        highs = [max(p[i] for p in corners) for i in range(3)]
        doc["accessors"] += [
            {"bufferView": len(doc["bufferViews"]) - 2, "componentType": 5126,
             "count": len(corners), "type": "VEC3", "min": lows, "max": highs},
            {"bufferView": len(doc["bufferViews"]) - 1, "componentType": 5123,
             "count": 3 * len(triangles), "type": "SCALAR"}]
        doc["meshes"].append({"primitives": [{"attributes": {"POSITION": base}, "indices": base + 1}]})
        return len(doc["meshes"]) - 1

    def add_node(name, **attrs):
        doc["scenes"][0]["nodes"].append(len(doc["nodes"]))
        doc["nodes"].append(dict(name=name, **attrs))

    if handle is not None:
        add_node(handle_name, mesh=add_mesh(*prism(*handle)))
    if socket_name:
        add_node(socket_name, translation=list(socket))
    if control is not None:
        add_node("Trigger", mesh=add_mesh(*prism(0.01, 0.01, length=0.01, x0=-0.005)),
                 translation=list(control))
    item_fixtures.write_glb(path, doc, blob)
    return path


class ItemCases(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def sheet(self, model, kind="auto", controls=(), parts=("Handle",), socket="grip_r"):
        return {"schema": hs.SHEET_SCHEMA, "id": "probe", "model_path": model,
                "grips": [{"socket": socket, "kind": kind, "parts": list(parts)}],
                "controls": list(controls)}

    def run_item(self, sheet):
        findings, numbers = hs.check_item(sheet, STD)
        return "\n".join(findings.faults), numbers

    def test_round_handles_inside_the_range_pass_and_are_measured(self):
        text, numbers = self.run_item(self.sheet(item_model(self.dir / "a.glb", (0.034, 0.034))))
        self.assertEqual(text, "")
        grip = numbers["grips"]["grip_r"]
        self.assertAlmostEqual(grip["major_mm"], 34.0, delta=0.5)
        self.assertEqual(grip["kind"], "round")

    def test_handle_too_thin_or_too_thick_is_named(self):
        thin, _ = self.run_item(self.sheet(item_model(self.dir / "t.glb", (0.018, 0.018))))
        self.assertIn("outside the round-grip range 22-45 mm", thin)
        self.assertIn("cannot close fully", thin)
        thick, _ = self.run_item(self.sheet(item_model(self.dir / "k.glb", (0.052, 0.052))))
        self.assertIn("outside the round-grip range", thick)
        self.assertIn("cannot close around it", thick)

    def test_elongated_handle_with_a_thin_side_fails_round(self):
        text, _ = self.run_item(self.sheet(item_model(self.dir / "o.glb", (0.050, 0.020)),
                                           kind="round"))
        self.assertIn("outside the round-grip range", text)

    def test_flat_part_thickness_decides(self):
        good, numbers = self.run_item(self.sheet(item_model(self.dir / "f.glb", (0.040, 0.008))))
        self.assertEqual(good, "")
        self.assertEqual(numbers["grips"]["grip_r"]["kind"], "flat")
        bad, _ = self.run_item(self.sheet(item_model(self.dir / "g.glb", (0.040, 0.016)),
                                          kind="flat"))
        self.assertIn("flat part", bad)
        self.assertIn("outside 3-12 mm", bad)

    def test_trigger_inside_the_pointer_band_passes_outside_fails(self):
        for distance, expect in ((0.065, None), (0.040, "Too close"), (0.090, "Too far")):
            model = item_model(self.dir / f"c{int(distance * 1000)}.glb", control=(0, 0, distance))
            controls = [{"id": "trigger", "node": "Trigger", "socket": "grip_r", "digit": "pointer"}]
            text, numbers = self.run_item(self.sheet(model, controls=controls))
            self.assertAlmostEqual(numbers["controls"]["trigger"], distance * 1000, delta=0.5)
            if expect is None:
                self.assertEqual(text, "")
            else:
                self.assertIn(expect, text)
                self.assertIn("55-75 mm", text)

    def test_control_beyond_the_hands_own_reach_is_named_even_for_the_thumb(self):
        model = item_model(self.dir / "r.glb", control=(0, 0, 0.140))
        controls = [{"id": "trigger", "node": "Trigger", "socket": "grip_r", "digit": "thumb"}]
        findings, _ = hs.check_item(self.sheet(model, controls=controls), STD,
                                    {"r": {"thumb_reach_mm": 120.0}})
        self.assertTrue(any("further than the thumb of this hand stretches" in f
                            for f in findings.faults))

    def test_grip_socket_away_from_the_handle_fails(self):
        model = item_model(self.dir / "s.glb", socket=(0, 0, 0.060))
        text, _ = self.run_item(self.sheet(model))
        self.assertIn("mm beside the middle of the handle", text)
        self.assertNotIn("flat part", text)

    def test_missing_socket_or_unnamed_grip_is_named(self):
        model = item_model(self.dir / "m.glb", socket_name=None)
        self.assertIn("the model has no grip_r node", self.run_item(self.sheet(model))[0])
        self.assertIn("names no grip_r or grip_l",
                      self.run_item(self.sheet(model, socket="grip_x"))[0])

    def test_a_listed_part_that_is_not_in_the_model_fails(self):
        model = item_model(self.dir / "p.glb")
        text, _ = self.run_item(self.sheet(model, parts=("Handle", "Blade")))
        self.assertIn("the part 'Blade' held at grip_r is not in the model", text)

    def test_contract_adaptor_reads_what_the_bell_contract_holds_and_where_its_pad_is(self):
        item_fixtures.author(self.dir / "bell")
        sheet = hs.read_sheet(self.dir / "bell" / "bell.json", self.dir / "bell" / "bell.glb")
        self.assertEqual(sheet["grips"], [{"socket": "grip_r", "kind": "auto", "parts": ["Handle"]}])
        self.assertEqual(sheet["controls"][0]["digit"], "thumb")
        findings, numbers = hs.check_item(sheet, STD)
        self.assertAlmostEqual(numbers["controls"]["pad"], 50.0, delta=0.5)
        self.assertEqual([f for f in findings.faults if "control" in f], [])


class StandardFile(unittest.TestCase):
    def test_standard_names_the_numbers_the_rule_gives(self):
        self.assertEqual(STD["round_grip_mm"], [22, 45])
        self.assertEqual(STD["flat_part_mm"], [3, 12])
        self.assertEqual(STD["control_reach_mm"], [55, 75])
        self.assertEqual(STD["palm"]["tolerance"], 0.1)
        self.assertEqual(sorted(STD["groups"]), ["hold", "pointer", "thumb"])

    def test_unknown_schema_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "x.json"
            path.write_text(json.dumps(dict(copy.deepcopy(STD), schema="other")), encoding="utf-8")
            with self.assertRaises(hs.Unreadable):
                hs.load_standard(path)


if __name__ == "__main__":
    unittest.main()
