"""scripts/lint.sh --changed-from must format-check every changed C++ file.

Its diff once used pathspecs like tools/**/*.cpp, which without glob magic need a
subdirectory, so a file directly under tools/ or src/ passed locally while CI's
full-tree check refused it.
"""
import importlib.util
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
_SPEC = importlib.util.spec_from_file_location("ci_shell", ROOT / "tools/ci/ci_shell.py")
ci_shell = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(ci_shell)
DIFF_TOOLS = ("clang-format-diff", "clang-format-diff-18", "clang-format-diff-17")
FORMATTED = '#include "a.h"\n#include "b.h"\n\nint value = 0;\n'
UNSORTED = '#include "b.h"\n#include "a.h"\n\nint value = 0;\n'


def have_tools() -> bool:
    return bool(shutil.which("clang-format")) and any(shutil.which(name) for name in DIFF_TOOLS)


@unittest.skipUnless(have_tools(), "clang-format and clang-format-diff are required")
class ChangedFormatTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="lint-changed-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        (self.tmp / "scripts").mkdir()
        shutil.copy2(ROOT / "scripts/lint.sh", self.tmp / "scripts/lint.sh")
        shutil.copy2(ROOT / ".clang-format", self.tmp / ".clang-format")
        for directory in ("src", "include", "test", "tools/nested"):
            (self.tmp / directory).mkdir(parents=True)
        for path in ("tools/top.cpp", "src/top.h", "tools/nested/deep.cpp"):
            (self.tmp / path).write_text(FORMATTED, encoding="utf-8")
        self.env = {**os.environ, "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
                    "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid"}
        for command in (["init", "-q"], ["add", "-A"], ["commit", "-q", "-m", "base"]):
            subprocess.run(["git", "-C", str(self.tmp), *command], check=True, env=self.env)

    def lint(self) -> subprocess.CompletedProcess:
        argv = [ci_shell.bash_executable(), str(self.tmp / "scripts/lint.sh"),
                "--format-only", "--changed-from", "HEAD"]
        return subprocess.run(argv,
                              cwd=self.tmp, env=self.env, capture_output=True, text=True, timeout=60)

    def test_clean_change_passes(self):
        (self.tmp / "tools/top.cpp").write_text(FORMATTED + "int other = 1;\n", encoding="utf-8")
        result = self.lint()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_top_level_files_are_checked(self):
        for path in ("tools/top.cpp", "src/top.h"):
            with self.subTest(path=path):
                (self.tmp / path).write_text(UNSORTED, encoding="utf-8")
                result = self.lint()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(path, result.stdout)
                (self.tmp / path).write_text(FORMATTED, encoding="utf-8")

    def test_nested_files_are_checked(self):
        (self.tmp / "tools/nested/deep.cpp").write_text(UNSORTED, encoding="utf-8")
        result = self.lint()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("tools/nested/deep.cpp", result.stdout)


if __name__ == "__main__":
    unittest.main()
