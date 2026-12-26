#!/usr/bin/env python3
"""The coarse mesher must evaluate each vertex column's shaped height once.

GenerateCoarseHeightfieldTerrain takes the vertex height (GetTerrainHeightAtCoarse) and then the
vertex material from the layer sample of the same column. Before, each did its own shaped-height
evaluation, so every vertex of every river-world coarse chunk paid for the column twice (about 2.7 %
of a headless world's sampled CPU time). The bit-identity of the shared form is a C++ test
(WorldgenHardening.ColumnHeightsHandedToTheLayerSampleChangeNoBit); this pin keeps the mesher using it.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "src" / "luminumbra_common" / "world" / "MarchingCubes.cpp"


def squashed(source: Path) -> str:
    return re.sub(r"\s+", " ", source.read_text(encoding="utf-8"))


def coarse_function_body(source: Path = SOURCE) -> str:
    text = source.read_text(encoding="utf-8")
    start = text.index("void GenerateCoarseHeightfieldTerrain(")
    end = text.index("\nvoid ", start + 10)
    return re.sub(r"\s+", " ", text[start:end])


class CoarseVertexWiring(unittest.TestCase):
    source = SOURCE

    def test_height_and_material_share_one_column_evaluation(self):
        body = coarse_function_body(self.source)
        self.assertIn("ColumnHeights column;", body)
        self.assertRegex(body, r"GetTerrainHeightAtCoarse\( ?world_x, world_z, sample_step, column ?\)")
        self.assertRegex(
            body, r"GetTerrainMaterialAt\( ?world_system, Vec3\(world_x, terrain_height - 0\.1f, world_z\), &column ?\)")

    def test_the_material_helper_reuses_a_valid_column(self):
        self.assertIn("SampleWorldGenLayers(sample_pos, *column)", squashed(self.source))


if __name__ == "__main__":
    unittest.main()
