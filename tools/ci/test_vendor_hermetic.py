#!/usr/bin/env python3
"""Vendored code generators must not fetch inputs from the network at build time.

glad 0.1.x downloads the latest gl.xml from the Khronos registry unless GLAD_REPRODUCIBLE is on.
A cut-short download (http.client.IncompleteRead) failed a required preview build, and the
generated loader followed whatever the registry held that day. With GLAD_REPRODUCIBLE on, glad
generates from the gl.xml packaged with the pinned release.
"""

from __future__ import annotations

import re
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SETTING = re.compile(r"^\s*set\(\s*GLAD_REPRODUCIBLE\s+(\S+)\s+CACHE\s+BOOL\b[^)]*\bFORCE\s*\)", re.M | re.I)
DECLARE = re.compile(r"^\s*FetchContent_Declare\(\s*glad\b", re.M)


def glad_problems(vendor_cmake: Path) -> list[str]:
    text = vendor_cmake.read_text(encoding="utf-8")
    if not DECLARE.search(text):
        return []
    values = SETTING.findall(text)
    if not values:
        return ["glad is fetched but GLAD_REPRODUCIBLE is not forced; the build downloads gl.xml"]
    if any(value.upper() not in ("ON", "TRUE", "1", "YES") for value in values):
        return [f"GLAD_REPRODUCIBLE is forced to {values[-1]}; the build downloads gl.xml"]
    return []


class VendorHermeticTests(unittest.TestCase):
    def test_glad_generates_from_its_packaged_spec(self):
        self.assertEqual(glad_problems(ROOT / "vendor" / "CMakeLists.txt"), [])

    def test_detector_flags_a_missing_or_disabled_setting(self):
        declare = "FetchContent_Declare(glad GIT_REPOSITORY https://example.invalid/glad.git GIT_TAG v0.1.36)\n"
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "CMakeLists.txt"
            path.write_text(declare, encoding="utf-8")
            self.assertEqual(len(glad_problems(path)), 1)
            path.write_text('set(GLAD_REPRODUCIBLE OFF CACHE BOOL "" FORCE)\n' + declare, encoding="utf-8")
            self.assertEqual(len(glad_problems(path)), 1)
            path.write_text('set(GLAD_REPRODUCIBLE ON CACHE BOOL "" FORCE)\n' + declare, encoding="utf-8")
            self.assertEqual(glad_problems(path), [])


if __name__ == "__main__":
    unittest.main()
