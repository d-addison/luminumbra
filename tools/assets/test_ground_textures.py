"""The generated ground tiles must wrap, repeat exactly, keep the calibrated mean and light correctly."""
from pathlib import Path
import sys
import unittest

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ground_preview
import ground_textures as ground

EDGE = 128


def wrap_sigma(pixels):
    """How far the step across each wrap stands out from the steps inside the tile."""
    y = pixels.astype(np.float32).reshape(EDGE, EDGE, -1).mean(-1)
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


if __name__ == "__main__":
    unittest.main()
