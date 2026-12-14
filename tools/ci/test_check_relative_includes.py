"""Regression tests for quoted includes that depend on the compiler search path."""

import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_relative_includes as check


class RelativeIncludeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()

    def write(self, name, text=""):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def run_check(self, *tracked):
        listing = b"".join(os.fsencode(name) + b"\0" for name in tracked)
        out, err = io.StringIO(), io.StringIO()
        with patch.object(subprocess, "check_output", return_value=listing) as git, \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = check.main(["--root", str(self.root)])
        git.assert_called_once_with(
            ["git", "ls-files", "-z", "--", "src", "include", "test", "tools", "tests"], cwd=self.root)
        return status, err.getvalue().splitlines()

    def test_search_path_fallback_is_not_a_local_match(self):
        self.write("include/luminumbra/core/Types.h")
        source = "src/client/rendering/Pass.h"
        self.write(source, '#pragma once\n#include "../../include/luminumbra/core/Types.h" // u32\n')
        self.assertEqual(self.run_check(source), (1, [f"{source}:2: ../../include/luminumbra/core/Types.h"]))
        self.write(source, '#pragma once\n#include "luminumbra/core/Types.h"\n')
        self.assertEqual(self.run_check(source), (0, []))

    def test_resolution_starts_in_the_including_directory(self):
        self.write("src/sub/Local.h")
        self.write("src/Common.h")
        self.write("src/sub/Unit.cpp", '#include "./Local.h"\n#include "../Common.h"\n')
        self.assertEqual(self.run_check("src/sub/Unit.cpp"), (0, []))

    def test_continued_directives_report_physical_line_numbers(self):
        self.write("src/Split.cpp", '#include \\\n  "../missing.h"\n#include "./also.h"\n')
        self.assertEqual(self.run_check("src/Split.cpp"), (1, [
            "src/Split.cpp:1: ../missing.h",
            "src/Split.cpp:3: ./also.h",
        ]))

    def test_all_missing_paths_in_file_and_line_order(self):
        self.write("tools/two words.c", '\ufeff # include"./missing.h"\n')
        self.write("include/A.hpp", '\n\t# include /* header */ "../missing.h"\n#include "./other.h"\n')
        self.write("tests/B.cc", '#include "./sub dir/Header.h"\n')
        self.write("test/C.inl", '#include "../missing.h"\n')
        result = self.run_check("tools/two words.c", "tests/B.cc", "include/A.hpp", "test/C.inl")
        self.assertEqual(result, (1, [
            "include/A.hpp:2: ../missing.h",
            "include/A.hpp:3: ./other.h",
            "test/C.inl:1: ../missing.h",
            "tests/B.cc:1: ./sub dir/Header.h",
            "tools/two words.c:1: ./missing.h",
        ]))

    def test_comments_literals_and_other_include_forms_are_ignored(self):
        self.write("src/File.cpp", '''// #include "./missing.h"
/*
#include "../comment.h"
*/
auto text = R"code(
#include "./literal.h"
)code";
#include <../angle.h>
#include "other.h"
#include HEADER
''')
        self.assertEqual(self.run_check("src/File.cpp"), (0, []))

    def test_only_tracked_first_party_sources_are_checked(self):
        skipped = ("src/vendor/A.h", "tools/third_party/B.cpp", "include/third-party/C.hpp",
                   "src/luminumbra_client/ui/gl3/Backend.h", "test/support/net_sockets/steam/Api.h",
                   "tools/example.md")
        for name in (*skipped, "src/untracked.cpp"):
            self.write(name, '#include "./missing.h"\n')
        self.assertEqual(self.run_check(*skipped), (0, []))

    def test_git_failure_does_not_pass_as_a_clean_tree(self):
        with patch.object(subprocess, "check_output", side_effect=subprocess.CalledProcessError(1, "git")), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(check.main(["--root", str(self.root)]), 2)


class RepositoryTests(unittest.TestCase):
    def test_tracked_relative_includes_resolve(self):
        self.assertEqual(check.scan(check.ROOT), [])


if __name__ == "__main__":
    unittest.main()
