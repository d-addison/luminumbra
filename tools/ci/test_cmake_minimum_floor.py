#!/usr/bin/env python3
"""Inline CMake scripts in Python tests must not require more than the repository's CMake.

The root CMakeLists.txt states the oldest supported CMake. Python contract tests that write
and run their own CMake scripts run on every supported host, so a script that asks for a
newer minimum fails at its first line on an older but supported CMake (#1987 asked for 3.21
in two timing helpers while the repository supports 3.20). The few intentional exceptions
are listed below with their reason and exact count, so a new one fails until it is reviewed.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MINIMUM = re.compile(r"cmake_minimum_required\(VERSION (\d+)\.(\d+)")

# path -> {version: count}. Each entry needs a reason.
ALLOWED = {
    # Runs only the MinGW runtime install helper, whose project requires 3.24.
    "test/static_preview/test_mingw_runtime_install.py": {"3.24": 1},
    # Asserts the production Windows registration prefix (3.21), then rewrites it to 3.20.
    "tools/ci/test_local_check_contracts.py": {"3.21": 2},
}


def root_minimum(root: Path) -> tuple[int, int]:
    match = MINIMUM.search((root / "CMakeLists.txt").read_text(encoding="utf-8"))
    if match is None:
        raise AssertionError("root CMakeLists.txt has no cmake_minimum_required")
    return int(match.group(1)), int(match.group(2))


def above_floor(root: Path) -> dict[str, dict[str, int]]:
    floor = root_minimum(root)
    found: dict[str, dict[str, int]] = {}
    for top in ("tools", "test"):
        for path in sorted((root / top).rglob("*.py")):
            if path.name == Path(__file__).name:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for match in MINIMUM.finditer(text):
                version = (int(match.group(1)), int(match.group(2)))
                if version > floor:
                    key = path.relative_to(root).as_posix()
                    label = f"{version[0]}.{version[1]}"
                    found.setdefault(key, {}).setdefault(label, 0)
                    found[key][label] += 1
    return found


class CMakeMinimumFloorTests(unittest.TestCase):
    def test_inline_scripts_stay_at_or_below_the_repository_minimum(self):
        self.assertEqual(
            above_floor(ROOT), ALLOWED,
            "a Python test writes a CMake script that requires more than the root "
            "CMakeLists.txt minimum; lower it, or add a reviewed entry to ALLOWED")

    def test_detector_flags_a_newer_minimum(self):
        import tempfile

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n", encoding="utf-8")
            (root / "tools").mkdir()
            (root / "test").mkdir()
            (root / "tools/test_a.py").write_text(
                "x = 'cmake_minimum_required(VERSION 3.21)\\n'\n"
                "y = 'cmake_minimum_required(VERSION 3.20)\\n'\n", encoding="utf-8")
            self.assertEqual(above_floor(root), {"tools/test_a.py": {"3.21": 1}})


if __name__ == "__main__":
    unittest.main()
