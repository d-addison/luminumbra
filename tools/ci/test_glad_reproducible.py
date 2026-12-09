#!/usr/bin/env python3
"""Keep GLAD generation on the specification packaged with its pinned release."""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class GladReproducibleContract(unittest.TestCase):
    def test_reproducible_is_cache_forced_before_fetchcontent(self):
        source = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        setting = re.search(
            r'^set\(GLAD_REPRODUCIBLE\s+ON\s+CACHE\s+BOOL\s+"[^"\n]*"\s+FORCE\s*\)',
            source, re.MULTILINE)
        self.assertIsNotNone(setting, "GLAD_REPRODUCIBLE must be cache-forced ON")
        self.assertLess(setting.start(), source.index("FetchContent_Declare(glad"))
        self.assertLess(setting.start(), source.index("FetchContent_MakeAvailable("))

    def test_effective_setting_overrides_stale_cache(self):
        source = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        # Evaluate the real dependency setup up to its first population call.
        # Declarations do not fetch; no dependency or native compiler is needed.
        setup = source.split("FetchContent_MakeAvailable(", 1)[0]
        with tempfile.TemporaryDirectory(prefix="glad-reproducible-") as directory:
            root = Path(directory)
            probe = root / "CMakeLists.txt"
            probe.write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'project(GladReproducibleProbe LANGUAGES NONE)\n' + setup + '\n'
                'get_property(kind CACHE GLAD_REPRODUCIBLE PROPERTY TYPE)\n'
                'get_property(value CACHE GLAD_REPRODUCIBLE PROPERTY VALUE)\n'
                'if(NOT kind STREQUAL "BOOL" OR NOT value STREQUAL "ON"\n'
                '   OR NOT GLAD_REPRODUCIBLE)\n'
                '  message(FATAL_ERROR "GLAD_REPRODUCIBLE must be BOOL ON before population")\n'
                'endif()\n', encoding="utf-8")
            for cached in (None, "OFF", "ON"):
                with self.subTest(cached=cached):
                    arguments = [] if cached is None else [f"-DGLAD_REPRODUCIBLE:BOOL={cached}"]
                    result = subprocess.run(
                        ["cmake", "-G", "Ninja", *arguments, "-S", str(root),
                         "-B", str(root / str(cached))],
                        capture_output=True, text=True, encoding="utf-8", check=False,
                        timeout=120)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
