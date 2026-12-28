"""The checker that model makers run on their output must fail on what the game would refuse.

Each case builds a small pack, first one that passes and then one fault at a time.
"""

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "check_model_pack.py"
CLIPS = ("idle", "walk", "run", "stance", "crouch_walk", "grip")


def ltex(size: int = 256, channels: int = 4, magic: bytes = b"LTEX", mips: int = 1) -> bytes:
    return magic + struct.pack("<HHIIB", 1, mips, size, size, channels) + b"\0" * 8


def ktx2(size: int = 4096, mips: int | None = None, transfer: int = 1) -> bytes:
    mips = size.bit_length() if mips is None else mips
    head = b"\xabKTX 20\xbb\r\n\x1a\n" + struct.pack("<9I", 0, 1, size, size, 0, 0, 1, mips, 0)
    head += struct.pack("<I", 80) + b"\0" * 28
    return head + b"\0" * 14 + bytes([transfer]) + b"\0" * 30


def put(directory: Path, name: str, data: bytes) -> dict:
    (directory / name).write_bytes(data)
    return {"file": name, "sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}


def kit(directory: Path, clips=CLIPS, stem: str = "tall") -> None:
    manifest = {
        "schema": "luminumbra.body_rig.manifest.v2",
        "mesh": put(directory, f"{stem}.lmesh", b"mesh"),
        "companion": put(directory, f"{stem}.body_rig.json", b"rig"),
        "clips": [put(directory, f"{stem}.{c}.lanim", c.encode()) for c in clips],
        "root_paths": [],
    }
    (directory / f"{stem}.body_rig.manifest.json").write_text(json.dumps(manifest), encoding="utf-8")


SPEEDS = {"walk": 1.25, "run": 6.0, "crouch_walk": 1.8}


def character(directory: Path, speeds=SPEEDS, clips=CLIPS, **role) -> None:
    kit(directory, clips=clips)
    entry = {
        "kit": "tall.body_rig.manifest.json",
        "albedo": "a.ltex",
        "normal": "n.ltex",
        "head_hidden": [{"first": 10, "count": 20}],
        "hand": "grip_r",
    }
    entry.update(role)
    (directory / "a.ltex").write_bytes(ltex())
    (directory / "n.ltex").write_bytes(ltex())
    pack = {"schema": "luminumbra.character_pack.v1", "race": "lowhead", "roles": {"player": entry}}
    if speeds is not None:
        pack["clip_speeds_m_s"] = speeds
    (directory / "character.json").write_text(json.dumps(pack), encoding="utf-8")


def run(*args) -> tuple[int, str]:
    done = subprocess.run(
        [sys.executable, "-I", "-B", str(TOOL), *map(str, args)], capture_output=True, text=True
    )
    return done.returncode, done.stdout


class CheckModelPack(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.dir = Path(self.temp.name)

    def tearDown(self) -> None:
        self.temp.cleanup()

    def expect_error(self, text: str, *args) -> None:
        code, out = run(*args)
        self.assertEqual(code, 1, out)
        self.assertIn(text, out)

    def test_actions_require_matching_rig_timeline_and_variants(self):
        character(self.dir)
        manifest_path = self.dir / "tall.body_rig.manifest.json"
        pack_path = self.dir / "character.json"
        manifest = json.loads(manifest_path.read_bytes())
        companion = {
            "authority": {
                "roles": [{"id": "root", "parent": -1}, {"id": "palm", "parent": 0},
                          {"id": "foot", "parent": 0}],
                "chains": [{"support": True, "roles": [2]}],
                "sockets": [{"id": "grip_r", "kind": "grip", "role": 1}],
            },
            "visual": {"bindings": [{"role": i, "joint": i} for i in range(3)]},
        }
        manifest["companion"] = put(self.dir, "tall.body_rig.json", json.dumps(companion).encode())
        clip = struct.pack("<4sIIf5I4f", b"LANM", 2, 1, 1.0, 1, 0, 1, 3, 2, 0, 0, 0, 0)
        manifest["clips"].append(put(self.dir, "tall.chop.lanim", clip))
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        pack = json.loads(pack_path.read_bytes())
        entries = [
            dict(item="tool", action="chop", style=style, variant=variant, clip="chop",
                 rate=60, first=0, last=60, grip="grip_r", contact="grip_r",
                 mask={"palm": 1} if variant == "upper" else "full",
                 markers=[{"kind": "sound", "frame": 5}, {"kind": "hit", "frame": 31}],
                 camera=[], response=[1, 1, 0.1], pivots=[])
            for style in ("realistic", "animated") for variant in ("upper", "full")
        ]
        actions = {"schema": "luminumbra.actions.v1", "entries": entries,
                   "manifest_sha256": hashlib.sha256(manifest_path.read_bytes()).hexdigest()}

        def publish(document, style="animated"):
            pin = put(self.dir, "actions.json", json.dumps(document).encode())
            del pin["bytes"]
            pack["roles"]["player"]["actions"] = pin
            pack["action_style"] = style
            pack_path.write_text(json.dumps(pack), encoding="utf-8")

        publish(actions)
        code, output = run("character", self.dir)
        self.assertEqual(code, 0, output)
        (self.dir / "actions.json").write_bytes(b"changed")
        self.expect_error("action hash", "character", self.dir)
        publish(actions, "unknown")
        self.expect_error("action_style", "character", self.dir)
        publish(dict(actions, manifest_sha256="0" * 64))
        self.expect_error("stale action", "character", self.dir)
        publish(dict(actions, entries=entries[:-1]))
        self.expect_error("missing action variant", "character", self.dir)
        for change, message in [
            ({"mask": {"foot": 1, "palm": 1}}, "mask"),
            ({"mask": {"root": 0.1, "palm": 1}}, "mask"),
            ({"mask": {"palm": True}}, "mask"),
            ({"contact": "missing"}, "socket"),
            ({"clip": "absent"}, "missing action clip"),
            ({"last": 61}, "range"),
            ({"rate": False}, "rate"),
            ({"markers": entries[0]["markers"][::-1]}, "unordered"),
            ({"markers": [{"kind": "hit", "frame": 32}]}, "timing"),
            ({"pivots": [dict(id="part", parent="part", keys=[], axis=[0, 1, 0],
                              point_m=[0, 0, 0])]}, "pivot cycle"),
            ({"camera": [[7, 0, 0, 2]]}, "camera limit"),
        ]:
            with self.subTest(change=change):
                publish(dict(actions, entries=[dict(entries[0], **change), *entries[1:]]))
                self.expect_error(message, "character", self.dir)

        named = [{"frame": 31, "kind": "hit", "name": name} for name in ("blade", "haft")]
        button = dict(id="button", motion="translate", axis=[0, 0, 1], point_m=[0, 0, 0],
                      parent=None, keys=[[0, 0], [31, 0.01]])
        hinge_explicit = dict(id="hinge", motion="rotate", axis=[0, 1, 0], point_m=[0, 0, 0],
                              parent=None, keys=[[0, 0], [31, 15]])
        hinge_default = {k: v for k, v in hinge_explicit.items() if k != "motion"}
        rows = [dict(row, markers=named,
                     pivots=[hinge_explicit if row["variant"] == "upper" else hinge_default, button],
                     tip={"point_m": [0, 0, 1], "pivot": "button"}) for row in entries]
        extended = dict(actions, schema="luminumbra.actions.v2", entries=rows)
        publish(extended)
        code, output = run("character", self.dir)
        self.assertEqual(code, 0, output)
        for change, message in [
            ({"markers": [named[0], named[0]]}, "duplicate marker"),
            ({"markers": ["not_an_object"]}, "invalid marker"),
            ({"pivots": [dict(button, motion="stretch")]}, "pivot motion"),
            ({"pivots": ["not_an_object"]}, "invalid pivot"),
            ({"tip": "not_an_object"}, "item tip"),
            ({"tip": {"point_m": [0, 0, 1], "pivot": "missing"}}, "item tip"),
        ]:
            with self.subTest(change=change):
                publish(dict(extended, entries=[dict(rows[0], **change), *rows[1:]]))
                self.expect_error(message, "character", self.dir)

        publish([])
        self.expect_error("invalid action schema", "character", self.dir)
        publish(dict(extended, entries=["not_an_object"]))
        self.expect_error("unexpected or missing action fields", "character", self.dir)

        # Pin every malformed clip, manifest and action set so only decoding can reject it.
        for data, message in [
            (clip[:16], "truncated action clip"),
            (clip[:-1], "truncated action clip"),
            (clip + b"x", "action clip tail"),
            (clip[:32] + struct.pack("<I", 7) + clip[36:], "action track"),
            (clip[:36] + struct.pack("<f", 1.5) + clip[40:], "key time"),
            (clip[:-4] + struct.pack("<f", float("nan")), "key value"),
            (clip[:8] + struct.pack("<I", 2) + clip[12:] + clip[16:], "action track"),
        ]:
            with self.subTest(message=message, size=len(data)):
                manifest["clips"][-1] = put(self.dir, "tall.chop.lanim", data)
                manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                digest = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
                publish(dict(actions, manifest_sha256=digest))
                self.expect_error(message, "character", self.dir)

    def test_a_complete_character_pack_passes_and_names_what_is_missing(self) -> None:
        character(self.dir)
        races = ROOT / "data/common/game/races.json"
        code, out = run("character", self.dir, "--races", races)
        self.assertEqual(code, 0, out)
        self.assertIn("no 'crouch' clip", out)
        self.assertIn("no 'crawl' clip", out)
        self.assertIn("no 'wall_pull' clip", out)

    def test_a_kit_without_a_core_clip_is_refused(self) -> None:
        kit(self.dir, clips=("idle", "walk", "run"))
        self.expect_error("no 'stance' clip", "kit", self.dir / "tall.body_rig.manifest.json")

    def test_a_crouch_clip_stands_in_for_the_stance_clip(self) -> None:
        kit(self.dir, clips=("idle", "walk", "run", "crouch"))
        code, out = run("kit", self.dir / "tall.body_rig.manifest.json")
        self.assertEqual(code, 0, out)

    def test_a_changed_file_is_refused(self) -> None:
        kit(self.dir)
        (self.dir / "tall.walk.lanim").write_bytes(b"changed")
        self.expect_error("not the file the manifest", "kit", self.dir / "tall.body_rig.manifest.json")

    def test_a_clip_not_named_after_the_mesh_is_refused(self) -> None:
        kit(self.dir)
        manifest = json.loads((self.dir / "tall.body_rig.manifest.json").read_text(encoding="utf-8"))
        manifest["clips"][0]["file"] = "other.idle.lanim"
        (self.dir / "tall.body_rig.manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.expect_error("<mesh stem>.<clip>.lanim", "kit", self.dir / "tall.body_rig.manifest.json")

    def test_textures_must_be_what_the_game_reads(self) -> None:
        character(self.dir)
        for data, problem in (
            (ltex(size=2048), "has 1 mip levels and needs all 12"),
            (ltex(size=8192, mips=14), "8192x8192"),
            (ltex(size=300, mips=9), "300x300"),
            (ltex(channels=3), "has 3 channels"),
            (ltex(magic=b"PNG\0"), "not a .ktx2 or .ltex file"),
            (ktx2(transfer=2), "must end in .ktx2"),
        ):
            with self.subTest(problem):
                (self.dir / "a.ltex").write_bytes(data)
                self.expect_error(problem, "character", self.dir)

    def test_large_compressed_textures_pass(self) -> None:
        maps = {"albedo": "a.ktx2", "normal": "n.ktx2", "orm": "o.ktx2"}
        character(self.dir, **maps)
        (self.dir / "a.ktx2").write_bytes(ktx2(transfer=2))
        (self.dir / "n.ktx2").write_bytes(ktx2())
        (self.dir / "o.ktx2").write_bytes(ktx2(size=2048))
        code, out = run("character", self.dir)
        self.assertEqual(code, 0, out)
        (self.dir / "n.ktx2").write_bytes(ktx2(transfer=2))
        self.expect_error("--encode-ktx2 normal", "character", self.dir)
        (self.dir / "n.ktx2").write_bytes(ktx2(mips=1))
        self.expect_error("needs all 13", "character", self.dir)
        (self.dir / "o.ktx2").unlink()
        self.expect_error("'o.ktx2' is not there", "character", self.dir)

    def test_paths_cannot_leave_the_pack(self) -> None:
        character(self.dir, albedo="../a.ltex")
        self.expect_error("must stay inside the pack", "character", self.dir)

    def test_a_player_role_needs_its_head_ranges_and_hand(self) -> None:
        character(self.dir, head_hidden=[{"first": 3}])
        self.expect_error("head_hidden[0]", "character", self.dir)
        character(self.dir)
        pack = json.loads((self.dir / "character.json").read_text(encoding="utf-8"))
        del pack["roles"]["player"]["head_hidden"]
        (self.dir / "character.json").write_text(json.dumps(pack), encoding="utf-8")
        code, out = run("character", self.dir)
        self.assertEqual(code, 0, out)
        self.assertIn("no head_hidden ranges", out)
        pack["roles"]["player"]["hand"] = "Right Hand"
        (self.dir / "character.json").write_text(json.dumps(pack), encoding="utf-8")
        self.expect_error("hand must be the id of a socket", "character", self.dir)

    def test_every_locomotion_clip_of_the_kit_needs_its_authored_speed(self) -> None:
        character(self.dir, speeds=None)
        code, out = run("character", self.dir)
        self.assertEqual(code, 1, out)
        for clip in ("walk", "run", "crouch_walk"):
            self.assertIn(f"clip_speeds_m_s.{clip}", out)
        self.assertNotIn("clip_speeds_m_s.jog", out, "the jog is optional")
        character(self.dir, speeds={"walk": 1.25, "run": 6.0})
        self.expect_error("clip_speeds_m_s.crouch_walk", "character", self.dir)
        character(self.dir, speeds={**SPEEDS, "jog": 3.6})
        code, out = run("character", self.dir)
        self.assertEqual(code, 0, out)
        character(self.dir, clips=(*CLIPS, "jog"))
        self.expect_error("clip_speeds_m_s.jog", "character", self.dir)
        character(self.dir, speeds={**SPEEDS, "jog": 3.6}, clips=(*CLIPS, "jog"))
        code, out = run("character", self.dir)
        self.assertEqual(code, 0, out)

    def test_a_clip_speed_must_be_positive_finite_and_for_a_locomotion_clip(self) -> None:
        for bad in (0, -1.25, "fast", None, True, 21, 1e999, [1]):
            character(self.dir, speeds={**SPEEDS, "run": bad})
            self.expect_error("clip_speeds_m_s.run", "character", self.dir)
        character(self.dir, speeds={**SPEEDS, "sprint": 9.0})
        self.expect_error("not a locomotion clip", "character", self.dir)
        character(self.dir, speeds=[1.25])
        self.expect_error("must name a speed for each locomotion clip", "character", self.dir)

    def test_a_villager_pack_is_checked_against_the_shipped_table(self) -> None:
        races = ROOT / "data/common/game/races.json"
        for race in ("sen", "ilo"):
            character(self.dir)
            pack = json.loads((self.dir / "character.json").read_text(encoding="utf-8"))
            pack["race"] = race
            (self.dir / "character.json").write_text(json.dumps(pack), encoding="utf-8")
            code, out = run("character", self.dir, "--races", races)
            self.assertEqual(code, 0, out)

    def test_an_unknown_race_is_refused(self) -> None:
        character(self.dir)
        pack = json.loads((self.dir / "character.json").read_text(encoding="utf-8"))
        pack["race"] = "nobody"
        (self.dir / "character.json").write_text(json.dumps(pack), encoding="utf-8")
        self.expect_error("not in races.json", "character", self.dir, "--races", ROOT / "data/common/game/races.json")

    def test_an_animal_pack_is_checked_against_its_entry(self) -> None:
        own = {
            "mesh": "bird.lmesh",
            "idle_clip": "bird.idle.lanim",
            "walk_clip": "bird.walk.lanim",
            "albedo": "bird_albedo.ltex",
            "normal": "bird_normal.ltex",
            "gait": "bird.gait.json",
            "clips": {"fly": "bird.fly.lanim"},
        }
        for name in ("bird.lmesh", "bird.idle.lanim", "bird.walk.lanim", "bird.fly.lanim"):
            (self.dir / name).write_bytes(b"x")
        (self.dir / "bird_albedo.ltex").write_bytes(ltex())
        (self.dir / "bird_normal.ltex").write_bytes(ltex())
        (self.dir / "bird.gait.json").write_text(json.dumps({"species": {"bird": {}}}), encoding="utf-8")
        entry = self.dir.parent / (self.dir.name + "-own.json")
        entry.write_text(json.dumps(own), encoding="utf-8")
        try:
            code, out = run("creature", self.dir, "bird", "--own", entry)
            self.assertEqual(code, 0, out)
            self.assertIn("no 'unfold' clip", out)
            (self.dir / "bird.gait.json").write_text(json.dumps({"species": {"other": {}}}), encoding="utf-8")
            self.expect_error("no entry for 'bird'", "creature", self.dir, "bird", "--own", entry)
            (self.dir / "bird_albedo.ltex").write_bytes(ltex(size=2048))
            self.expect_error("needs all 12", "creature", self.dir, "bird", "--own", entry)
            own["clips"]["swim"] = "bird.fly.lanim"
            entry.write_text(json.dumps(own), encoding="utf-8")
            self.expect_error("unknown clip 'swim'", "creature", self.dir, "bird", "--own", entry)
        finally:
            entry.unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
