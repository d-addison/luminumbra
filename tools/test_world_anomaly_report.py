"""Headless checks for anomaly review, including the CI zero baseline."""
import json
import math
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

TOOL = Path(__file__).with_name("world_anomaly_report.py")


def report_module():
    import importlib.util
    spec = importlib.util.spec_from_file_location("world_anomaly_report_under_test", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fixture():
    return {
        "schema": "luminumbra.world_anomaly_sweep.v1",
        "options": {"seed": 7},
        "preset_content_hash": "1234567890abcdef",
        "classes": [{"class": "cave_mouth", "samples": [{"x_mm": -1, "z_mm": 0}]}],
        "findings": [],
    }


def defect(check="thin_roof", measured=500, threshold=2000, x=-1, z=0):
    return {
        "class": "cave_mouth", "check_id": check, "sample_index": 0,
        "x_mm": x, "y_mm": 2000, "z_mm": z,
        "measured_mm": measured, "threshold_mm": threshold,
        "review_camera": {"position_mm": [x + 3000, 7000, z + 4000],
                          "target_mm": [x, 2000, z], "fov_deg": 60},
    }


def pixels(path):
    """Decode the tool's filter-zero RGB image and verify each chunk."""
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    offset, payload = 8, b""
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        chunk = data[offset + 8:offset + 8 + size]
        assert zlib.crc32(kind + chunk) == struct.unpack_from(">I", data, offset + 8 + size)[0]
        offset += size + 12
        if kind == b"IHDR":
            width, height, depth, colour, *_ = struct.unpack(">IIBBBBB", chunk)
            assert (depth, colour) == (8, 2)
        if kind == b"IDAT":
            payload += chunk
    assert kind == b"IEND"
    rgb = zlib.decompress(payload)
    stride = 3 * width + 1
    assert len(rgb) == stride * height and not any(rgb[::stride])
    return width, height, lambda x, y: rgb[y * stride + 1 + 3 * x:y * stride + 4 + 3 * x]


class ReportTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.path = self.root / "sweep.json"
        self.image = self.root / "map.png"
        self.report = fixture()

    def run_report(self, *args, expected=0):
        original = json.dumps(self.report).encode()
        self.path.write_bytes(original)
        result = subprocess.run([sys.executable, "-B", str(TOOL), str(self.path), *args],
                                capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, expected, result.stderr)
        self.assertEqual(self.path.read_bytes(), original)
        return result

    def test_zero_gate_reads_findings_and_keeps_failed_evidence(self):
        args = ("--heatmap", self.image, "--fail-on-findings")
        self.run_report(*args)
        clean = self.image.read_bytes()
        self.report["classes"][0]["finding_count"] = 0
        self.report["findings"].append(defect())
        self.run_report(*args, expected=1)
        self.assertNotEqual(self.image.read_bytes(), clean)
        del self.report["findings"]
        self.run_report(*args, expected=2)

    def test_signed_regions_severity_coverage_and_peak_per_region(self):
        args = ("--heatmap", self.image)
        self.run_report(*args)
        width, height, pixel = pixels(self.image)
        # A sample just west of zero and the unsampled origin are separate cells.
        self.assertEqual((width, height), (48, 24))
        self.assertNotEqual(pixel(4, 4), pixel(28, 4))
        self.report["findings"] = [
            defect(), defect("chunk_seam_gap", 251, 250),
            defect("prop_buried", -1100, 750, x=0),
            defect("lod_seam_gap", 400, 250, x=512000, z=-512001),
        ]
        self.run_report(*args)
        width, height, pixel = pixels(self.image)
        self.assertEqual((width, height), (72, 72))
        self.assertEqual(pixel(4, 52).hex(), "d64045")
        self.assertEqual(pixel(28, 52).hex(), "f28e2b")
        self.assertEqual(pixel(52, 4).hex(), "f6d55c")
        self.assertNotEqual(pixel(24, 28), pixel(28, 28))  # unsampled region grid
        self.assertEqual(pixel(24, 48).hex(), "ffffff")  # origin
        self.assertEqual(pixel(2, 50).hex(), "76def5")  # one sample
        self.assertEqual(pixel(6, 67).hex(), "101621")  # cave marker
        self.assertEqual(pixel(9, 55).hex(), "101621")  # top-left of the digit 2
        original = self.image.read_bytes()
        self.report["findings"].reverse()
        self.run_report(*args)
        self.assertEqual(self.image.read_bytes(), original)

    def test_missing_ground_has_maximum_severity_even_for_a_small_lower_bound(self):
        floating = defect("prop_floating", 501, 500)
        self.report["findings"] = [floating]
        self.run_report("--heatmap", self.image)
        self.assertEqual(pixels(self.image)[2](4, 4).hex(), "f6d55c")
        floating["no_ground_found"] = True
        self.run_report("--heatmap", self.image)
        self.assertEqual(pixels(self.image)[2](4, 4).hex(), "d64045")

    def test_empty_and_out_of_range_maps(self):
        self.report["classes"] = []
        self.run_report("--heatmap", self.image)
        self.assertEqual(pixels(self.image)[:2], (24, 24))
        self.report["findings"] = [defect(x=10**12)]
        self.run_report("--heatmap", self.image, expected=2)

    def test_capture_rejects_an_invalid_world_or_pose(self):
        args = ("--captures", self.root, "--preset", "default.json")
        self.report["findings"] = [defect()]
        for invalid in (-1, 2147483616, "7", True):
            self.report["options"]["seed"] = invalid
            self.run_report(*args, expected=2)
        self.report["options"]["seed"] = 7
        self.report["findings"][0]["review_camera"]["target_mm"] = [0, 0, 0]
        self.run_report(*args, expected=2)
        self.assertFalse((self.root / "commands.txt").exists())

    def test_capture_commands_and_pose_are_repeatable_without_a_client(self):
        captures = self.root / "capture dir"
        args = ("--captures", captures, "--preset", "a preset.json")
        self.run_report(*args)
        commands = captures / "commands.txt"
        self.assertEqual(commands.read_bytes(), b"")
        self.assertFalse(list(captures.glob("*.json")))
        self.report["findings"] = [defect(), defect(x=999)]
        self.run_report(*args)
        lines = commands.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(lines), 2)
        shots = set()
        for index, line in enumerate(lines):
            argv = shlex.split(line)
            for flag in ("--hidden-window", "--no-audio", "--auto-create-world", "--auto-enter-world"):
                self.assertEqual(argv.count(flag), 1)
            self.assertIn("--save-root", argv)
            self.assertEqual(Path(argv[argv.index("--save-root") + 1]), captures.resolve() / "runtime")
            self.assertEqual(argv[argv.index("--preset-json") + 1], "a preset.json")
            scene = json.loads(Path(argv[argv.index("--scene-config") + 1]).read_bytes())
            self.assertEqual(scene["world_seed"], 7)
            self.assertEqual(scene["preset_content_hash"], self.report["preset_content_hash"])
            shots.add(scene["screenshot"])
            camera = scene["camera"]
            self.assertEqual(camera["pos"], [2.999 + index, 7, 4])
            self.assertAlmostEqual(camera["yaw"], math.degrees(math.atan2(-4, -3)))
            self.assertAlmostEqual(camera["pitch"], -45)
            self.assertEqual(camera["fov"], 60)
        self.assertEqual(len(shots), 2)
        before = {p.name: p.read_bytes() for p in captures.iterdir()}
        self.run_report(*args)
        self.assertEqual(before, {p.name: p.read_bytes() for p in captures.iterdir()})

    def request(self, index=0, **overrides):
        spec = dict(client="{executable}", preset="{preset}", save_root="{save_root}",
                    scene_config="{scene}", screenshot="capture/shot.ppm")
        spec.update(overrides)
        return report_module().capture_request(self.report, index, **spec)

    def test_capture_request_is_pure_and_portable(self):
        self.report["findings"] = [defect(), defect(x=999)]
        before = json.dumps(self.report, sort_keys=True)
        scene, argv = self.request(extra=(("--runtime-root", "{root}"), ("--crash-dir", "{crash}")))
        self.assertEqual(before, json.dumps(self.report, sort_keys=True))
        self.assertEqual((scene, argv), self.request(extra=(("--runtime-root", "{root}"),
                                                            ("--crash-dir", "{crash}"))))
        self.assertEqual(argv, [
            "{executable}", "--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
            "--auto-create-world", "--auto-enter-world", "--runtime-root", "{root}",
            "--crash-dir", "{crash}", "--save-root", "{save_root}",
            "--preset-json", "{preset}", "--scene-config", "{scene}"])
        self.assertEqual(scene["screenshot"], "capture/shot.ppm")
        self.assertEqual(scene["time_of_day"], 0.25)
        self.assertEqual(scene["weather"], {"type": "none", "intensity": 0})
        other, other_argv = self.request(1, scene_config="{scene2}", save_root="{save2}")
        self.assertNotEqual(scene["camera"], other["camera"])
        self.assertEqual(other_argv[-1], "{scene2}")
        self.assertIn("{save2}", other_argv)

    def test_capture_request_matches_the_bash_export(self):
        self.report["findings"] = [defect()]
        captures = self.root / "export"
        self.run_report("--captures", captures, "--preset", "a preset.json")
        line = (captures / "commands.txt").read_text(encoding="utf-8").splitlines()[0]
        path = captures / "seed-7-00000.json"
        scene, argv = self.request(client=Path(shlex.split(line)[0]).as_posix(), preset="a preset.json",
                                   save_root=(captures.resolve() / "runtime").as_posix(),
                                   scene_config=path.as_posix(),
                                   screenshot=path.with_suffix(".ppm").as_posix())
        self.assertEqual(shlex.split(line), argv)
        self.assertEqual(path.read_bytes(), report_module().scene_bytes(scene))

    def test_capture_request_refuses_what_a_scene_cannot_express(self):
        self.report["findings"] = [defect()]
        camera = self.report["findings"][0]["review_camera"]
        for name, mutate in (
                ("bool fov", lambda: camera.__setitem__("fov_deg", True)),
                ("zero fov", lambda: camera.__setitem__("fov_deg", 0)),
                ("flat fov", lambda: camera.__setitem__("fov_deg", 180)),
                ("nan fov", lambda: camera.__setitem__("fov_deg", float("nan"))),
                ("float mm", lambda: camera.__setitem__("position_mm", [1.5, 7000, 4000])),
                ("bool mm", lambda: camera.__setitem__("position_mm", [True, 7000, 4000])),
                ("moved target", lambda: camera.__setitem__("target_mm", [0, 0, 1])),
                ("overhead", lambda: camera.__setitem__("position_mm", [-1, 7000, 0])),
                ("hash type", lambda: self.report.__setitem__("preset_content_hash", 5)),
                ("empty hash", lambda: self.report.__setitem__("preset_content_hash", ""))):
            fresh = fixture()
            fresh["findings"] = [defect()]
            self.report = fresh
            camera = fresh["findings"][0]["review_camera"]
            mutate()
            with self.assertRaises(ValueError, msg=name):
                self.request()
        self.report = fixture()
        self.report["findings"] = [defect()]
        for index in (-1, 1, True, "0"):
            with self.assertRaises(ValueError):
                self.request(index)

    def test_native_scene_loader_uses_the_report_seed_for_world_creation(self):
        source = (TOOL.parents[1] / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        loader = source.split("// --scene-config <json>", 1)[1].split("// framescan:", 1)[0]
        if "scene_world_seed" not in source:
            # The seeded scene loader arrives with the anomaly sweep follow-up branch.
            self.skipTest("seeded scene loader not present on this base")
        self.assertIn('"world_seed"', loader)
        self.assertIn("scene_world_seed", source.split('start_world_creation("Automated Test World"', 1)[1]
                      .split("scenario_world_type", 1)[0])


if __name__ == "__main__":
    unittest.main()
