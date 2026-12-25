#!/usr/bin/env python3
"""A replaced global operator new or delete must cover its whole family.

AddressSanitizer intercepts every form on its own, so a form left to the library
does not forward to the replaced one. std::stable_sort takes its buffer from the
nothrow new, so a file replacing only the throwing new and the deletes reports an
alloc-dealloc mismatch. A family is scalar or array, aligned or not; replacing
any member needs new, nothrow new, delete and nothrow delete.
"""

from pathlib import Path
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]
DEFINITION = re.compile(
    r"void\s*\*?\s*(?:__cdecl\s+)?(?<!::)\boperator\s+(new|delete)\b\s*(\[\s*\])?"
    r"\s*\(([^()]*)\)\s*(?:noexcept\s*)?\{")
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
REQUIRED = {("new", False), ("new", True), ("delete", False), ("delete", True)}


def incomplete_families(source):
    """Return the missing members of every partly replaced family."""
    families = {}
    for operator, array, parameters in DEFINITION.findall(COMMENT.sub(" ", source)):
        family = ("array" if array else "scalar",
                  "aligned" if "align_val_t" in parameters else "unaligned")
        families.setdefault(family, set()).add((operator, "nothrow_t" in parameters))
    return {family: sorted(REQUIRED - found)
            for family, found in families.items() if REQUIRED - found}


class ReplacedOperatorNewTest(unittest.TestCase):
    def test_a_missing_nothrow_new_is_refused(self):
        source = ("void* operator new(std::size_t n) { return std::malloc(n); }\n"
                  "void operator delete(void* p) noexcept { std::free(p); }\n"
                  "void operator delete(void* p, const std::nothrow_t&) noexcept {}\n"
                  "// void* operator new(std::size_t, const std::nothrow_t&) noexcept {\n"
                  "void f() { ::operator delete(::operator new(1)); }\n")
        self.assertEqual(incomplete_families(source),
                         {("scalar", "unaligned"): [("new", True)]})

    def test_the_tree_replaces_whole_families(self):
        listed = subprocess.run(
            ["git", "grep", "-z", "-l", "-E", r"operator\s+(new|delete)", "--",
             "src", "include", "test", "tools", ":!*.py"],
            cwd=ROOT, capture_output=True, check=True).stdout.decode("utf-8")
        found = {path: missing for path in listed.split("\0") if path
                 if (missing := incomplete_families(
                     (ROOT / path).read_text(encoding="utf-8")))}
        self.assertEqual(found, {})


if __name__ == "__main__":
    unittest.main()
