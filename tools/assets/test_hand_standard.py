#!/usr/bin/env python3
"""Tests for hand_standard.py: crafted good and bad hands and items.

Every bad case breaks exactly one rule of the shared hand standard and must be named in plain
words; every good case must pass untouched, so a checker that says nothing or everything fails.
"""
from __future__ import annotations

import contextlib
import copy
import io
import json
import math
import struct
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import hand_standard as hs  # noqa: E402
import item_fixtures  # noqa: E402

STD = hs.load_standard()
GRIP = STD["grip_point"]["offset_from_wrist_mm"]


def mirrored(vector, side):
    return vector if side == "r" else [-vector[0], vector[1], vector[2]]


SEGMENT_MM = 40.0   # three joints, two 40 mm segments: long enough for hold wrap and pointer reach
CURL_MM = 15.0      # of each segment, toward the closing side of the hand


def hand_nodes(side, grip_shift=(0, 0, 0), grip_turn_deg=0.0, palm_scale=1.0, drop=(), names=None,
               digits_from="own", digits_turned=False, swap_pointer_hold=False, roll_deg=0.0,
               thumb_z=25.0):
    """Joints of one hand as (name, parent, translation in mm, rotation) rows.

    Forearm at the origin, wrist 250 mm down it. The three non-thumb digit roots follow the
    accepted layout (65.6 mm across); palm_scale widens that spread about its middle. Each digit
    is three joints that run down the hand and curl toward its closing side. digits_from="other"
    builds the digits as the other hand has them (the left hand with right-hand digits),
    digits_turned turns them half a turn about the forearm axis, roll_deg rolls the forearm bone
    about its length with the hand below it turned back, so that its world pose does not change.
    """
    names = names or {"pointer": "pointer", "hold": "hold", "follower": "hold_f1"}
    roots = {names["pointer"]: (6.5, -87.5, 47.0), names["hold"]: (-4.7, -92.5, 16.5),
             names["follower"]: (-11.0, -97.8, -15.3)}
    if swap_pointer_hold:
        roots[names["pointer"]], roots[names["hold"]] = roots[names["hold"]], roots[names["pointer"]]
    centre = [sum(v[i] for v in roots.values()) / 3 for i in range(3)]
    spin = math.radians(roll_deg) / 2
    rows = [(f"forearm_{side}", None, (0, 0, 0), [0, math.sin(spin), 0, math.cos(spin)] if roll_deg else None),
            (f"hand_{side}", f"forearm_{side}", (0, -250.0, 0),
             [0, -math.sin(spin), 0, math.cos(spin)] if roll_deg else None)]
    half = math.radians(grip_turn_deg) / 2
    turn = [0, 0, math.sin(half) * (1 if side == "r" else -1), math.cos(half)]
    grip = [GRIP[i] + grip_shift[i] for i in range(3)]
    rows.append((f"grip_{side}", f"hand_{side}", tuple(mirrored(grip, side)), turn))
    digits = {digit: tuple(centre[i] + (root[i] - centre[i]) * palm_scale for i in range(3))
              for digit, root in roots.items()}
    digits["thumb"] = (30.0, -70.0, thumb_z)
    built = side if digits_from == "own" else "r" if side == "l" else "l"
    segment = (CURL_MM, -math.sqrt(SEGMENT_MM ** 2 - CURL_MM ** 2), 0.0)
    if digits_turned:
        digits = {d: (-r[0], r[1], -r[2]) for d, r in digits.items()}
        segment = (-segment[0], segment[1], segment[2])
    for digit, root in digits.items():
        for n in (1, 2, 3):
            rows.append((f"{digit}_{n}_{side}", f"hand_{side}" if n == 1 else f"{digit}_{n - 1}_{side}",
                         tuple(mirrored(root, built)) if n == 1 else tuple(mirrored(segment, built)),
                         None))
    return [row for row in rows if row[0] not in drop]


def skeleton_document(drop=(), legacy_names=False, **moves):
    """The glTF document of both hands; moves={'r': {...}} changes one side (see hand_nodes)."""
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
    return {"nodes": nodes}


def skeleton(**kwargs):
    return hs.Skeleton(skeleton_document(**kwargs))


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

    def test_left_digits_built_like_the_right_hand_fail_and_name_the_side(self):
        text = self.faults(skeleton(l={"digits_from": "other"}))
        self.assertIn("left hand: the pointer digit pointer_1_l to pointer_3_l closes away from", text)
        self.assertNotIn("right hand: the", text)

    def test_hand_turned_half_a_turn_about_the_forearm_fails(self):
        text = self.faults(skeleton(r={"digits_turned": True}))
        self.assertIn("closes away from the grip side", text)
        self.assertIn("the digit roots are in the wrong order", text)

    def test_pointer_and_hold_roots_in_swapped_places_fail(self):
        text = self.faults(skeleton(r={"swap_pointer_hold": True}))
        self.assertIn("pointer_1_r (pointer) must lie nearer the thumb side than hold_1_r", text)

    def test_thumb_on_the_far_side_of_the_holders_fails(self):
        self.assertIn("thumb_1_r lies on the far side of hold_1_r",
                      self.faults(skeleton(r={"thumb_z": -30.0})))

    def test_digit_that_hardly_closes_fails(self):
        sk = skeleton()
        for name in ("pointer_2_r", "pointer_3_r"):
            sk.world[name][0, 3] = sk.world["pointer_1_r"][0, 3] + 0.005 * (
                1 if name == "pointer_2_r" else 2)
        self.assertIn("the pointer digit pointer_1_r to pointer_3_r closes hardly toward",
                      self.faults(sk))

    def test_short_holders_that_cannot_close_around_the_widest_grip_fail(self):
        sk = skeleton()
        for name in ("hold_2_r", "hold_3_r"):
            sk.world[name][:3, 3] = sk.world["hold_1_r"][:3, 3]
        self.assertIn("cannot close around", self.faults(sk))


def hand_glb(path, palm_gap=18.0, skin=True, mesh=True, bind_shift_mm=0.0, bare=(), **moves):
    """A model file with both hands: the skeleton of skeleton_document and, when asked, a skin on
    every node with a mesh that has a palm surface palm_gap mm from each grip point and a patch on
    each digit root. bind_shift_mm binds the skin with the right hand's joint that far off its node
    pose; bare lists digit roots that get no mesh."""
    document = dict(skeleton_document(**moves), asset={"version": "2.0"})
    pose = hs.Skeleton(document)
    count = len(document["nodes"])
    document["scenes"] = [{"nodes": [i for i, n in enumerate(document["nodes"])
                                     if not any(i in m.get("children", []) for m in document["nodes"])]}]
    document["scene"] = 0
    blob = bytearray()

    def add(array, kind, component):
        data = np.asarray(array, dtype="<f4" if component == 5126 else "<u2")
        document.setdefault("bufferViews", []).append(
            {"buffer": 0, "byteOffset": len(blob), "byteLength": data.nbytes})
        blob.extend(data.tobytes())
        document.setdefault("accessors", []).append(
            {"bufferView": len(document["bufferViews"]) - 1, "componentType": component,
             "count": len(data), "type": kind})
        return len(document["accessors"]) - 1

    names = [n["name"] for n in document["nodes"]]
    if skin:
        shifted = {n: pose.by_index[i].copy() for i, n in enumerate(names)}
        shifted["hand_r"][0, 3] += bind_shift_mm / 1000.0
        inverse = [np.linalg.inv(shifted[n]).T.reshape(-1) for n in names]
        document["skins"] = [{"joints": list(range(count)), "inverseBindMatrices": add(inverse, "MAT4", 5126)}]
    if mesh:
        positions, joints, weights = [], [], []

        def vertex(point_mm, joint):
            positions.append(np.asarray(point_mm) / 1000.0)
            joints.append([names.index(joint), 0, 0, 0])
            weights.append([1.0, 0.0, 0.0, 0.0])

        for side in "rl":
            grip = pose.point(f"grip_{side}")
            for offset in ((1, 0, 0), (-1, 0, 0), (0, 0, 1), (0, 0, -1)):
                vertex(grip + palm_gap * np.array(offset), f"hand_{side}")
            for name in names:
                if name.endswith(f"_1_{side}") and name.split("_1_")[0] not in bare:
                    for offset in ((1, 0, 0), (-1, 0, 0), (0, 1, 0)):
                        vertex(pose.point(name) + 3 * np.array(offset), name)
        attributes = {"POSITION": add(positions, "VEC3", 5126), "JOINTS_0": add(joints, "VEC4", 5123),
                      "WEIGHTS_0": add(weights, "VEC4", 5126)}
        document["meshes"] = [{"primitives": [{"attributes": attributes}]}]
        document["nodes"].append({"name": "Body", "mesh": 0, **({"skin": 0} if skin else {})})
        document["scenes"][0]["nodes"].append(count)
    item_fixtures.write_glb(path, document, blob)
    return path


class ModelFileCases(unittest.TestCase):
    """The skinned mesh as the file has it, read through the command line."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stderr(err):
            code = hs.main([str(a) for a in argv], out)
        return code, out.getvalue() + err.getvalue()

    def test_skinned_hand_passes_and_reports_where_the_palm_surface_lies(self):
        code, text = self.run_main(hand_glb(self.dir / "ok.glb"), "--measure")
        self.assertEqual((code, "FAIL" in text), (0, False), text)
        self.assertIn("palm_surface_mm=18.0", text)

    def test_joints_without_skin_and_mesh_fail(self):
        for label, kind in (("nothing", dict(skin=False, mesh=False)),
                            ("mesh without skin", dict(skin=False))):
            with self.subTest(label):
                code, text = self.run_main(hand_glb(self.dir / "bare.glb", **kind))
                self.assertEqual(code, 1, text)
                self.assertIn("the file has no skinned mesh", text)

    def test_skin_bound_in_another_pose_than_the_node_pose_fails(self):
        code, text = self.run_main(hand_glb(self.dir / "bind.glb", bind_shift_mm=5.0))
        self.assertEqual(code, 1, text)
        self.assertIn("right hand: the skin was bound with hand_r 5.0 mm from where the node pose", text)

    def test_palm_surface_far_from_or_inside_the_grip_point_fails(self):
        for gap in (3.0, 40.0):
            with self.subTest(gap=gap):
                code, text = self.run_main(hand_glb(self.dir / "palm.glb", palm_gap=gap))
                self.assertEqual(code, 1, text)
                self.assertRegex(text, r"right hand: the palm surface lies \d+\.\d mm from grip_r; handles of 22-45")

    def test_digit_root_without_mesh_is_named(self):
        code, text = self.run_main(hand_glb(self.dir / "bare_digit.glb", bare=("pointer",)))
        self.assertEqual(code, 1, text)
        self.assertIn("no mesh is skinned to the pointer digit (pointer_1_r to pointer_3_r)", text)

    def test_hand_that_is_not_readable_exits_2_not_1(self):
        document = dict(skeleton_document(), asset={"version": "2.0"}, scenes=[{"nodes": [0]}], scene=0)
        document["nodes"][2]["rotation"] = [0, 0, 0, 0]
        path = self.dir / "zero.glb"
        item_fixtures.write_glb(path, document, bytearray())
        code, text = self.run_main(path)
        self.assertEqual(code, 2, text)
        self.assertIn("unit quaternion", text)

    def test_contract_without_a_socket_and_a_skinned_item_part_exit_2(self):
        sheet = {"schema": hs.SHEET_SCHEMA, "id": "probe", "model": "m.glb", "grips": [{"kind": "round"}]}
        path = self.dir / "sheet.json"
        path.write_text(json.dumps(sheet), encoding="utf-8")
        self.assertEqual(self.run_main("--item", path, "--item-model", hand_glb(self.dir / "m.glb"))[0], 2)
        sheet["grips"] = [{"socket": "grip_r", "parts": ["Body"]}]
        path.write_text(json.dumps(sheet), encoding="utf-8")
        code, text = self.run_main("--item", path, "--item-model", hand_glb(self.dir / "m.glb"))
        self.assertEqual(code, 2, text)


class SkeletonFileCases(unittest.TestCase):
    """What a file may hold before any hand can be measured, and how bones are found."""

    def check(self, document, legacy=False):
        findings, _ = hs.check_skeleton(hs.Skeleton(document), STD, "test people", legacy)
        return "\n".join(findings.faults), findings.notes

    def test_rotation_that_is_zero_or_not_a_number_and_other_broken_numbers_are_unreadable(self):
        cases = {"zero quaternion": ("rotation", [0, 0, 0, 0], "unit quaternion"),
                 "NaN rotation": ("rotation", [math.nan, 0, 0, 1], "finite numbers"),
                 "NaN translation": ("translation", [0, math.nan, 0], "finite numbers"),
                 "infinite translation": ("translation", [0, math.inf, 0], "finite numbers"),
                 "zero scale": ("scale", [1, 0, 1], "has a zero")}
        for label, (key, value, words) in cases.items():
            with self.subTest(label):
                document = skeleton_document()
                document["nodes"][2][key] = value
                with self.assertRaisesRegex(hs.Unreadable, words):
                    hs.Skeleton(document)

    def test_rolled_forearm_bones_with_the_same_hand_pose_pass_and_measure_the_same(self):
        document = skeleton_document(l={"roll_deg": 180.0}, r={"roll_deg": 90.0})
        text, _ = self.check(document)
        self.assertEqual(text, "")
        _, numbers = hs.check_skeleton(hs.Skeleton(document), STD, "test people")
        _, plain = hs.check_skeleton(skeleton(), STD, "test people")
        for side in "rl":
            self.assertTrue(np.allclose(numbers[side]["grip_offset_mm"], plain[side]["grip_offset_mm"],
                                        atol=1e-6))

    def test_hand_with_the_standard_digit_names_passes_under_legacy_names_without_a_note(self):
        text, notes = self.check(skeleton_document(), legacy=True)
        self.assertEqual(text, "")
        self.assertEqual(notes, [])

    def test_extra_digit_missing_a_segment_is_named(self):
        text, _ = self.check(skeleton_document(drop=("hold_f1_3_r",)))
        self.assertIn("right hand: an extra digit is incomplete, hold_f1_3_r missing", text)

    def test_two_nodes_with_the_name_of_a_needed_bone_are_named(self):
        document = skeleton_document()
        document["nodes"].append({"name": "grip_r", "translation": [0.5, 0, 0]})
        text, _ = self.check(document)
        self.assertIn("2 nodes are named grip_r", text)


def prism(width_y, height_z, length=0.2, x0=-0.1):
    """Closed box along X: 12 triangles, positions in metres, centred on y and z."""
    y, z = width_y / 2, height_z / 2
    corners = [(x, yy, zz) for x in (x0, x0 + length) for yy in (-y, y) for zz in (-z, z)]
    quads = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
    triangles = [t for a, b, c, d in quads for t in ((a, b, c), (a, c, d))]
    return corners, triangles


def item_model(path, handle=(0.034, 0.034), socket=(0.0, 0.0, 0.0), control=None,
               handle_name="Handle", socket_name="grip_r", length=0.2, x0=-0.1):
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
        add_node(handle_name, mesh=add_mesh(*prism(*handle, length=length, x0=x0)))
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
        self.assertIn("mm away from the handle", text)
        self.assertNotIn("flat part", text)

    def test_grip_in_the_air_above_a_flat_part_fails(self):
        model = item_model(self.dir / "air.glb", (0.050, 0.008), socket=(0, 0, 0.020))
        text, _ = self.run_item(self.sheet(model))
        self.assertIn("16 mm away from the handle", text)

    def test_long_handle_made_of_a_few_big_faces_is_measured_where_the_grip_is(self):
        for grip_x in (0.0, 0.10, 0.15):
            with self.subTest(grip_x=grip_x):
                model = item_model(self.dir / f"long{int(grip_x * 1000)}.glb", socket=(grip_x, 0, 0),
                                   length=0.4, x0=-0.1)
                text, numbers = self.run_item(self.sheet(model))
                self.assertEqual(text, "")
                self.assertAlmostEqual(numbers["grips"]["grip_r"]["major_mm"], 34.0, delta=0.5)
                self.assertAlmostEqual(numbers["grips"]["grip_r"]["minor_mm"], 34.0, delta=0.5)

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
