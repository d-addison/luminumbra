#!/usr/bin/env python3
"""Contract tests for the client --hidden-window documentation lint."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SPEC = importlib.util.spec_from_file_location("check_client_hidden_window", HERE / "check_client_hidden_window.py")
assert SPEC is not None and SPEC.loader is not None
lint = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = lint
SPEC.loader.exec_module(lint)

APP = "luminumbra_client_app"
QA = "luminumbra_client_qa_app"


def fence(body: str) -> str:
    return "```sh\n" + body + "\n```\n"


class ScanTextTests(unittest.TestCase):
    def flagged(self, name: str, text: str) -> list[int]:
        return [finding.line for finding in lint.scan_text(name, text)]

    def test_fenced_command_without_the_flag_is_reported(self):
        text = "Run it:\n" + fence(f"build/debug/bin/{APP} --no-audio")
        self.assertEqual(self.flagged("docs/a.md", text), [3])

    def test_continuation_lines_are_one_command(self):
        bad = fence(f"build/debug/bin/{APP} --no-audio \\\n  --render-benchmark out.json \\\n  --capture-size 3440x1440")
        good = fence(f"build/debug/bin/{APP} --no-audio \\\n  --render-benchmark out.json \\\n  --hidden-window")
        self.assertEqual(self.flagged("docs/a.md", bad), [2])
        self.assertEqual(self.flagged("docs/a.md", good), [])

    def test_powershell_backtick_continuation_and_call_operator(self):
        bad = f"& .\\bin\\{APP}.exe `\n  --auto-create-world `\n  --no-audio\n"
        good = bad.replace("--no-audio", "--no-audio --hidden-window")
        self.assertEqual(self.flagged("tools/run.ps1", bad), [1])
        self.assertEqual(self.flagged("tools/run.ps1", good), [])

    def test_qa_client_with_options_is_covered(self):
        self.assertEqual(self.flagged("docs/a.md", fence(f"./bin/{QA} --scenario x --no-ui")), [2])
        self.assertEqual(self.flagged("docs/a.md", fence(f"./bin/{QA} --scenario x --hidden-window")), [])

    def test_inline_code_span_with_options_is_a_command(self):
        self.assertEqual(self.flagged("docs/a.md", f"Start `{APP} --no-audio` first.\n"), [1])
        self.assertEqual(self.flagged("docs/a.md", f"Start `{APP} --no-audio --hidden-window` first.\n"), [])

    def test_script_usage_text_is_covered(self):
        self.assertEqual(self.flagged("tools/x.ps1", f"  {APP}.exe --profile-fly <Seconds> --no-audio\n"), [1])
        self.assertEqual(self.flagged("tools/x.py", f'USAGE = "{APP} --no-audio"\n'), [1])
        self.assertEqual(self.flagged("tools/x.py", f'USAGE = "{APP} --no-audio --hidden-window"\n'), [])

    def test_variable_launches_are_followed_within_a_file(self):
        bad = f"$exe = Join-Path $root 'bin\\{APP}.exe'\n& $exe --load-world w --no-menu-backdrop\n"
        good = bad.replace("--no-menu-backdrop", "--no-menu-backdrop --hidden-window")
        self.assertEqual(self.flagged("tools/x.ps1", bad), [2])
        self.assertEqual(self.flagged("tools/x.ps1", good), [])
        self.assertEqual(self.flagged("tools/x.ps1", "$exe = 'other.exe'\n& $exe --load-world w\n"), [])

    def test_non_launch_mentions_are_ignored(self):
        for line in (
            f"cmake --build --preset release --target {APP}",
            f"`{APP}` runs the graphical client; use `--no-audio` to mute it.",
            f"python tools/perf/run_qualification.py --client build/bin/{APP} --out-dir out",
            f"python tools/perf/run_qualification.py --client=build/bin/{APP} --out-dir out",
            f"Get-Process {APP} -ErrorAction SilentlyContinue",
            f'$Exe = "build/release/bin/{APP}.exe",',
            "include_directories(../src/luminumbra_client --system)",
            f"{APP} has no scenario harness and refuses --scenario).",
        ):
            with self.subTest(line=line):
                self.assertEqual(self.flagged("docs/a.md", fence(line)), [])
                self.assertEqual(self.flagged("tools/a.ps1", line + "\n"), [])

    def test_bare_launch_in_a_fence_is_reported(self):
        self.assertEqual(self.flagged("docs/a.md", fence(f"build/debug/bin/{APP}")), [2])

    def test_exemption_marker_covers_the_next_command(self):
        text = fence(f"# {lint.EXEMPT} (interactive)\nbuild/debug/bin/{APP} --no-audio")
        self.assertEqual(self.flagged("docs/a.md", text), [])
        same_line = fence(f"build/debug/bin/{APP} --no-audio  # {lint.EXEMPT}")
        self.assertEqual(self.flagged("docs/a.md", same_line), [])

    def test_unhidden_recipe_in_a_text_file_is_reported(self):
        self.assertEqual(self.flagged("tools/notes.txt", f"{APP} --no-audio\n"), [1])


class RepositoryTests(unittest.TestCase):
    def test_repository_recipes_all_hide_the_window(self):
        findings = lint.scan_tree(ROOT)
        self.assertEqual([f"{f.path}:{f.line}: {f.text[:100]}" for f in findings], [])

    def test_scan_tree_reads_docs_and_tool_recipes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "docs").mkdir()
            (root / "tools/gates").mkdir(parents=True)
            (root / "docs/a.md").write_text(fence(f"{APP} --no-audio"), encoding="utf-8")
            (root / "tools/gates/run.ps1").write_text(f"& {APP}.exe --no-audio\n", encoding="utf-8")
            (root / "README.md").write_text(fence(f"{APP} --no-audio"), encoding="utf-8")
            (root / "tools/data.json").write_text(f"{APP} --no-audio\n", encoding="utf-8")
            paths = sorted(finding.path for finding in lint.scan_tree(root))
        self.assertEqual(paths, ["README.md", "docs/a.md", "tools/gates/run.ps1"])

    def test_main_exit_status_follows_findings(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "docs").mkdir()
            (root / "docs/a.md").write_text(fence(f"{APP} --no-audio --hidden-window"), encoding="utf-8")
            self.assertEqual(lint.main(["--root", str(root)]), 0)
            (root / "docs/a.md").write_text(fence(f"{APP} --no-audio"), encoding="utf-8")
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                self.assertEqual(lint.main(["--root", str(root)]), 1)
            self.assertIn("docs/a.md:2:", out.getvalue())
            self.assertIn("--hidden-window", err.getvalue())

    def test_lint_is_registered_in_the_python_lane(self):
        sys.path.insert(0, str(HERE))
        import ci_paths

        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/ci/test_check_client_hidden_window.py"), 1)
        self.assertIn("tools/ci/check_client_hidden_window.py", ci_paths.PYTHON_MODULES)


if __name__ == "__main__":
    unittest.main()
