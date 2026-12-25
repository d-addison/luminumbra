"""The generated ground tiles must wrap, repeat exactly, keep the calibrated mean and light correctly."""
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import unittest

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ground_preview
import ground_textures as ground

EDGE = 128
ROOT = HERE.parents[1]


def packed_mips(path):
    """Every mip of a packed RGBA8 plate, largest first."""
    data = path.read_bytes()
    if data[:4] != b"LTEX":
        raise ValueError(f"{path} is not a packed texture")
    width, height = struct.unpack_from("<II", data, 8)
    mips, offset = [], 17
    while offset < len(data):
        mips.append(np.frombuffer(data, np.uint8, width * height * 4, offset).reshape(height, width, 4))
        offset += width * height * 4
        width, height = max(width // 2, 1), max(height // 2, 1)
    return mips


def curl(normal, green=1):
    """A normal map made from one height has no curl. A backwards green axis gives it plenty."""
    n = normal[..., :3].astype(np.float32) / 127.5 - 1
    z = np.maximum(n[..., 2], .1)
    a, b = n[..., 0] / z, green * n[..., 1] / z
    return np.abs((np.roll(a, -1, 0) - np.roll(a, 1, 0)) - (np.roll(b, -1, 1) - np.roll(b, 1, 1))).mean()


def wrap_sigma(pixels):
    """How far the step across each wrap stands out from the steps inside the tile."""
    y = pixels.astype(np.float32).reshape(*pixels.shape[:2], -1).mean(-1)
    out = []
    for axis in (0, 1):
        inside = np.abs(np.diff(y, axis=axis)).mean(1 - axis)
        wrap = np.abs(np.take(y, 0, axis) - np.take(y, -1, axis)).mean()
        out.append((wrap - inside.mean()) / max(inside.std(), 1e-6))
    return max(out)


class GroundTextures(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.looks = {name: ground.generate(name, EDGE) for name in ground.LOOKS}

    def test_every_layer_has_a_look(self):
        self.assertEqual({look.layer for look in ground.LOOKS.values()}, set(ground_preview.LAYERS))

    def test_tiles_wrap(self):
        for name, maps in self.looks.items():
            for role in ground.ROLES:
                with self.subTest(look=name, role=role):
                    self.assertLess(wrap_sigma(maps[role]), 5)

    def test_strokes_wrap_exactly(self):
        # A stroke that crosses the tile edge must equal the same stroke drawn half a tile away.
        def drawn(x, y):
            tile = ground.Tile("strokes", EDGE, 1.0)
            n = tile.size
            pen = ground.Strokes(tile, np.zeros((n, n), np.float32), np.zeros((n, n, 3), np.float32),
                                 np.zeros((n, n), np.float32))
            one = np.ones(1, np.float32)
            pen.draw(one * x, one * y, one * .8, one * 0, one * .25, one * .06, one * .01, one * .01,
                     np.ones((1, 3), np.float32), np.ones((1, 3), np.float32))
            return pen.h.reshape(n, n) > 0

        crossing, inside = drawn(-.0801, -.0801), drawn(.4199, .4199)
        self.assertGreater(inside.sum(), 0)
        np.testing.assert_array_equal(np.roll(crossing, [side // 2 for side in crossing.shape], (0, 1)), inside)

    def test_seam_check_sees_a_broken_wrap(self):
        broken = self.looks["sand_b"]["albedo"].copy()
        broken = np.clip(broken * np.linspace(.8, 1.2, EDGE)[None, :, None], 0, 255)
        self.assertGreater(wrap_sigma(broken), 5)

    def test_mean_albedo_matches_the_target(self):
        for name, maps in self.looks.items():
            with self.subTest(look=name):
                mean = ground.linear(maps["albedo"]).mean((0, 1))
                np.testing.assert_allclose(mean, ground.LOOKS[name].mean, atol=.004)

    def test_same_input_gives_same_bytes(self):
        again = ground.generate("soil_b", EDGE)
        for role in ground.ROLES:
            np.testing.assert_array_equal(again[role], self.looks["soil_b"][role])

    def test_normals_face_away_from_rising_height(self):
        # Rows and columns both follow positive world axes in the terrain shader.
        for name, maps in self.looks.items():
            h = maps["height"].astype(np.float32)
            n = maps["normal"].astype(np.float32) - 127.5
            for channel, axis in ((0, 1), (1, 0)):
                with self.subTest(look=name, channel=channel):
                    rise = np.roll(h, -1, axis) - np.roll(h, 1, axis)
                    self.assertLess(np.corrcoef(n[..., channel].ravel(), rise.ravel())[0, 1], -.4)

    def test_the_game_loads_the_shipped_looks(self):
        header = (ROOT / "src/luminumbra_client/rendering/TerrainLayers.h").read_text(encoding="utf-8")
        loaded = re.findall(r'"(data/textures/[^"]+)"', header)
        packed = [f"data/textures/ground/{layer}/{layer}_{role}_1024.ltex"
                  for layer in (ground.LOOKS[look].layer for look in ground.SHIPPED) for role in ground.PACKED]
        self.assertEqual(loaded, packed)

    def test_replaced_textures_stay_gone(self):
        self.assertFalse((ROOT / "data/textures/terrain").exists())
        # Spelled in halves so that this file does not match itself.
        names = "|".join(("ambient" "cg", "gravel" "040", "grass" "003", "ground" "048", "rock" "028", "ground" "087"))
        found = subprocess.run(["git", "-C", str(ROOT), "grep", "-lIiE", names, "--", ".",
                                # Two old comments there name them; its bytes are pinned by the shader oracles.
                                ":!res/shaders/g_buffer.frag"], capture_output=True, text=True)
        self.assertEqual((found.returncode, found.stdout), (1, ""), found.stderr)

    def test_packed_plates_match_their_look(self):
        rows = json.loads((ROOT / "data/common/materials.json").read_text(encoding="utf-8"))["materials"]
        for name in ground.SHIPPED:
            layer = ground.LOOKS[name].layer
            plates = {role: packed_mips(ground.GROUND / layer / f"{layer}_{role}_1024.ltex")
                      for role in ground.PACKED}
            with self.subTest(look=name):
                for role, mips in plates.items():
                    self.assertEqual([m.shape[0] for m in mips], [1024 >> i for i in range(11)], role)
                    self.assertLess(wrap_sigma(mips[0][..., :3]), 5, role)
                albedo = plates["albedo"]
                row = next(r for r in rows if r["id"] == ground_preview.LAYERS[layer])
                np.testing.assert_allclose(ground.linear(albedo[0][..., :3]).mean((0, 1)), row["base_color"], atol=.001)
                # Reduced to 32, the plate must be the same picture as its look generated at a small size.
                small = albedo[5][..., :3].astype(np.float32).mean(-1)
                match = {}
                for k, maps in self.looks.items():
                    coarse = maps["albedo"].astype(np.float32).mean(-1).reshape(32, 4, 32, 4).mean((1, 3))
                    match[k] = np.corrcoef(small.ravel(), coarse.ravel())[0, 1]
                self.assertEqual(max(match, key=match.get), name)
                self.assertGreater(match[name], .4, match)
                normal = plates["normal"][0]
                self.assertLess(curl(normal), .5 * curl(normal, green=-1))


if __name__ == "__main__":
    unittest.main()
