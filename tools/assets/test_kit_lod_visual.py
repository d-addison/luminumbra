"""Exercise static prop admission with the native generator and llvmpipe."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
import kit_turntable
import make_matlib_seed
from fixtures.make_fixtures import make_document, write_garden, write_glb
from test_kit_lods import REGISTRY, identity, peaked_triangle
from test_matlib import surface as library_surface
from test_part_admission import part, surface, texture

args = None


def triangle(path, *, shift=0, grey=150):
    doc, binary = part(surface("matte_dielectric"))
    doc["nodes"][0]["translation"] = [shift, 0, 0]
    write_glb(path, *texture((doc, binary), "baseColorTexture", [(grey, grey, grey)]))


class LodVisual(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if args is None:
            raise unittest.SkipTest("run WorldContentKitLodVisual with both native binaries")

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.source = self.root / "source"
        self.source.mkdir()
        fixture = parts.ROOT / "test/fixtures/world_content/prop_kit.json"
        self.manifest = json.loads(fixture.read_bytes())
        self.prop = self.manifest["parts"][0]
        del self.prop["prop"]["fracture"]
        self.manifest.pop("fracture_sidecars", None)
        self.prop["prop"]["material_slots"] = {"part": "steel"}
        self.prop["lods"][1]["max_deviation_m"] = .01
        self.report = self.root / "lod-reports" / "triangle-v1.json"
        peaked_triangle(self.source / "near.glb", 1 / 1024)
        triangle(self.source / "far.glb")

    def pin(self):
        self.manifest["glbs"] = {p.name: parts.file_digest(p) for p in self.source.glob("*.glb")}
        raw = json.dumps(self.manifest, sort_keys=True, separators=(",", ":")).encode("utf-8")
        (self.source / "manifest.json").write_bytes(raw)
        return parts.Kit("triangle-v1", {}, {p.name: {} for p in self.source.iterdir()},
                         hashlib.sha256(raw).hexdigest())

    def admit(self):
        return parts.admit(self.pin(), self.source, None, args.processor, renderer=args.renderer)

    def test_growth_order_library_capture(self):
        directory = self.root / "seed"
        pin = make_matlib_seed.generate(directory)
        options = [directory, pin, REGISTRY]
        garden = self.root / "garden"
        garden.mkdir()
        doc, binary = make_document(skinned=False)
        doc["materials"] = [library_surface(pin, "wood_trim", strip="rail")]
        doc["meshes"][0]["primitives"][0]["material"] = 0
        manifest = write_garden(garden, doc, binary)
        members = {p.name: identity(p) for p in garden.iterdir()}
        kit = parts.Kit("garden-v1", {}, members, parts.file_digest(manifest))
        compiled = parts.admit(kit, garden, None, args.processor, options, renderer=args.renderer)
        report = self.report.parent / "garden-v1.json"
        result = json.loads(report.read_bytes())
        self.assertTrue(result["passed"])
        levels = result["parts"]["leaf"]["levels"]
        self.assertEqual([row["level"] for row in levels], [1, 2, 3, 4])
        self.assertTrue(all(row["views"][0]["reference_pixels"] > 0 for row in levels))

        # A bad generated trim binding must reach the renderer, even with an intact mesh.
        work = self.root / "compiled"
        source = json.loads(manifest.read_bytes())
        verified = parts.compile_static_lods(kit, garden, source, args.processor, work,
                                             ["--matlib", *options])
        self.assertEqual(verified, compiled)
        sidecar = work / "leaf.lod2.lmesh.matlib.json"
        table = json.loads(sidecar.read_bytes())
        table["ranges"][0]["strip"] = "missing"
        sidecar.write_text(json.dumps(table), encoding="utf-8")
        plants = parts.asset_kit.plant_members(source["parts"])
        with self.assertRaisesRegex(ValueError, "matlib.strip"):
            kit_turntable.compare_lods(garden, work, args.processor, args.renderer, verified,
                                       report, plants=plants, pack=parts.load_library(options),
                                       library_args=options)

    def test_replay_and_role_limits(self):
        # A one-pixel front-view shift at the world switch. The generated
        # suffix collapses the peak to one triangle and inherits the error floor.
        triangle(self.source / "far.glb", shift=.005)
        compiled = self.admit()["parts"]["tin_cup"]
        first = self.report.read_bytes()
        self.report.rename(self.root / "first.json")
        self.admit()
        self.assertEqual(first, self.report.read_bytes())
        self.assertEqual([r["triangles"] for r in compiled], [3, 1, 1, 1, 1])
        world = json.loads(first)
        self.assertTrue(world["passed"])
        kit = self.pin()
        counts = kit_turntable.measure_lods(kit, self.source, self.manifest, None, self.report.parent)
        self.assertEqual([lod["triangles"] for lod in counts["tin_cup"]], [3, 1, 1, 1, 1])
        self.assertEqual([lod["mesh_sha256"] for lod in counts["tin_cup"]],
                         [row["sha256"] for row in compiled])
        self.assertEqual(counts["tin_cup"][1]["glb"], "far.glb")
        self.assertEqual(counts["tin_cup"][2]["glb"], "near.glb")
        world["asset_kit_sha256"] = "0" * 64
        self.report.write_text(json.dumps(world), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "stale LOD admission"):
            kit_turntable.admission_lods(kit, self.manifest, self.report.parent)
        self.report.write_bytes(first)
        self.assertEqual(world["parts"]["tin_cup"]["levels"][0]["views"][0]["silhouette_px"], 1)
        for role, tier, limit in (("placed", "default", 2), ("held", "default", 1),
                                  ("placed", "hero", 1)):
            with self.subTest(role=role, tier=tier):
                if limit == 1:
                    self.prop.update(detail_role=role, detail_tier=tier)
                    triangle(self.source / "far.glb")
                    self.admit()
                report = json.loads(self.report.read_bytes())["parts"]["tin_cup"]
                self.assertEqual(report["pixel_limit"], limit)
                self.assertEqual(report["rgb_mae_limit"], 4 * limit)
                self.assertEqual([r["level"] for r in report["levels"]], [1, 2, 3, 4])
                for row in report["levels"]:
                    self.assertTrue(row["passed"])
                    self.assertEqual(row["generated"], row["level"] > 1)
                    self.assertEqual(row["distance_source"], "switch")
                    focal = report["height"] / (2 * math.tan(math.radians(report["fov_y_deg"]) / 2))
                    error = compiled[row["level"]]["max_deviation_m"]
                    self.assertAlmostEqual(row["distance_m"], error * focal / limit, places=5)
                    views = row["views"]
                    self.assertEqual(len(views), 8)
                    self.assertGreater(views[0]["reference_pixels"], 0)
                    for metric in ("silhouette_px", "rgb_mae"):
                        self.assertEqual(row[metric], max(v[metric] for v in views))
                    scores = [max(v["silhouette_px"] * 4, v["rgb_mae"]) for v in views]
                    self.assertEqual(row["worst_view"], scores.index(max(scores)))

    def test_moved_silhouette_and_colour_only_regression(self):
        triangle(self.source / "near.glb")
        triangle(self.source / "far.glb", shift=.015)
        triangle(self.source / "colour.glb", grey=225)
        self.prop["lods"].append(dict(level=2, glb="colour.glb", max_deviation_m=.02))
        with self.assertRaisesRegex(ValueError, r"LOD visual regression.*tin_cup LOD1 view .*LOD2"):
            self.admit()
        report = json.loads(self.report.read_bytes())
        self.assertFalse(report["passed"])
        moved, changed, *generated = report["parts"]["tin_cup"]["levels"]
        self.assertFalse(moved["passed"])
        self.assertEqual(moved["views"][0]["silhouette_px"], 3)
        self.assertGreater(moved["views"][0]["mask_xor_pixels"], 3)
        self.assertFalse(changed["passed"])
        self.assertEqual(changed["silhouette_px"], 0)
        self.assertGreater(changed["rgb_mae"], 8)
        self.assertAlmostEqual(changed["distance_m"], 2 * moved["distance_m"])
        self.assertEqual([row["passed"] for row in generated], [True, True])

    def test_unknown_and_zero_error_still_compare(self):
        triangle(self.source / "near.glb")
        del self.prop["lods"][1]["max_deviation_m"]
        self.admit()
        levels = json.loads(self.report.read_bytes())["parts"]["tin_cup"]["levels"]
        self.assertEqual([r["max_deviation_m"] for r in levels], [None, 0, 0, 0])
        for row in levels:
            self.assertEqual(row["distance_source"], "reference_fit")
            self.assertGreater(row["views"][0]["reference_pixels"], 0)
            self.assertEqual(row["silhouette_px"], 0)

    def test_generated_hero_mesh_two_pixels_out(self):
        # Simulate bad generator output with valid counts, material ranges and hashes.
        self.prop["detail_tier"] = "hero"
        pin = self.pin().world_content_sha256
        work = self.root / "compiled"
        subprocess.run([args.processor, self.source, work, "--kit-manifest", pin,
                        parts.ROOT / "data/common/physical_materials.json"], check=True)
        path = work / "kit.lods.json"
        doc = json.loads(path.read_bytes())
        row = doc["parts"]["tin_cup"][3]
        self.assertTrue(row["generated"])
        mesh = work / row["mesh"]
        data = bytearray(mesh.read_bytes())
        for vertex in range(struct.unpack_from("<I", data, 4)[0]):
            offset = 28 + vertex * 32
            x, = struct.unpack_from("<f", data, offset)
            struct.pack_into("<f", data, offset, x + 2 * row["max_deviation_m"])
        mesh.write_bytes(data)
        row["sha256"] = parts.file_digest(mesh)
        path.write_text(json.dumps(doc), encoding="utf-8")
        verified = parts.kit_lods.readback(work, self.manifest, pin)
        with self.assertRaisesRegex(ValueError, "tin_cup LOD3 view"):
            kit_turntable.compare_lods(self.source, work, args.processor, args.renderer,
                                       verified, self.report)
        levels = json.loads(self.report.read_bytes())["parts"]["tin_cup"]["levels"]
        self.assertEqual([r["passed"] for r in levels], [True, True, False, True])
        self.assertEqual(levels[2]["views"][0]["silhouette_px"], 2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", required=True, type=Path)
    parser.add_argument("--renderer", required=True, type=Path)
    args, rest = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *rest], verbosity=2)
