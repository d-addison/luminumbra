"""Compare two real heavy server runs and check both owners of the edited seam."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
EDITS = ("initial", "dig", "fill", "material")
CHECKPOINTS = ("original_at_save", "loaded_at_load", "original_final", "loaded_final")
FILLED = [1, -0.5, -1.5, -1.5, -0.5, 1]
STONE = [0, 1, 1, 1, 1, 0]


class EditedTerrain(unittest.TestCase):
    def test_repeated_edits_reload_and_continue(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for relative in ("data/common", "worlds/atlas/presets"):
                shutil.copytree(ROOT / relative, root / relative)
            first = self.capture(root, "first")
            replay = self.capture(root, "replay")
            self.assertEqual(first["edited_terrain"], replay["edited_terrain"])
            for stage in CHECKPOINTS:
                self.assertEqual(self.hashes(first[stage]), self.hashes(replay[stage]), stage)

    def hashes(self, stage):
        pair = stage["world_hash"], stage["sub_hashes"]["terrain"]
        for value in pair:
            self.assertRegex(value, r"^[0-9a-f]{16}$")
        return pair

    def capture(self, root, name):
        artifact = root / f"{name}.json"
        command = [SERVER, "--root", str(root), "--edited-terrain", "--no-audio",
                   "--preset", "default", "--seed", "424242", "--ticks", "2",
                   "--heavy-resim", "1", "--radius", "1", "--collision-radius", "1",
                   "--test-streaming-radius-cap", "2", "--artifact", str(artifact)]
        subprocess.run(command, cwd=root, check=True, env=dict(os.environ, LUMINUMBRA_JOB_WORKERS="1"))
        run = json.loads(artifact.read_text(encoding="utf-8"))
        self.assertEqual(run["schema"], "luminumbra.server_tick_heavy.v1")
        self.assertEqual((run["preset"], run["seed"]), ("default", "424242"))
        self.assertEqual((run["tick_rate_hz"], run["ticks_before_save"], run["resim_ticks"]),
                         (30, 2, 1))
        for flag in ("passed", "roundtrip_match", "resim_match", "settle_contract_ok"):
            self.assertIs(run[flag], True)
        self.assertFalse((root / "worlds/saves" / run["world_id"]).exists())

        edits = run["edited_terrain"]
        x, y, z = edits["center"]
        self.assertEqual((x % 16, z % 16), (0, 8))
        self.assertNotEqual(y % 16, 0)
        self.assertEqual(len(edits["initial"]["sdf"]), 6)
        self.assertTrue(all(value < 0 for value in edits["initial"]["sdf"]))
        self.assertEqual(edits["dig"]["sdf"], [1, 2, 3, 3, 2, 1])
        self.assertEqual(edits["fill"]["sdf"], FILLED)
        self.assertEqual(edits["fill"]["materials"], [0] * 6)
        self.assertEqual(edits["material"]["sdf"], FILLED)
        self.assertEqual(edits["material"]["materials"], STONE)
        self.assertEqual(len({self.hashes(edits[stage])[1] for stage in EDITS}), len(EDITS))

        for stage, tick in zip(CHECKPOINTS, (2, 2, 3, 3)):
            self.assertEqual(run[stage]["tick"], tick, stage)
            self.assertEqual(run[stage]["sdf"], FILLED, stage)
            self.assertEqual(run[stage]["materials"], STONE, stage)
        self.assertEqual(self.hashes(run["original_at_save"]), self.hashes(run["loaded_at_load"]))
        self.assertEqual(self.hashes(run["original_final"]), self.hashes(run["loaded_final"]))
        self.assertNotEqual(run["loaded_at_load"]["world_hash"], run["loaded_final"]["world_hash"])
        return run

    def test_refuse_conflicts_before_boot_or_publication(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            artifact = root / "refused.json"
            base = [SERVER, "--root", str(root), "--edited-terrain"]
            for args in ([], ["--water-smoke"], ["--world-id", "existing"], ["--ticks", "0"],
                         ["--ticks", "-1"], ["--heavy-resim", "1x"], ["--heavy-resim", "54001"],
                         ["--heavy-resim", "0"], ["--populated-continuation"], ["--record", "x"]):
                with self.subTest(args=args):
                    command = base + (["--artifact", str(artifact)] + args if args else [])
                    self.assertEqual(subprocess.run(command, cwd=root, check=False).returncode, 2)
                    self.assertFalse(artifact.exists())
                    self.assertFalse((root / "worlds/saves").exists())


if __name__ == "__main__":
    SERVER = str(Path(sys.argv.pop(1)).resolve())
    unittest.main()
