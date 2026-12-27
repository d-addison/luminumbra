#!/usr/bin/env python3
"""Tests of the character pack compiler's own logic. The asset processor is not run here."""

import hashlib
import json
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import character_kit as kit  # noqa: E402


def vertex(joint, weight=255):
    return bytes(32) + bytes([joint, 0, 0, 0]) + bytes([weight, 0, 0, 0])


def png(path, side):
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR" + struct.pack(">II", side, side))


def delivery_maps(race):
    maps = {"albedo": f"tex/{race}_base.png", "normal": f"tex/{race}_normal.png"}
    if race != "dipsnout":
        maps["orm"] = f"tex/{race}_orm.png"
    return maps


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

    def scattered(self):
        """Neck and head triangles mixed into the body's, as a compiler that reorders leaves them."""
        joints = [{"hash": kit.fnv1a(n), "parent": p}
                  for n, p in (("root", -1), ("neck", 0), ("head", 1), ("chest", 0))]
        vertices = [vertex(3), vertex(2), vertex(1), vertex(3)]
        level0 = {"slots": None, "vertices": vertices,
                  "indices": (0, 0, 0, 2, 2, 2, 3, 3, 3, 1, 1, 1, 0, 3, 0)}
        level1 = {"slots": (3, 1, 2), "vertices": [vertex(0), vertex(1), vertex(2)],
                  "indices": (0, 0, 0, 1, 1, 1, 0, 0, 0, 2, 2, 2)}
        return {"joints": joints, "levels": [level0, level1]}

    def write_lmesh(self, path, mesh):
        """The LMS2 layout read_lmesh expects: header, level 0, joints, then the lower levels."""
        level0 = mesh["levels"][0]
        out = struct.pack("<4sIIIIffff", b"LMS2", 3, len(level0["vertices"]), len(level0["indices"]),
                          len(mesh["joints"]), 0, 0, 0, 1)
        out += b"".join(level0["vertices"]) + struct.pack(f"<{len(level0['indices'])}I", *level0["indices"])
        for joint in mesh["joints"]:
            out += struct.pack("<Ii16f3f4f3f", joint["hash"], joint["parent"], *([0.0] * 16),
                               0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0)
        out += struct.pack("<II", 0, len(mesh["levels"]))
        for level in mesh["levels"][1:]:
            out += struct.pack("<III", len(level["slots"]), len(level["vertices"]), len(level["indices"]))
            out += struct.pack(f"<{len(level['slots'])}I", *level["slots"]) + b"".join(level["vertices"])
            out += struct.pack(f"<{len(level['indices'])}I", *level["indices"])
        path.write_bytes(out)

    def test_a_scattered_neck_is_not_one_run_from_index_0(self):
        ranges = kit.head_ranges(self.scattered(), "neck")
        self.assertEqual([(r["first"], r["head"], r["covered"]) for r in ranges], [(3, 2, 3), (3, 2, 3)])
        with self.assertRaisesRegex(ValueError, "not one run from index 0"):
            kit.check_hidden_run(ranges, "x: ")

    def test_hide_first_puts_the_neck_and_head_in_one_run_from_index_0_at_every_level(self):
        path = self.root / "x.lmesh"
        self.write_lmesh(path, self.scattered())
        before = path.read_bytes()
        kit.hide_first(path, "neck")
        mesh = kit.read_lmesh(path)
        ranges = kit.head_ranges(mesh, "neck")
        self.assertEqual([(r["first"], r["count"], r["head"]) for r in ranges], [(0, 6, 2), (0, 6, 2)])
        kit.check_hidden_run(ranges)
        # Only the index order moved: same size, same vertices, the same set of triangles, and the
        # rest of the body keeps its order.
        after = path.read_bytes()
        self.assertEqual(len(after), len(before))
        original = kit.read_lmesh(self.write_and_read(before))
        for old, new in zip(original["levels"], mesh["levels"]):
            self.assertEqual(old["vertices"], new["vertices"])
            triangles = lambda level: [tuple(level["indices"][i:i + 3]) for i in range(0, len(level["indices"]), 3)]
            self.assertCountEqual(triangles(old), triangles(new))
        self.assertEqual(tuple(mesh["levels"][0]["indices"]), (2, 2, 2, 1, 1, 1, 0, 0, 0, 3, 3, 3, 0, 3, 0))
        # Doing it again changes nothing.
        kit.hide_first(path, "neck")
        self.assertEqual(path.read_bytes(), after)

    def write_and_read(self, data):
        copy = self.root / "before.lmesh"
        copy.write_bytes(data)
        return copy

    def test_hide_first_refuses_a_joint_the_mesh_does_not_have(self):
        path = self.root / "x.lmesh"
        self.write_lmesh(path, self.scattered())
        with self.assertRaises(ValueError):
            kit.hide_first(path, "tail")

    def test_a_clean_run_passes_the_check(self):
        kit.check_hidden_run([{"first": 0, "count": 6, "head": 2, "covered": 2}])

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
        # First person hides the neck's skin as well as the head: a torn neck edge shows otherwise.
        self.assertEqual(recipe["hide_joint"], "neck")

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

    def test_clip_speeds_are_positive_finite_and_for_locomotion_clips_only(self):
        self.assertEqual(kit.clip_speeds_of({}), {})
        self.assertEqual(kit.clip_speeds_of({"clip_speeds_m_s": {"walk": 1.25, "run": 6, "crawl": 0.9}}),
                         {"walk": 1.25, "run": 6.0, "crawl": 0.9})
        for bad in (0, -1.25, "fast", None, True, 20.5, float("inf"), float("nan"), [1.0]):
            with self.assertRaises(SystemExit, msg=repr(bad)):
                kit.clip_speeds_of({"clip_speeds_m_s": {"walk": bad}})
        with self.assertRaisesRegex(SystemExit, "not a locomotion clip"):
            kit.clip_speeds_of({"clip_speeds_m_s": {"idle": 1.0}})
        with self.assertRaisesRegex(SystemExit, "name a speed for each"):
            kit.clip_speeds_of({"clip_speeds_m_s": [1.25]})

    def test_every_locomotion_clip_of_the_kit_needs_a_speed(self):
        speeds = {"walk": 1.25, "jog": 3.6, "run": 6.0, "crawl": 0.9}
        clips = ["idle", "run", "stance", "walk"]
        # A speed for a clip the kit does not have is dropped; the optional jog needs none then.
        self.assertEqual(kit.pack_clip_speeds(speeds, clips), {"walk": 1.25, "run": 6.0})
        with self.assertRaisesRegex(SystemExit, "crouch_walk"):
            kit.pack_clip_speeds(speeds, clips + ["crouch_walk"])
        with self.assertRaisesRegex(SystemExit, "jog"):
            kit.pack_clip_speeds({"walk": 1.25, "run": 6.0}, clips + ["jog"])
        with self.assertRaisesRegex(SystemExit, "walk"):
            kit.pack_clip_speeds({}, clips)

    def test_the_clips_beside_the_mesh_are_listed_by_name(self):
        for name in ("lowhead.lmesh", "lowhead.idle.lanim", "lowhead.crouch_walk.lanim", "other.walk.lanim",
                     "lowhead..lanim"):
            (self.root / name).write_bytes(b"x")
        self.assertEqual(kit.staged_clips(self.root, "lowhead"), ["crouch_walk", "idle"])

    def test_action_pin_follows_only_the_verified_mesh_reorder(self):
        def put(name, data):
            (self.root / name).write_bytes(data)
            return {"file": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}

        companion = {"authority": {"roles": [{"id": "base"}, {"id": "palm"}], "chains": [],
                                   "sockets": [{"id": "carry", "role": 1, "kind": "grip"}]},
                     "visual": {"bindings": [{"role": 0}, {"role": 1}]}}
        clip = struct.pack("<4sIIf5I4f", b"LANM", 2, 1, 1, 1, 0, 1, 3, 2, 0, 0, 0, 0)
        manifest = {"mesh": put("rig.lmesh", b"old"),
                    "companion": put("rig.body_rig.json", json.dumps(companion).encode()),
                    "clips": [put("rig.move.lanim", clip)]}
        old = put("rig.body_rig.manifest.json", json.dumps(manifest).encode())["sha256"]
        document = {"schema": "luminumbra.actions.v1", "entries": [
            dict(action="use", item="tool", clip="move", style=style, variant=variant,
                 mask={"palm": 1} if variant == "upper" else "full",
                 grip="carry", contact="carry", rate=60, first=1, last=60, markers=[],
                 pivots=[], camera=[], response=[0, 0, 0])
            for style in ("realistic", "animated") for variant in ("upper", "full")
        ]}
        source = self.root / "rig.actions_source.json"
        source.write_text(json.dumps(document), encoding="utf-8")
        compiled = dict(document, manifest_sha256=old)
        put("rig.actions.json", json.dumps(compiled).encode())
        put("rig.lmesh", b"reordered")
        kit.refresh_manifest_mesh(self.root, "rig")
        publish = kit.action_set.publish
        with self.assertRaisesRegex(ValueError, "stale"):
            publish(self.root, "rig", source, "0" * 64, "carry")
        with self.assertRaisesRegex(ValueError, "socket"):
            publish(self.root, "rig", source, old, "missing")
        pin = publish(self.root, "rig", source, old, "carry")
        installed = (self.root / pin["file"]).read_bytes()
        self.assertEqual(hashlib.sha256(installed).hexdigest(), pin["sha256"])
        actual = hashlib.sha256((self.root / "rig.body_rig.manifest.json").read_bytes()).hexdigest()
        self.assertNotEqual(actual, old)
        self.assertEqual(json.loads(installed)["manifest_sha256"], actual)
        put("rig.actions.json", json.dumps(compiled).encode())
        put("rig.move.lanim", b"changed")
        with self.assertRaisesRegex(ValueError, "hash"):
            publish(self.root, "rig", source, old, "carry")
        put("rig.actions.json", b"[]")
        with self.assertRaisesRegex(ValueError, "schema"):
            publish(self.root, "rig", source, old, "carry")

    def build_with(self, rig_speeds, clips, race="lowhead"):
        """A whole build with a stand-in asset processor that writes the scattered test mesh."""
        recipe = kit.load_recipe(race)
        source = self.root / "src"
        (source / "out").mkdir(parents=True)
        (source / "tex").mkdir()
        (source / "out" / f"{race}.glb").write_bytes(b"glb")
        rig = {
            "roles": [
                {"id": "eye", "local": {"q": [0, 0, 0, 1], "t": [0, 0, 0]}},
                {"id": "hand_r"},
            ],
            "sockets": [{"id": "grip_r", "kind": "grip", "role": "hand_r"}],
        }
        if rig_speeds is not None:
            rig["clip_speeds_m_s"] = rig_speeds
        rig_path = source / "out" / f"{race}.body_rig_source.json"
        rig_path.write_text(json.dumps(rig), encoding="utf-8")
        for name in delivery_maps(race).values():
            png(source / name, 1024)
        self.write_lmesh(self.root / "fixed.lmesh", self.scattered())
        asked = []

        def processor(command):
            """What asset_processor leaves behind; a function, so that no shell or built tool is needed."""
            asked.append(command)
            if command[1] == "--encode-ktx2":
                Path(command[4]).write_bytes(b"x")
                return
            glb, mesh = Path(command[1]), Path(command[2])
            # The rig source the engine reads has no field it does not know.
            rig_text = glb.with_name(f"{race}.body_rig_source.json").read_text(encoding="utf-8")
            self.assertNotIn("clip_speeds_m_s", rig_text)
            self.assertEqual(json.loads(rig_text)["sockets"], rig["sockets"])
            shutil.copyfile(self.root / "fixed.lmesh", mesh)
            # The real processor pins the mesh it wrote in the kit manifest.
            mesh.with_name(f"{race}.body_rig.manifest.json").write_text(
                json.dumps({"mesh": {"bytes": 1, "file": f"{race}.lmesh", "sha256": "0"}}), encoding="utf-8")
            for clip in clips:
                mesh.with_name(f"{race}.{clip}.lanim").write_bytes(b"x")

        with mock.patch.object(kit, "run", processor):
            pack = kit.build(race, source, self.root / "pack", Path("asset_processor"), None)
        self.assertEqual(len(asked), 1 + len(delivery_maps(race)))
        roles = json.loads((pack / "character.json").read_text(encoding="utf-8"))["roles"]
        for role in ("player", "visitor"):
            self.assertEqual(roles[role]["hand"], rig["sockets"][0]["id"])
        return pack

    def test_the_pack_carries_the_authored_speed_of_each_clip_it_has(self):
        pack = self.build_with({"walk": 1.25, "jog": 3.6, "run": 6.0}, ["idle", "walk", "run"])
        written = json.loads((pack / "character.json").read_text(encoding="utf-8"))
        self.assertEqual(written["clip_speeds_m_s"], {"walk": 1.25, "run": 6.0})
        self.assertEqual(written["roles"]["player"]["head_hidden"][0]["first"], 0)

    def test_the_manifest_pins_the_mesh_that_is_shipped_after_the_head_moves_first(self):
        pack = self.build_with({"walk": 1.25, "run": 6.0}, ["idle", "walk", "run"])
        manifest = json.loads((pack / "lowhead.body_rig.manifest.json").read_text(encoding="utf-8"))
        shipped = (pack / "lowhead.lmesh").read_bytes()
        self.assertNotEqual(shipped, (self.root / "fixed.lmesh").read_bytes())
        self.assertEqual(manifest["mesh"]["sha256"], hashlib.sha256(shipped).hexdigest())
        self.assertEqual(manifest["mesh"]["bytes"], len(shipped))

    def test_a_jog_clip_is_carried_with_its_speed(self):
        pack = self.build_with({"walk": 1.25, "jog": 3.6, "run": 6.0}, ["idle", "walk", "jog", "run"])
        written = json.loads((pack / "character.json").read_text(encoding="utf-8"))
        self.assertEqual(written["clip_speeds_m_s"], {"walk": 1.25, "jog": 3.6, "run": 6.0})

    def test_a_build_without_a_speed_for_a_clip_makes_no_pack(self):
        for speeds in (None, {"walk": 1.25}, {"walk": 1.25, "run": 6.0}, {"walk": 1.25, "run": 0}):
            with self.assertRaisesRegex(SystemExit, "clip_speeds_m_s"):
                self.build_with(speeds, ["idle", "walk", "run", "jog"] if speeds == {"walk": 1.25, "run": 6.0}
                                else ["idle", "walk", "run"])
            self.assertFalse((self.root / "pack").exists())
            shutil.rmtree(self.root / "src")

    def test_the_dipsnout_recipe_has_no_orm_map_and_hides_from_the_neck(self):
        recipe = kit.load_recipe("dipsnout")
        self.assertEqual((recipe["race"], recipe["name"]), ("dipsnout", "dipsnout"))
        self.assertEqual(sorted(recipe["textures"]), ["albedo", "normal"], "the delivered folder has no orm map")
        self.assertEqual((recipe["head_joint"], recipe["hide_joint"], recipe["hand"]), ("head", "neck", "grip_r"))

    def test_every_recipe_builds_a_pack_from_the_delivered_layout(self):
        races = sorted(path.stem for path in (Path(kit.__file__).parent / "character_kits").glob("*.json"))
        self.assertTrue({"dipsnout", "ilo", "lowhead", "sen"} <= set(races))
        for race in races:
            with self.subTest(race=race):
                recipe = kit.load_recipe(race)
                self.assertEqual((recipe["race"], recipe["name"]), (race, race))
                self.assertEqual(recipe["glb"], f"out/{race}.glb")
                self.assertEqual(recipe["rig_source"], f"out/{race}.body_rig_source.json")
                self.assertEqual(recipe["textures"], delivery_maps(race))
                self.assertEqual((recipe["head_joint"], recipe["hide_joint"]), ("head", "neck"))
                self.assertEqual(recipe["hand"], "grip_r")
                pack = self.build_with({"walk": 1.25, "run": 6.0}, ["idle", "walk", "run"], race)
                written = json.loads((pack / "character.json").read_text(encoding="utf-8"))
                player = written["roles"]["player"]
                self.assertEqual(written["race"], race)
                self.assertEqual(player["kit"], f"{race}.body_rig.manifest.json")
                self.assertEqual({kind for kind in ("albedo", "normal", "orm") if kind in player},
                                 set(delivery_maps(race)))
                for name in [player["kit"], *(player[kind] for kind in delivery_maps(race))]:
                    self.assertTrue((pack / name).is_file(), name)
                self.assertEqual(player["head_hidden"], [{"first": 0, "count": 6}] * 2)
                self.assertNotIn("head_hidden", written["roles"]["visitor"])
                shutil.rmtree(self.root / "src")
                shutil.rmtree(pack)

    def test_the_eye_comes_from_the_recipe_or_else_from_the_rig_source(self):
        rig = self.root / "rig.json"
        rig.write_text(json.dumps({"roles": [{"id": "eye", "local": {"q": [0, 0, 0, 1], "t": [0, 0.0152, 0.1095]}}]}),
                       encoding="utf-8")
        self.assertEqual(kit.eye_in_head({"rig_corrections": []}, rig), [0, 0.0152, 0.1095])
        self.assertEqual(kit.eye_in_head({}, rig), [0, 0.0152, 0.1095])
        self.assertEqual(kit.eye_in_head({"rig_corrections": [{"role": "eye", "t": [0, 0.04, 0.16]}]}, rig),
                         [0, 0.04, 0.16])

    def test_a_recipe_with_a_normal_map_but_no_albedo_is_refused(self):
        source = self.root / "src"
        (source / "out").mkdir(parents=True)
        (source / "tex").mkdir()
        (source / "out" / "dipsnout.glb").write_bytes(b"glb")
        (source / "out" / "dipsnout.body_rig_source.json").write_text("{}", encoding="utf-8")
        original = kit.load_recipe
        try:
            kit.load_recipe = lambda race: {**original("dipsnout"), "textures": {"normal": "tex/n.png"}}
            with self.assertRaisesRegex(SystemExit, "need an albedo"):
                kit.build("dipsnout", source, self.root / "pack", self.root / "no-such-processor", None)
        finally:
            kit.load_recipe = original

    def test_a_map_that_is_not_square_is_refused(self):
        path = self.root / "wide.png"
        path.write_bytes(b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR" + struct.pack(">II", 1024, 512))
        self.assertEqual(kit.png_side(path), (1024, 512))


if __name__ == "__main__":
    unittest.main()
