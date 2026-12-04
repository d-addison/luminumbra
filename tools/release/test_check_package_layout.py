#!/usr/bin/env python3
"""Offline tests for the staged package layout gate."""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_package_layout as layout

ROOT = layout.ROOT
SENTINELS = ["res/shaders/g_buffer.vert", "data/audio/music.bank.json",
             "worlds/atlas/presets/default.json"]
HEADER = ('inline constexpr std::array<std::string_view, 3> kRuntimeRootSentinels = {\n'
          '    "res/shaders/g_buffer.vert", "data/audio/music.bank.json",\n'
          '    "worlds/atlas/presets/default.json"};\n')
CMAKE = """
install(TARGETS luminumbra_client_app luminumbra_server_app
        RUNTIME DESTINATION bin)
install(DIRECTORY data res worlds
        DESTINATION share/luminumbra
        PATTERN "res/audio" EXCLUDE
        PATTERN "captures" EXCLUDE)
"""


def read(relative: str) -> str:
    return (ROOT / relative).read_text(encoding="utf-8")


def stage(prefix: Path, files=SENTINELS) -> Path:
    for relative in files:
        path = prefix / "share/luminumbra" / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("fixture", encoding="utf-8")
    return prefix


class SourceParsingTests(unittest.TestCase):
    def test_sentinels_are_parsed_from_the_header(self):
        self.assertEqual(layout.parse_sentinels(HEADER), SENTINELS)

    def test_a_missing_empty_repeated_or_unsafe_list_is_refused(self):
        for text in ("", "kRuntimeRootSentinels = {};", 'kRuntimeRootSentinels = {"a/b", "a/b"};',
                     'kRuntimeRootSentinels = {"../a"};', 'kRuntimeRootSentinels = {"/a"};',
                     'kRuntimeRootSentinels = {"a//b"};'):
            with self.subTest(text=text), self.assertRaises(layout.LayoutError):
                layout.parse_sentinels(text)

    def test_installed_root_is_parsed_from_the_header(self):
        self.assertEqual(layout.parse_installed_root('constexpr const char* kInstalledRuntimeRoot = "share/x";'),
                         "share/x")
        with self.assertRaises(layout.LayoutError):
            layout.parse_installed_root("")

    def test_install_rules_are_parsed(self):
        rules = layout.parse_install_rules(CMAKE, "share/luminumbra")
        self.assertEqual(rules.directories, ["data", "res", "worlds"])
        self.assertEqual(rules.excludes, ["res/audio", "captures"])
        self.assertEqual(rules.runtime_destination, "bin")

    def test_a_missing_install_rule_is_refused(self):
        with self.assertRaises(layout.LayoutError):
            layout.parse_install_rules(CMAKE, "share/other")


class RuleAgreementTests(unittest.TestCase):
    def rules(self, cmake=CMAKE):
        return layout.parse_install_rules(cmake, "share/luminumbra")

    def test_narrow_audio_exclusion_ships_the_banks(self):
        layout.check_rules(SENTINELS, "share/luminumbra", self.rules())

    def test_blanket_audio_exclusion_drops_a_sentinel(self):
        rules = self.rules(CMAKE.replace('"res/audio"', '"audio"'))
        with self.assertRaisesRegex(layout.LayoutError, "exclude sentinel data/audio/music.bank.json"):
            layout.check_rules(SENTINELS, "share/luminumbra", rules)

    def test_sample_library_stays_excluded(self):
        rules = self.rules()
        self.assertTrue(layout.excluded("res/audio/music/a.mp3", rules.excludes))
        self.assertTrue(layout.excluded("data/captures", rules.excludes))
        self.assertFalse(layout.excluded("data/audio/music.bank.json", rules.excludes))
        self.assertFalse(layout.excluded("res/foo/audio/a.txt", rules.excludes))

    def test_an_uncopied_top_level_directory_is_refused(self):
        rules = self.rules(CMAKE.replace("data res worlds", "data res"))
        with self.assertRaisesRegex(layout.LayoutError, "do not copy worlds/"):
            layout.check_rules(SENTINELS, "share/luminumbra", rules)

    def test_binaries_outside_bin_are_refused(self):
        rules = self.rules(CMAKE.replace("RUNTIME DESTINATION bin", "RUNTIME DESTINATION libexec/lum"))
        with self.assertRaisesRegex(layout.LayoutError, "binaries install to"):
            layout.check_rules(SENTINELS, "share/luminumbra", rules)


class StageTests(unittest.TestCase):
    def test_complete_stage_passes_and_each_missing_sentinel_fails(self):
        with tempfile.TemporaryDirectory() as raw:
            prefix = stage(Path(raw))
            layout.check_stage(prefix, SENTINELS, "share/luminumbra")
            for sentinel in SENTINELS:
                path = prefix / "share/luminumbra" / sentinel
                path.unlink()
                with self.subTest(sentinel=sentinel), self.assertRaisesRegex(layout.LayoutError, sentinel):
                    layout.check_stage(prefix, SENTINELS, "share/luminumbra")
                path.write_text("fixture", encoding="utf-8")

    def test_a_directory_in_place_of_a_sentinel_fails(self):
        with tempfile.TemporaryDirectory() as raw:
            prefix = stage(Path(raw), SENTINELS[:2])
            (prefix / "share/luminumbra" / SENTINELS[2]).mkdir(parents=True)
            with self.assertRaises(layout.LayoutError):
                layout.check_stage(prefix, SENTINELS, "share/luminumbra")

    def test_a_missing_runtime_root_fails(self):
        with tempfile.TemporaryDirectory() as raw, self.assertRaises(layout.LayoutError):
            layout.check_stage(Path(raw), SENTINELS, "share/luminumbra")

    def test_assets_beside_the_binaries_do_not_count(self):
        with tempfile.TemporaryDirectory() as raw:
            prefix = Path(raw)
            for sentinel in SENTINELS:
                (prefix / "bin" / sentinel).parent.mkdir(parents=True, exist_ok=True)
                (prefix / "bin" / sentinel).write_text("fixture", encoding="utf-8")
            with self.assertRaises(layout.LayoutError):
                layout.check_stage(prefix, SENTINELS, "share/luminumbra")


class RepositoryTests(unittest.TestCase):
    """The checked-in sources must agree with each other and with the engine."""

    def test_the_repository_install_rules_ship_every_engine_sentinel(self):
        with tempfile.TemporaryDirectory() as raw:
            prefix = Path(raw)
            sentinels = layout.parse_sentinels(read(layout.RUNTIME_ROOT_HEADER))
            installed_root = layout.parse_installed_root(read(layout.FILESYSTEM_HEADER))
            for sentinel in sentinels:
                path = prefix / installed_root / sentinel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("fixture", encoding="utf-8")
            self.assertEqual(layout.check(prefix), sentinels)

    def test_the_sentinels_are_tracked_files(self):
        for sentinel in layout.parse_sentinels(read(layout.RUNTIME_ROOT_HEADER)):
            self.assertTrue((ROOT / sentinel).is_file(), sentinel)

    def test_the_runtime_root_source_has_no_second_sentinel_list(self):
        source = read("src/luminumbra_client/app/RuntimeRoot.cpp")
        for sentinel in SENTINELS:
            self.assertNotIn(f'"{sentinel}"', source)

    def test_the_sample_library_is_never_packaged(self):
        rules = layout.parse_install_rules(read(layout.CMAKE_LISTS), "share/luminumbra")
        self.assertTrue(layout.excluded("res/audio/x/y.wav", rules.excludes))


class CommandTests(unittest.TestCase):
    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = layout.main(list(argv))
        return code, out.getvalue(), err.getvalue()

    def test_pass_and_fail_exit_codes(self):
        with tempfile.TemporaryDirectory() as raw:
            code, out, _ = self.run_main("--root", str(stage(Path(raw))))
            self.assertEqual(code, 0)
            self.assertIn("package layout check: PASS", out)
        with tempfile.TemporaryDirectory() as raw:
            code, _, err = self.run_main("--root", raw)
            self.assertEqual(code, 1)
            self.assertIn("package layout check: FAIL", err)


if __name__ == "__main__":
    unittest.main()
