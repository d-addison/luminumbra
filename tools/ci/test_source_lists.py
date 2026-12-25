#!/usr/bin/env python3
"""Every tracked C++ source under src/ must be named by a CMake file.

A source that no list names still passes its own syntax check and only fails much
later, as an undefined symbol when a program is linked.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = re.compile(r"[\w./+-]+\.(?:cpp|cc|c)\b")


def tracked(*patterns: str) -> list[str]:
    done = subprocess.run(
        ["git", "ls-files", "-z", "--", *patterns],
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    return [name for name in done.stdout.decode("utf-8").split("\0") if name]


def named_sources(text: str) -> set[str]:
    """The path tails that a CMake file names, without its comments."""
    code = "\n".join(line.split("#", 1)[0] for line in text.splitlines())
    return {match.lstrip("./") for match in SOURCE.findall(code)}


def unlisted(sources: list[str], named: set[str]) -> list[str]:
    missing = []
    for source in sources:
        parts = source.split("/")
        if not any("/".join(parts[start:]) in named for start in range(len(parts))):
            missing.append(source)
    return missing


class SourceLists(unittest.TestCase):
    def test_every_source_is_listed(self) -> None:
        named: set[str] = set()
        for name in tracked("CMakeLists.txt", "**/CMakeLists.txt", "*.cmake"):
            named |= named_sources((ROOT / name).read_text(encoding="utf-8"))
        sources = tracked("src/*.cpp", "src/*.cc")
        self.assertGreater(len(sources), 100)
        self.assertEqual([], unlisted(sources, named), "add these to a sources.cmake")

    def test_an_unlisted_source_is_found(self) -> None:
        named = named_sources("set(A\n  ${CMAKE_CURRENT_LIST_DIR}/app/One.cpp\n  # app/Two.cpp\n)")
        self.assertEqual(
            ["src/client/app/Two.cpp"],
            unlisted(["src/client/app/One.cpp", "src/client/app/Two.cpp"], named),
        )


if __name__ == "__main__":
    unittest.main()
