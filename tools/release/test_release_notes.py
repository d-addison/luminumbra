"""Offline boundary checks for the body sent to GitHub releases."""
import importlib
from pathlib import Path
import subprocess
import sys
import os
import shutil
import textwrap
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(ROOT / "tools" / "ci"))
import ci_shell


class ReleaseNotesTests(unittest.TestCase):
    def test_workflow_never_creates_release_with_oversized_notes(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        step = workflow.split("      - name: Create source-only GitHub release\n", 1)[1]
        shell = textwrap.dedent(step.split("        run: |\n", 1)[1].split("\n  binary-linux:", 1)[0])
        for generated in (False, True):
            with self.subTest(generated=generated), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "docs").mkdir()
                (root / "tools/release").mkdir(parents=True)
                helper = ROOT / "tools/release/release_notes.py"
                if helper.exists():
                    shutil.copyfile(helper, root / "tools/release/release_notes.py")
                body = root / ("generated.md" if generated else "docs/release-notes-v1.2.3.md")
                body.write_text("x" * 125001, encoding="utf-8")
                stub = (
                    'gh() { if test "$1" = api; then cat generated.md; else touch created; fi; }\n'
                    'python3() { "$TEST_PYTHON" "$@"; }\n'
                )
                env = dict(os.environ, GITHUB_REF_NAME="v1.2.3", GITHUB_REPOSITORY="owner/repo",
                           RUNNER_TEMP=directory, TEST_PYTHON=sys.executable)
                result = subprocess.run([ci_shell.bash_executable(), "-c", stub + shell], cwd=root,
                                        env=env, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertFalse((root / "created").exists())
                self.assertIn("125000", result.stderr)

    def test_workflow_helper_invokes_test_python_without_python3_on_path(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        step = workflow.split("      - name: Create source-only GitHub release\n", 1)[1]
        shell = textwrap.dedent(step.split("        run: |\n", 1)[1].split("\n  binary-linux:", 1)[0])
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "docs").mkdir()
            (root / "tools/release").mkdir(parents=True)
            shutil.copyfile(ROOT / "tools/release/release_notes.py", root / "tools/release/release_notes.py")
            (root / "docs/release-notes-v1.2.3.md").write_text("x" * 125001, encoding="utf-8")
            stub = (
                'gh() { touch created; }\n'
                'python3() { "$TEST_PYTHON" "$@"; }\n'
            )
            env = dict(os.environ, GITHUB_REF_NAME="v1.2.3", GITHUB_REPOSITORY="owner/repo",
                       RUNNER_TEMP=directory, TEST_PYTHON=sys.executable, PATH="")
            result = subprocess.run([ci_shell.bash_executable(), "-c", stub + shell], cwd=root,
                                    env=env, capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertFalse((root / "created").exists())
            self.assertIn("125000", result.stderr)

    def test_oversized_body_is_refused_before_release_creation(self):
        with tempfile.TemporaryDirectory() as directory:
            notes = Path(directory) / "notes.md"
            notes.write_text("x" * 125001, encoding="utf-8")
            result = subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("release_notes.py")),
                                     str(notes)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("125000", result.stderr)
        self.assertIn("125001", result.stderr)

    def test_character_boundary_and_invalid_bodies(self):
        helper = importlib.import_module("release_notes")
        for body in ("x" * 125000, "é" * 125000, "😀" * 125000):
            self.assertEqual(helper.validate_body(body.encode("utf-8")), body)
        for body in (b"", b" \n", b"\xff", b"x" * 125001):
            with self.subTest(body_length=len(body)), self.assertRaises(ValueError):
                helper.validate_body(body)


if __name__ == "__main__":
    unittest.main()
