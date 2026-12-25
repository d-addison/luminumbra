#!/usr/bin/env python3
"""Device-free checks for the Vulkan and OpenGL comparison, with a made-up client."""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import native_backend as backend

WIDTH, HEIGHT = 64, 48
REPORT = """[info] requested: vulkan
effective: vulkan
failure: none
adapter: Example GPU
vendor: NVIDIA (0x10DE)
kind: discrete
hardware status: untested
driver: Example 1.2
driver version: 0x0018
feature bits: 0x00FF
local memory: 8192 MiB
API: 1.3
validation layer: loaded
"""


def picture(width=WIDTH, height=HEIGHT):
    """No symmetry, so a flip or a shift shows."""
    return bytearray(value for y in range(height) for x in range(width)
                     for value in ((x * 37 + y * 11) % 251, (x * x + y * 5) % 241, (y * y) % 239))


def changed(edit):
    pixels = picture()
    edit(pixels)
    return WIDTH, HEIGHT, bytes(pixels)


class Images(unittest.TestCase):
    base = (WIDTH, HEIGHT, bytes(picture()))

    def test_equal_images_do_not_differ(self):
        result = backend.compare(self.base, self.base)
        self.assertEqual((result["mean"], result["largest"], result["better_when"]), (0, 0, None))

    def test_a_missing_object_shows_in_its_block_only(self):
        def remove(pixels):
            for y in range(16, 32):
                for x in range(32, 48):
                    start = (y * WIDTH + x) * 3
                    pixels[start:start + 3] = bytes((pixels[start] + 128) % 256 for _ in range(3))
        # Seen on a large image the mean stays small. The block does not depend on the size.
        result = backend.compare(changed(remove), self.base)
        self.assertEqual(result["worst_block_at"], [32, 16])
        self.assertGreater(result["worst_block"], backend.PROPOSED_LIMITS["worst_block"])

    def test_flips_and_shifts_are_named(self):
        rows = backend.rows(self.base)
        cases = {
            "upside down": rows[::-1],
            "mirrored": [backend.flipped_sideways(r) for r in rows],
            "one row down": [rows[0], *rows[:-1]],
            "one row up": [*rows[1:], rows[-1]],
            "one column right": [r[:3] + r[:-3] for r in rows],
            "one column left": [r[3:] + r[-3:] for r in rows],
        }
        for name, moved in cases.items():
            with self.subTest(name):
                result = backend.compare((WIDTH, HEIGHT, b"".join(moved)), self.base)
                self.assertIsNotNone(result["better_when"])
                if name in ("upside down", "mirrored"):
                    self.assertEqual(result["better_when"], name)

    def test_sizes_must_match(self):
        with self.assertRaises(ValueError):
            backend.compare(self.base, (HEIGHT, WIDTH, self.base[2]))


class Report(unittest.TestCase):
    def test_every_fact_is_read(self):
        report = backend.read_report(REPORT + "refused validation: gone\n[info] peak memory: 7 MiB\n"
                                              "memory budget: 9 MiB\n")
        self.assertEqual(report["vendor_id"], 0x10DE)
        self.assertEqual(report["driver"], "Example 1.2")
        self.assertEqual(report["driver_version"], "0x0018")
        self.assertEqual(report["peak_memory"], "7 MiB")
        self.assertEqual(report["memory_budget"], "9 MiB")
        self.assertEqual(report["refused"], ["validation: gone"])

    def test_the_client_still_prints_every_line(self):
        source = (backend.ROOT / "src/luminumbra_client/rendering/rhi/diligent/DeviceProbe.cpp"
                  ).read_text(encoding="utf-8")
        for label in backend.REPORT:
            self.assertRegex(source, rf'(\\n|"){label}: ')

    def test_only_a_card_with_its_own_driver_is_hardware(self):
        self.assertEqual(backend.evidence_class({"kind": "discrete", "driver": "NVIDIA"}), "hardware")
        self.assertEqual(backend.evidence_class({"kind": "discrete", "driver": "Dozen"}),
                         "translated driver")
        self.assertEqual(backend.evidence_class({"kind": "software"}), "software driver")
        self.assertEqual(backend.evidence_class({}), "unknown")


class FakeClient:
    """Writes what the client would. Tests break one thing at a time."""

    def __init__(self):
        self.report = REPORT
        self.vulkan_log = ""
        self.vulkan_effective = "vulkan"
        self.vulkan_far = "ladder"
        self.vulkan_exit = 0
        self.vulkan_image = None
        self.write_vulkan = True
        self.loss_exit = 1
        self.fallback = "Graphics backend vulkan failed: no Vulkan device\n"
        self.tests = [*backend.RESIZE_TESTS, *backend.RECOVERY_TESTS]
        self.not_run = ["DISABLED_HelperProcess"]
        self.calls = []

    def __call__(self, argv, environment, log, timeout, cwd):
        self.calls.append((argv, environment))
        if any(a.startswith("--gtest_output") for a in argv):
            cases = "".join('<testcase classname="{}" name="{}" status="run"/>'.format(*n.split("."))
                            for n in self.tests)
            cases += "".join(f'<testcase classname="A" name="{name}" status="notrun"/>'
                             for name in self.not_run)
            Path(argv[-1].partition("xml:")[2]).write_text(f"<testsuites>{cases}</testsuites>",
                                                           encoding="utf-8")
            return 0
        wanted = environment["LUMIN_RHI"]
        assert (environment.get("LUMIN_VULKAN_MODULES") == "require") == (wanted == "vulkan")
        if "LUMIN_RHI_LOSE_AFTER" in environment:
            log.write_text(REPORT + backend.LOSS + "\n", encoding="utf-8")
            return self.loss_exit
        if "VK_DRIVER_FILES" in environment:
            log.write_text(self.fallback + "Graphics backend requested=vulkan effective=gl\n",
                           encoding="utf-8")
            self.images(argv, None)
            return 0
        if wanted == "gl":
            log.write_text("GL_VENDOR='V' GL_RENDERER='Example GPU' GL_VERSION='4.6' software=false\n"
                           "Graphics backend requested=gl effective=gl\n"
                           "Far world: requested=ladder effective=ladder refusal=none\n"
                           "Far world: requested=legacy effective=legacy refusal=none\n",
                           encoding="utf-8")
            self.images(argv, None)
            return 0
        far = "legacy" if "--systems-config" in argv else self.vulkan_far
        log.write_text(f"{self.report}Graphics backend requested=vulkan effective="
                       f"{self.vulkan_effective}\nFar world: requested={far} effective={far} "
                       f"refusal=none\n{self.vulkan_log}", encoding="utf-8")
        if self.write_vulkan:
            self.images(argv, self.vulkan_image)
        return self.vulkan_exit

    @staticmethod
    def images(argv, edit):
        width, height = map(int, argv[argv.index("--resolution") + 1].split("x"))
        pixels = picture(width, height)
        if edit:
            edit(pixels)
        names = ["frame_0000"]
        if "--ui-screenshot" in argv:
            names = [f"ui-{n}" for n in argv[argv.index("--ui-screenshot") + 1].split(",")]
            folder = Path(argv[argv.index("--ui-screenshot-dir") + 1])
        else:
            folder = Path(argv[argv.index("--timelapse-dir") + 1])
        for name in names:
            (folder / f"{name}.ppm").write_bytes(b"P6\n%d %d\n255\n" % (width, height) + pixels)


class Runs(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.temporary = Path(directory.name).resolve()
        self.client = self.temporary / "client"
        self.client.write_bytes(b"client")
        self.fake = FakeClient()

    def run_tool(self, *extra, scenes=("noon",), vendor="0x10DE"):
        out = self.temporary / "out"
        argv = ["--client", str(self.client), "--passes", str(self.client), "--out", str(out),
                "--resolution", f"{WIDTH}x{HEIGHT}", *extra]
        if vendor:
            argv += ["--vendor", vendor]
        if scenes:
            argv += ["--scenes", *scenes]
        quiet = io.StringIO()
        with mock.patch.object(backend, "launch", self.fake), \
                contextlib.redirect_stdout(quiet), contextlib.redirect_stderr(quiet):
            code = backend.main(argv)
        row = out / backend.ROW
        return code, json.loads(row.read_text(encoding="utf-8")) if row.is_file() else None

    def refused(self, text, *extra, **options):
        code, row = self.run_tool(*extra, **options)
        self.assertEqual((code, row["result"]), (1, "failed"))
        self.assertTrue(any(text in failure for failure in row["failures"]), row["failures"])

    def test_a_good_card_gives_a_full_row_that_claims_no_approval(self):
        code, row = self.run_tool(scenes=())
        self.assertEqual(row["failures"], [])
        self.assertEqual(code, 0)
        self.assertEqual(set(row["scenes"]), {scene.name for scene in backend.SCENES})
        self.assertEqual(set(row["scenes"]["screens"]["images"]),
                         {f"ui-{screen}" for screen in backend.SCREENS})
        self.assertEqual((row["evidence"], row["limits"]["status"]), ("hardware", "proposed"))
        self.assertEqual(row["fallback"]["restart_on_opengl"], "not run")
        self.assertEqual(row["not_run"], [])
        for word in ("qualified", "approved"):
            self.assertNotIn(word, json.dumps(row))

    def test_every_launch_is_hidden_silent_and_uses_its_own_settings(self):
        self.run_tool(scenes=())
        for argv, environment in self.fake.calls[:-1]:
            self.assertIn("--hidden-window", argv)
            self.assertIn("--no-audio", argv)
            for key in ("APPDATA", "XDG_CONFIG_HOME"):
                self.assertTrue(environment[key].startswith(str(self.temporary)))
        self.assertEqual(self.fake.calls[-1][1]["LUMINUMBRA_VULKAN_VENDOR"], "0x10DE")

    def test_scenes_left_out_are_listed(self):
        _, row = self.run_tool()
        self.assertIn("night", row["not_run"])

    def test_a_silent_fallback_fails(self):
        self.fake.vulkan_effective = "gl"
        self.refused("did not run on vulkan")

    def test_a_validation_message_fails(self):
        self.fake.vulkan_log = "[warn] [Vulkan] wrong image layout\n"
        self.refused("wrong image layout")

    def test_a_missing_validation_layer_fails(self):
        self.fake.report = REPORT.replace("layer: loaded", "layer: not loaded")
        self.refused("validation layer was not loaded")

    def test_another_vendor_fails(self):
        self.refused("not vendor 0x1002", vendor="0x1002")

    def test_a_software_driver_is_no_card(self):
        self.fake.report = REPORT.replace("discrete", "software")
        self.refused("software driver")

    def test_a_translated_driver_is_no_card(self):
        self.fake.report = REPORT.replace("Example 1.2", "Dozen")
        self.refused("translated driver")

    def test_other_distant_land_fails(self):
        self.fake.vulkan_far = "legacy"
        self.refused("distant land was not ladder")

    def test_a_missing_image_fails(self):
        self.fake.write_vulkan = False
        self.refused("wrong images")

    def test_a_crash_fails(self):
        self.fake.vulkan_exit = None
        self.refused("ran out of time")

    def test_a_blank_image_fails(self):
        self.fake.vulkan_image = lambda pixels: pixels.__setitem__(slice(None), bytes(len(pixels)))
        self.refused("is blank")

    def test_a_different_picture_fails(self):
        def darker(pixels):
            pixels[:] = bytes(value // 2 for value in pixels)
        self.fake.vulkan_image = darker
        self.refused("Vulkan and OpenGL differ too much")

    def test_going_on_after_a_lost_device_fails(self):
        self.fake.loss_exit = 0
        self.refused("lost-device")

    def test_an_unexplained_fallback_fails(self):
        self.fake.fallback = ""
        self.refused("no-driver")

    def test_a_resize_test_that_did_not_run_fails(self):
        self.fake.tests = self.fake.tests[1:]
        self.refused(f"{backend.RESIZE_TESTS[0]}: not run")

    def test_a_skipped_test_fails(self):
        self.fake.not_run = ["NeedsSomethingElse"]
        self.refused("1 tests were skipped")

    def test_the_passes_compile_their_programs(self):
        self.run_tool()
        environment = next(e for a, e in self.fake.calls
                           if any(x.startswith("--gtest_output") for x in a))
        self.assertEqual(environment["LUMINUMBRA_SHADER_CACHE"], "0")

    def test_a_card_run_needs_a_vendor(self):
        code, row = self.run_tool(vendor=None)
        self.assertEqual((code, row), (2, None))
        self.assertEqual(self.fake.calls, [])

    def test_the_named_tests_exist(self):
        source = "".join(path.read_text(encoding="utf-8") for path in
                         (backend.ROOT / "test/rendering").glob("rhi_vulkan_*_test.cpp"))
        for name in (*backend.RESIZE_TESTS, *backend.RECOVERY_TESTS):
            suite, _, test = name.partition(".")
            self.assertRegex(source, rf"TEST(_F)?\({suite},\s*{test}\)")


if __name__ == "__main__":
    unittest.main()
