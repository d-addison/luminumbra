#!/usr/bin/env python3
"""First-party sources read the process environment only through core/Environment.h.

MSVC deprecates getenv with warning C4996, and release builds treat first-party warnings as
errors, so a direct call compiles on the Linux CI lanes but stops the Windows
release records build (v0.3.2-rc.1). Core::ReadEnvironment is the portable path.
"""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
HELPER = Path("src/luminumbra_common/core/Environment.h")
CALL = re.compile(r"(?<![\w.>])(?:std::|::)?getenv\s*\(")


def direct_reads(root):
    found = []
    for path in sorted((root / "src").rglob("*")):
        if path.suffix not in {".c", ".cc", ".cpp", ".h", ".hpp", ".inl"} or not path.is_file():
            continue
        relative = path.relative_to(root)
        if relative == HELPER:
            continue
        text = re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8", errors="replace"), flags=re.S)
        for number, line in enumerate(text.splitlines(), 1):
            if CALL.search(line):
                found.append(f"{relative.as_posix()}:{number}")
    return found


class EnvironmentReadTests(unittest.TestCase):
    def test_first_party_sources_use_the_portable_environment_reader(self):
        self.assertEqual(direct_reads(ROOT), [],
                         "use Luminumbra::Core::ReadEnvironment; MSVC rejects getenv under /WX as warning C4996")

    def test_detector_sees_qualified_and_unqualified_calls(self):
        for text in ('const char* v = std::getenv("X");', 'auto v = getenv ("X");', 'auto v = ::getenv("X");'):
            with self.subTest(text=text):
                self.assertTrue(CALL.search(text))
        for text in ('Core::ReadEnvironment("X")', 'object.getenv("X")', 'my_getenv("X")'):
            with self.subTest(text=text):
                self.assertFalse(CALL.search(text))

    def test_helper_itself_is_present(self):
        self.assertTrue((ROOT / HELPER).is_file())


if __name__ == "__main__":
    unittest.main()
