#!/usr/bin/env python3
"""Executables whose sources define wmain must link with -municode on MinGW.

MinGW's default CRT startup calls main. A target that defines only wmain on Windows links only with
-municode, so MSYS2 test builds broke when a new tool target (active_region_tour) omitted it. Every
existing wmain target sets it under if(MINGW); this keeps new targets in line.
"""

from __future__ import annotations

import re
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ADD_EXECUTABLE = re.compile(r"add_executable\(\s*([A-Za-z0-9_.+-]+)\s+([^)]*)\)", re.S)
WMAIN = re.compile(r"\bint\s+wmain\s*\(")


def municode_targets(text: str) -> set[str]:
    return set(re.findall(r"target_link_options\(\s*([A-Za-z0-9_.+-]+)\s+PRIVATE\s+-municode\s*\)", text))


def no_main_targets(text: str) -> set[str]:
    """Targets compiled with a *_NO_MAIN definition: their sources' wmain is compiled out."""
    return {
        target
        for target, body in re.findall(r"target_compile_definitions\(\s*([A-Za-z0-9_.+-]+)\s+PRIVATE([^)]*)\)", text)
        if re.search(r"\b\w+_NO_MAIN\b", body)
    }


def wmain_problems(cmake: Path, root: Path = ROOT) -> list[str]:
    text = cmake.read_text(encoding="utf-8")
    linked = municode_targets(text) | no_main_targets(text)
    problems = []
    for target, body in ADD_EXECUTABLE.findall(text):
        sources = [token for token in body.split() if token.endswith((".cpp", ".cc", ".c"))]
        defines = []
        for source in sources:
            path = (cmake.parent / source).resolve()
            if path.is_file() and WMAIN.search(path.read_text(encoding="utf-8", errors="replace")):
                defines.append(source)
        if defines and target not in linked:
            problems.append(f"{cmake.relative_to(root)}: {target} defines wmain ({', '.join(defines)}) "
                            "but has no target_link_options(... PRIVATE -municode) for MinGW")
    return problems


class WmainMunicodeTests(unittest.TestCase):
    def test_every_wmain_executable_links_with_municode(self):
        problems = []
        for cmake in sorted(ROOT.glob("**/CMakeLists.txt")):
            parts = cmake.relative_to(ROOT).parts
            if parts[0] in ("build", "vendor", "third_party", ".git") or "_deps" in parts:
                continue
            problems += wmain_problems(cmake)
        self.assertEqual(problems, [])

    def test_detector_flags_a_wmain_target_without_municode(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "tool.cpp").write_text("#ifdef _WIN32\nint wmain(int, wchar_t**) { return 0; }\n#endif\n",
                                           encoding="utf-8")
            (root / "plain.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
            cmake = root / "CMakeLists.txt"
            cmake.write_text("add_executable(tool tool.cpp)\nadd_executable(plain plain.cpp)\n", encoding="utf-8")
            self.assertEqual(len(wmain_problems(cmake, root)), 1)
            cmake.write_text("add_executable(tool tool.cpp)\nif(MINGW)\n"
                             "    target_link_options(tool PRIVATE -municode)\nendif()\n", encoding="utf-8")
            self.assertEqual(wmain_problems(cmake, root), [])


if __name__ == "__main__":
    unittest.main()
