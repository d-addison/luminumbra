#!/usr/bin/env python3
"""Tests of the character pack compiler's own logic. The asset processor is not run here."""

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import character_kit as kit  # noqa: E402


def vertex(joint, weight=255):
    return bytes(32) + bytes([joint, 0, 0, 0]) + bytes([weight, 0, 0, 0])


def png(path, side):
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR" + struct.pack(">II", side, side))


class CharacterKit(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def test_name_hash_is_32_bit_fnv_1a(self):
        self.assertEqual(kit.fnv1a("a"), 0xE40C292C)
        self.assertEqual(kit.fnv1a(""), 2166136261)

    def mesh(self):
        joints = [{"hash": kit.fnv1a(n), "parent": p} for n, p in (("root", -1), ("chest", 0), ("head", 1), ("jaw", 2))]
        # Four vertices: body (chest), head, jaw, body. Triangles: body, head, head, body.
        level0 = {"slots": None, "vertices": [vertex(1), vertex(2), vertex(3), vertex(1)],
                  "indices": (0, 0, 0, 1, 2, 1, 2, 1, 2, 3, 3, 3)}
        # The next level keeps two slots: chest and head.
        level1 = {"slots": (1, 2), "vertices": [vertex(0), vertex(1), vertex(0)], "indices": (0, 0, 0, 1, 1, 1, 2, 2, 2)}
        return {"joints": joints, "levels": [level0, level1]}

    def test_head_run_covers_the_triangles_of_the_head_and_what_hangs_from_it(self):
        ranges = kit.head_ranges(self.mesh(), "head")
        self.assertEqual((ranges[0]["first"], ranges[0]["count"], ranges[0]["head"]), (3, 6, 2))
        self.assertEqual((ranges[1]["first"], ranges[1]["count"], ranges[1]["head"]), (3, 3, 1))

    def test_a_mesh_without_the_head_joint_is_refused(self):
        with self.assertRaises(ValueError):
            kit.head_ranges(self.mesh(), "tail")

    def test_the_rig_correction_changes_a_copy_only(self):
        source = self.root / "rig.json"
        source.write_text(json.dumps({"roles": [{"id": "eye", "local": {"q": [0, 0, 0, 1], "t": [0, 0.07, -0.125]}},
                                                {"id": "head"}]}), encoding="utf-8")
        target = self.root / "fixed.json"
        kit.correct_rig_source(source, target, [{"role": "eye", "t": [0, 0.0384, 0.1648]}])
        self.assertEqual(json.loads(target.read_text(encoding="utf-8"))["roles"][0]["local"]["t"], [0, 0.0384, 0.1648])
        self.assertEqual(json.loads(source.read_text(encoding="utf-8"))["roles"][0]["local"]["t"], [0, 0.07, -0.125])
        with self.assertRaises(SystemExit):
            kit.correct_rig_source(source, target, [{"role": "tail", "t": [0, 0, 0]}])

    def test_the_eye_follows_the_head_and_a_clip(self):
        joints = [{"hash": kit.fnv1a("root"), "parent": -1, "t": (0, 1, 0), "q": (0, 0, 0, 1), "s": (1, 1, 1)},
                  {"hash": kit.fnv1a("head"), "parent": 0, "t": (0, 0.5, 0.2), "q": (0, 0, 0, 1), "s": (1, 1, 1)}]
        mesh = {"joints": joints}
        height, forward = kit.eye_position(mesh, None, 0.0, "head", (0, 0.1, 0.1))
        self.assertAlmostEqual(height, 1.6)
        self.assertAlmostEqual(forward, 0.3)
        clip = {"tracks": {(kit.fnv1a("head"), 0): ((0.0, 1.0), (0.0, 0.2, 0.0, 0.0, 0.4, 0.0), 3, 2)}}
        self.assertAlmostEqual(kit.eye_position(mesh, clip, 1.0, "head", (0, 0.1, 0.1))[0], 1.5)
        self.assertAlmostEqual(kit.eye_position(mesh, clip, 0.5, "head", (0, 0.1, 0.1))[1], 0.1)

    def test_the_comparison_names_each_stance_and_the_difference(self):
        races = self.root / "races.json"
        races.write_text(json.dumps({"races": {"x": {"stance_eye_mm": [1500, 958, 337],
                                                      "stance_forward_mm": [100, 533, 346]}}}), encoding="utf-8")
        lines = kit.compare_with_races({"stand": (1.468, 0.39), "crouch": (0.958, 0.533), "crawl": (0.337, 0.346)},
                                       races, "x")
        self.assertIn("stand: eye 1468 mm (race 1500, -32)", lines[0])
        self.assertIn("forward 390 mm (race 100, +290)", lines[0])
        self.assertIn("(race 958, +0)", lines[1])

    def test_the_recipe_applies_the_measured_eye(self):
        recipe = kit.load_recipe("lowhead")
        self.assertEqual(recipe["rig_corrections"], [{"role": "eye", "t": [0.0, 0.0384, 0.1648]}])
        self.assertEqual(recipe["head_joint"], "head")

    def test_a_map_over_the_ultra_limit_is_refused_before_anything_runs(self):
        source = self.root / "src"
        (source / "out").mkdir(parents=True)
        (source / "tex").mkdir()
        (source / "out" / "lowhead.glb").write_bytes(b"glb")
        (source / "out" / "lowhead.body_rig_source.json").write_text("{}", encoding="utf-8")
        png(source / "tex" / "lowhead_base.png", 8192)
        png(source / "tex" / "lowhead_normal.png", 1024)
        png(source / "tex" / "lowhead_orm.png", 1024)
        with self.assertRaisesRegex(SystemExit, "at most 4096"):
            kit.build("lowhead", source, self.root / "pack", self.root / "no-such-processor", None)
        self.assertFalse((self.root / "pack").exists())

    def test_a_map_that_is_not_square_is_refused(self):
        path = self.root / "wide.png"
        path.write_bytes(b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR" + struct.pack(">II", 1024, 512))
        self.assertEqual(kit.png_side(path), (1024, 512))


if __name__ == "__main__":
    unittest.main()
