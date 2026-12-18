#!/usr/bin/env python3
"""Band-check contract on synthetic captures: green on the real classes, red on every defect."""

from __future__ import annotations

from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import band_check as bc

W, H = 32, 24


def q(v):
    return round(v * 255) / 255


def coverage(shape):
    cov = bytearray(W * H)
    for y in range(H):
        for x in range(W):
            if shape == "ball":
                inside = (x - 16) ** 2 + (y - 12) ** 2 <= 64
            else:
                inside = 4 <= x < 28 and 4 <= y < 20
            cov[y * W + x] = 1 if inside else 0
    return cov


def planes_for(entry, shape, override=None):
    cov = coverage(shape)
    albedo, rough, metal = [], [], []
    for y in range(H):
        for x in range(W):
            if shape == "ball":
                b = entry["ball"]
                rgb, r, m = b["base_color"], b["roughness"], b["metallic"]
            else:
                c = entry["cloth"]
                weave = ((x >> 1) + (y >> 1)) & 1
                rgb = c["base_b"] if weave else c["base_a"]
                r = c["roughness_hi"] if weave else c["roughness_lo"]
                m = c["metallic_hi"] if weave else c["metallic_lo"]
            if override:
                rgb, r, m = override.get("rgb", rgb), override.get("roughness", r), override.get("metallic", m)
            albedo += [q(v) for v in rgb]
            rough.append(q(r))
            metal.append(m)
    return W, H, cov, albedo, rough, metal


def write_ppm(path, value=128):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"P6\n%d %d\n255\n" % (W, H) + bytes([value]) * (W * H * 3))


def build(root, presets, rigs, table, mutate=None, fixture_ok=False):
    """Write a synthetic capture directory the way the native test does."""
    manifest = {"schema": bc.MANIFEST_SCHEMA, "renderer": "synthetic", "width": W, "height": H,
                "rigs": [], "samples": []}
    for rig in rigs["rigs"]:
        if "pending" in rig:
            manifest["rigs"].append({"id": rig["id"], "status": "pending",
                                     "requires": rig["pending"]["requires"]})
        else:
            manifest["rigs"].append({"id": rig["id"], "status": "captured"})
    live = [r["id"] for r in rigs["rigs"] if "pending" not in r]

    def add(sid, cls, shape, kind, entry, override=None, emissive=False, material=None):
        w, h, cov, albedo, rough, metal = planes_for(entry, shape, override)
        emis = [0.0] * (3 * W * H)
        if emissive:
            emis = [1.5 if c == 0 else 0.5 for _ in range(W * H) for c in range(3)]
        bc.write_planes(root / "planes" / f"{sid}.lsbp", W, H, cov, albedo, rough, metal, emis)
        frames = {}
        for rid in live:
            write_ppm(root / rid / f"{sid}.ppm", 200 if emissive else 128)
            frames[rid] = f"{rid}/{sid}.ppm"
        manifest["samples"].append({
            "id": sid, "finish_class": cls, "shape": shape, "kind": kind, "status": "captured",
            "material": material or bc.expected_material(entry, shape), "planes": f"planes/{sid}.lsbp",
            "frames": frames, "repeat_identical": True})

    for name, entry in presets["classes"].items():
        for shape in bc.SHAPES:
            sid = f"{name}.{shape}"
            if entry.get("capture") == "pending":
                manifest["samples"].append({"id": sid, "finish_class": name, "shape": shape,
                                            "kind": "class", "status": "pending"})
            else:
                add(sid, name, shape, "class", entry)
    matte = presets["classes"]["matte_dielectric"]
    bad = {"rgb": [0.97, 0.97, 0.97], "roughness": 0.12, "metallic": 0.8}
    add("fixture.out_of_band", "matte_dielectric", "ball", "fixture", matte,
        None if fixture_ok else bad)
    add("marker.emissive", "matte_dielectric", "ball", "emissive", matte, emissive=True)
    if mutate:
        mutate(manifest, root)
    (root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    return manifest


class BandCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.table = bc.load_json(bc.TABLE_PATH)
        self.presets = bc.load_json(bc.PRESETS_PATH)
        self.rigs = bc.load_json(bc.RIGS_PATH)

    def tearDown(self):
        self.tmp.cleanup()

    def run_check(self, overlay=None, **kw):
        build(self.root, self.presets, self.rigs, self.table, **kw)
        return bc.verify(self.root, self.table, self.presets, self.rigs, overlay_dir=overlay)

    def test_real_classes_are_green(self):
        report = self.run_check()
        self.assertEqual(report["problems"], [])
        self.assertTrue(report["ok"])
        ids = {s["id"] for s in report["samples"]}
        for name in self.table["classes"]:
            self.assertIn(f"{name}.ball", ids)
            self.assertIn(f"{name}.cloth", ids)

    def test_out_of_band_capture_is_red(self):
        def mutate(manifest, root):
            sample = next(s for s in manifest["samples"] if s["id"] == "matte_dielectric.cloth")
            entry = deepcopy(self.presets["classes"]["matte_dielectric"])
            w, h, cov, albedo, rough, metal = planes_for(entry, "cloth", {"roughness": 0.12})
            bc.write_planes(root / sample["planes"], W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
        report = self.run_check(mutate=mutate)
        self.assertFalse(report["ok"])
        self.assertTrue(any("roughness" in p and "matte_dielectric.cloth" in p for p in report["problems"]))

    def test_each_band_axis_is_detected(self):
        entry = self.presets["classes"]["matte_dielectric"]
        limits = self.table["classes"]["matte_dielectric"]
        for override, category in (({"roughness": 0.10}, "roughness"),
                                   ({"rgb": [0.99, 0.99, 0.99]}, "luminance"),
                                   ({"rgb": [0.005, 0.005, 0.005]}, "luminance"),
                                   ({"metallic": 0.9}, "metallic")):
            w, h, cov, albedo, rough, metal = planes_for(entry, "ball", override)
            path = self.root / f"{category}.lsbp"
            bc.write_planes(path, W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
            violations, _ = bc.evaluate(limits, bc.read_planes(path))
            self.assertIn(category, {c for c, _ in violations}, override)
        w, h, cov, albedo, rough, metal = planes_for(entry, "ball")
        bc.write_planes(self.root / "ok.lsbp", W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
        self.assertEqual(bc.evaluate(limits, bc.read_planes(self.root / "ok.lsbp"))[0], [])

    def test_painted_metal_exempts_painted_texels_only(self):
        limits = self.table["classes"]["painted_worn_metal"]
        entry = self.presets["classes"]["painted_worn_metal"]
        cloth = planes_for(entry, "cloth")
        bc.write_planes(self.root / "c.lsbp", W, H, *cloth[2:], [0.0] * (3 * W * H))
        self.assertEqual(bc.evaluate(limits, bc.read_planes(self.root / "c.lsbp"))[0], [])
        dark = planes_for(entry, "cloth", {"rgb": [0.05, 0.05, 0.05], "metallic": 1.0})
        bc.write_planes(self.root / "d.lsbp", W, H, *dark[2:], [0.0] * (3 * W * H))
        violations, _ = bc.evaluate(limits, bc.read_planes(self.root / "d.lsbp"))
        self.assertIn("luminance", {c for c, _ in violations})

    def test_blind_detector_is_red(self):
        report = self.run_check(fixture_ok=True)
        self.assertFalse(report["ok"])
        self.assertTrue(any("band check is blind" in p for p in report["problems"]))

    def test_engine_preset_mismatch_is_red(self):
        def mutate(manifest, root):
            next(s for s in manifest["samples"] if s["id"] == "matte_dielectric.ball")["material"]["roughness"] = 0.9
        report = self.run_check(mutate=mutate)
        self.assertTrue(any("engine roughness differs from the Blender preset" in p for p in report["problems"]))

    def test_capture_must_reproduce_recipe(self):
        def mutate(manifest, root):
            sample = next(s for s in manifest["samples"] if s["id"] == "matte_dielectric.ball")
            entry = self.presets["classes"]["matte_dielectric"]
            w, h, cov, albedo, rough, metal = planes_for(entry, "ball", {"roughness": 0.72})
            bc.write_planes(root / sample["planes"], W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
        report = self.run_check(mutate=mutate)
        self.assertTrue(any("disagrees with the preset recipe" in p for p in report["problems"]))

    def test_missing_sample_class_and_rig_are_red(self):
        def drop_sample(manifest, root):
            manifest["samples"] = [s for s in manifest["samples"] if s["id"] != "painted_worn_metal.cloth"]
        self.assertTrue(any("painted_worn_metal.cloth: missing" in p for p in self.run_check(mutate=drop_sample)["problems"]))

        def drop_rig(manifest, root):
            manifest["rigs"] = [r for r in manifest["rigs"] if r["id"] != "overcast"]
        self.assertTrue(any("rig set" in p for p in self.run_check(mutate=drop_rig)["problems"]))

        def capture_pending(manifest, root):
            next(r for r in manifest["rigs"] if r["id"] == "rain")["status"] = "captured"
        self.assertTrue(any("rig rain" in p for p in self.run_check(mutate=capture_pending)["problems"]))

    def test_new_table_class_without_capture_is_red(self):
        table = deepcopy(self.table)
        presets = deepcopy(self.presets)
        table["classes"]["future_class"] = {"roughness_median_min": 0.1}
        presets["classes"]["future_class"] = deepcopy(presets["classes"]["matte_dielectric"])
        build(self.root, self.presets, self.rigs, self.table)
        report = bc.verify(self.root, table, presets, self.rigs)
        self.assertTrue(any("future_class.ball: missing" in p for p in report["problems"]))

    def test_unknown_limit_keys_are_reported_not_ignored(self):
        planes = bc.read_planes(self._write_matte())
        _, unchecked = bc.evaluate({"roughness_median_min": 0.1, "iridescence_min": 0.2}, planes)
        self.assertEqual(unchecked, ["iridescence_min"])

    def _write_matte(self):
        entry = self.presets["classes"]["matte_dielectric"]
        w, h, cov, albedo, rough, metal = planes_for(entry, "ball")
        path = self.root / "m.lsbp"
        bc.write_planes(path, W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
        return path

    def test_emissive_marker_must_glow_at_night(self):
        def mutate(manifest, root):
            sample = next(s for s in manifest["samples"] if s["id"] == "marker.emissive")
            write_ppm(root / sample["frames"]["night_emissive"], 0)
        report = self.run_check(mutate=mutate)
        self.assertTrue(any("emissive not visible in night_emissive" in p for p in report["problems"]))

    def test_overlays_mark_out_of_band_pixels(self):
        overlay = self.root / "overlays"
        entry = self.presets["classes"]["matte_dielectric"]
        limits = self.table["classes"]["matte_dielectric"]
        w, h, cov, albedo, rough, metal = planes_for(entry, "ball", {"roughness": 0.10, "rgb": [0.99, 0.99, 0.99]})
        path = self.root / "o.lsbp"
        bc.write_planes(path, W, H, cov, albedo, rough, metal, [0.0] * (3 * W * H))
        planes = bc.read_planes(path)
        images = bc.overlay_images(limits, planes, bc.measure(planes))
        centre = 3 * (12 * W + 16)
        self.assertGreater(images["roughness"][centre], images["roughness"][centre + 1] + 100)
        self.assertGreater(images["luminance"][centre], images["luminance"][centre + 2] + 100)
        bc.write_png(overlay / "a.png", W, H, images["albedo"])
        self.assertEqual((overlay / "a.png").read_bytes()[:8], b"\x89PNG\r\n\x1a\n")

    def test_overlay_files_are_written_and_deterministic(self):
        first = self.root / "o1"
        self.run_check(overlay=first)
        names = sorted(p.name for p in first.iterdir())
        for kind in ("albedo", "roughness", "luminance"):
            self.assertIn(f"matte_dielectric.ball.{kind}.png", names)
        self.assertIn("matte_dielectric.ball.exposure.noon.png", names)
        self.assertNotIn("matte_dielectric.ball.exposure.rain.png", names)

    def test_planes_reader_refuses_corrupt_input(self):
        path = self._write_matte()
        data = path.read_bytes()
        (self.root / "short.lsbp").write_bytes(data[:-4])
        with self.assertRaises(bc.CaptureError):
            bc.read_planes(self.root / "short.lsbp")
        (self.root / "magic.lsbp").write_bytes(b"x" * len(data))
        with self.assertRaises(bc.CaptureError):
            bc.read_planes(self.root / "magic.lsbp")


if __name__ == "__main__":
    unittest.main()
