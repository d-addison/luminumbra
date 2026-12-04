#!/usr/bin/env python3
"""Contract tests for the client --hidden-window documentation lint."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import shutil
import subprocess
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

    def test_windows_absolute_paths_require_the_flag(self):
        for binary in (APP, QA):
            for command in (rf"& C:\build\bin\{binary}.exe", f"C:/build/bin/{binary}.exe",
                            rf'& "C:\build\bin\{binary}.exe"'):
                for name, wrap, number in (("tools/x.ps1", str, 1), ("docs/a.md", fence, 2)):
                    with self.subTest(command=command, name=name):
                        self.assertEqual(self.flagged(name, wrap(command + " --no-audio")), [number])
                        self.assertEqual(self.flagged(name, wrap(command + " --no-audio --hidden-window")), [])

    def test_windows_path_values_and_urls_are_not_launches(self):
        for command in (
            rf"FOO=C:\x\{APP}.exe --a",
            rf"--client=C:\x\{APP}.exe",
            rf"--client C:\x\{APP}.exe",
            f"https://example.com/{APP} --no-audio",
        ):
            for name, wrap in (("tools/x.ps1", str), ("docs/a.md", fence)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command)), [])

    def test_qa_variable_launches_require_the_flag(self):
        for name, bad in (
            ("tools/x.ps1", f"$exe = '.\\{QA}.exe'\n& $exe --scenario foliage_visual_smoke"),
            ("tools/x.sh", f"EXE=build/{QA}\n$EXE --scenario x"),
        ):
            with self.subTest(name=name):
                self.assertEqual(self.flagged(name, bad), [2])
                self.assertEqual(self.flagged(name, bad + " --hidden-window"), [])
        self.assertEqual(self.flagged("tools/x.sh", "EXE=other\n$EXE --scenario x"), [])

    def test_each_launch_in_a_command_chain_requires_the_flag(self):
        for separator in (";", "&&", "||", "|"):
            for first, second in (("--no-audio", "--hidden-window"),
                                  ("--hidden-window", "--no-audio"),
                                  ("--hidden-window", "")):
                command = f"{APP} {first} {separator} {APP} {second}"
                with self.subTest(command=command):
                    self.assertEqual(self.flagged("tools/x.sh", command), [1])
                    good = f"{APP} --hidden-window {separator} {APP} --hidden-window --no-audio"
                    self.assertEqual(self.flagged("tools/x.sh", good), [])
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --no-audio | tee x; {QA} --hidden-window"), [1])
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --no-audio --hidden-window | tee log"), [])

    def test_variable_reassignment_stops_tracking_an_unrelated_executable(self):
        for binary in (APP, QA):
            for name, assignment, invoke in (("tools/x.ps1", "$exe = ", "& $exe"),
                                             ("tools/x.sh", "exe=", "$exe")):
                bad = (f"{assignment}'build/{binary}'\n{invoke} --no-audio\n"
                       f"{assignment}'other.exe'\n{invoke} --no-audio")
                with self.subTest(binary=binary, name=name):
                    self.assertEqual(self.flagged(name, bad), [2])
                    good = bad.replace(f"{invoke} --no-audio\n", f"{invoke} --no-audio --hidden-window\n")
                    self.assertEqual(self.flagged(name, good), [])

    def test_flag_on_a_later_non_client_command_does_not_count(self):
        bad = f"{APP} --no-audio && echo --hidden-window"
        good = f"{APP} --no-audio --hidden-window && echo --hidden-window"
        for name, wrap, number in (("tools/x.sh", str, 1), ("docs/a.md", fence, 2),
                                  ("tools/x.py", lambda line: f'USAGE = "{line}"', 1)):
            with self.subTest(name=name):
                self.assertEqual(self.flagged(name, wrap(bad)), [number])
                self.assertEqual(self.flagged(name, wrap(good)), [])

    def test_each_variable_invocation_requires_the_flag(self):
        assignment = f"$exe = '{APP}.exe'\n"
        for first, second in (("--a", "--hidden-window"), ("--hidden-window", "--a")):
            with self.subTest(first=first):
                self.assertEqual(self.flagged("tools/x.ps1", assignment + f"& $exe {first}; & $exe {second}"), [2])
        good = assignment + "& $exe --a --hidden-window; & $exe --hidden-window"
        self.assertEqual(self.flagged("tools/x.ps1", good), [])

    def test_exemption_marker_covers_a_whole_command_chain(self):
        command = f"{APP} --no-audio; {QA} --scenario x"
        self.assertEqual(self.flagged("tools/x.sh", command + f" # {lint.EXEMPT}"), [])
        self.assertEqual(self.flagged("tools/x.sh", f"# {lint.EXEMPT}\n" + command), [])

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

    def test_quoted_and_escaped_separators_do_not_split_a_command(self):
        for argument in ("'out;a.json'", '"out;a.json"', "'a|b'", '"a && b"', "out\\;a.json"):
            command = f"{APP} --render-benchmark {argument} --hidden-window"
            for name, wrap in (("tools/x.sh", str), ("docs/a.md", fence)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command)), [])
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --render-benchmark 'out;a.json'"), [1])

    def test_client_command_inside_a_quoted_echo_string_is_one_command(self):
        line = f'echo "run {APP} --no-audio; then pass --hidden-window"'
        self.assertEqual(self.flagged("tools/x.sh", line), [])
        self.assertEqual(self.flagged("tools/x.py", f"print(\"echo '{APP} --a; b --hidden-window'\")"), [])
        # Unquoted inside the literal, the separator does end the client command.
        self.assertEqual(self.flagged("tools/x.py", f"print('{APP} --a; b --hidden-window')"), [1])

    def test_flag_in_a_shell_comment_is_not_an_argument(self):
        for name, wrap, number in (("tools/x.sh", str, 1), ("tools/x.ps1", str, 1), ("docs/a.md", fence, 2)):
            with self.subTest(name=name):
                self.assertEqual(self.flagged(name, wrap(f"{APP} --no-audio # --hidden-window")), [number])
                self.assertEqual(self.flagged(name, wrap(f"{APP} --no-audio --hidden-window # hidden")), [])
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --title '#1' --hidden-window"), [])
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --title a#1 --hidden-window"), [])

    def test_flag_must_be_a_whole_argument(self):
        self.assertEqual(self.flagged("tools/x.sh", f"{APP} --hidden-windowed"), [1])
        self.assertEqual(self.flagged("tools/x.ps1", f"& {APP}.exe @('--no-audio', '--hidden-window')"), [])

    def test_compact_powershell_array_elements_are_arguments(self):
        for elements in ("'--no-audio','--hidden-window'", '"--no-audio","--hidden-window"',
                         "'--hidden-window','--no-audio'", "'--no-audio' , '--hidden-window'",
                         "'--no-audio',\"--hidden-window\""):
            with self.subTest(elements=elements):
                self.assertEqual(self.flagged("tools/x.ps1", f"& ./{APP} @({elements})\n"), [])
                self.assertEqual(self.flagged("tools/x.ps1", f"Start-Process ./{APP} -ArgumentList {elements}\n"), [])
        self.assertEqual(self.flagged("tools/x.ps1", f"& ./{APP} @('--no-audio','--other')\n"), [1])
        # A comma inside one quoted value, or in an unquoted shell word, is not an array element.
        self.assertEqual(self.flagged("tools/x.ps1", f"& ./{APP} @('--no-audio','a,--hidden-window')\n"), [1])
        self.assertEqual(self.flagged("tools/x.sh", f"./{APP} --title a,--hidden-window\n"), [1])

    def test_posix_comma_joined_arguments_are_one_argument(self):
        for tail in ("'out.json','--hidden-window'", '"out.json","--hidden-window"',
                     "out.json,--hidden-window", "'out.json' ,'--hidden-window'"):
            command = f"./{APP} --render-benchmark {tail}"
            for name, wrap, number in (("tools/x.sh", str, 1), ("docs/a.md", fence, 2), ("tools/x.txt", str, 1)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [number])
        for name, wrap in (("tools/x.sh", str), ("docs/a.md", fence)):
            with self.subTest(name=name):
                good = f"./{APP} --render-benchmark 'out.json' '--hidden-window'\n"
                self.assertEqual(self.flagged(name, wrap(good)), [])
                self.assertEqual(self.flagged(name, wrap(f"./{APP} --render-benchmark out.json --hidden-window\n")), [])

    def test_powershell_syntax_follows_the_file_the_fence_or_the_command(self):
        commas = f"./{APP} --render-benchmark 'out.json','--hidden-window'\n"
        # Not a PowerShell command in a shell file, an sh fence or an untagged fence.
        self.assertEqual(self.flagged("tools/x.sh", commas), [1])
        self.assertEqual(self.flagged("docs/a.md", fence(commas)), [2])
        self.assertEqual(self.flagged("docs/a.md", "```\n" + commas + "```\n"), [2])
        self.assertEqual(self.flagged("docs/a.md", "```text\n" + commas + "```\n"), [2])
        # PowerShell by file, by fence language, or by the way the command is written.
        self.assertEqual(self.flagged("tools/x.ps1", commas), [])
        self.assertEqual(self.flagged("docs/a.md", "```powershell\n" + commas + "```\n"), [])
        self.assertEqual(self.flagged("docs/a.md", "```pwsh\n" + commas + "```\n"), [])
        for command in (f"& ./{APP} --render-benchmark 'out.json','--hidden-window'",
                        f"PS C:\\work> .\\{APP}.exe @('--render-benchmark','out.json','--hidden-window')",
                        f"Start-Process ./{APP} -ArgumentList '--render-benchmark','out.json','--hidden-window'"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged("docs/a.md", "```\n" + command + "\n```\n"), [])
                self.assertEqual(self.flagged("tools/x.txt", command + "\n"), [])
                self.assertEqual(self.flagged("tools/x.py", f"RECIPE = {command!r}\n"), [])
        # A shell file or sh fence wins over what the command looks like.
        marked = f"& ./{APP} --render-benchmark 'out.json','--hidden-window'"
        self.assertEqual(self.flagged("tools/x.sh", marked + "\n"), [1])
        self.assertEqual(self.flagged("docs/a.md", fence(marked)), [2])
        # PowerShell arrays still need the flag as an element of their own.
        self.assertEqual(self.flagged("tools/x.ps1", f"./{APP} --render-benchmark 'out.json','a --hidden-window'\n"), [1])
        self.assertEqual(self.flagged("tools/x.ps1", f"./{APP} --render-benchmark 'out.json','--hidden-window-x'\n"), [1])

    def test_a_bare_fence_line_is_not_a_backtick_continuation(self):
        self.assertEqual(self.flagged("docs/a.md", f"```\n./{APP} --no-audio\n```\n"), [2])
        self.assertEqual(self.flagged("docs/a.md", f"```\n./{APP} --no-audio --hidden-window\n```\n"), [])
        self.assertEqual(self.flagged("docs/a.md", f"~~~\n& ./{APP} --a 'x','--hidden-window'\n~~~\n"), [])

    def test_text_inside_a_quoted_argument_is_not_a_flag(self):
        for tail in ("'out --hidden-window capture.json'", '"out --hidden-window capture.json"',
                     "out\\ --hidden-window\\ capture.json", "'--hidden-window capture.json'",
                     "'out --hidden-window'", '"say \\"--hidden-window\\" now"',
                     "'it'\\''s --hidden-window'"):
            command = f"./{APP} --render-benchmark {tail}"
            for name, wrap, number in (("tools/x.sh", str, 1), ("docs/a.md", fence, 2)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [number])
        for tail in ("'out --hidden-window capture.json'", '"out --hidden-window capture.json"',
                     "'it''s --hidden-window'", '"it`" --hidden-window"', '"it"" --hidden-window"',
                     "out` --hidden-window` capture.json"):
            command = f"& ./{APP} --render-benchmark {tail}"
            with self.subTest(command=command):
                self.assertEqual(self.flagged("tools/x.ps1", command + "\n"), [1])
                self.assertEqual(self.flagged("tools/x.ps1", f"./{APP} @({tail})\n"), [1])

    def test_complete_quoted_and_escaped_arguments_still_pass(self):
        for tail in ("'out file.json' --hidden-window", '"out file.json" --hidden-window',
                     "'out file.json' '--hidden-window'", '"out file.json" "--hidden-window"',
                     "out\\ file.json \\--hidden-window", "--title 'it'\\''s' --hidden-window",
                     "--title \"say \\\"hi\\\"\" --hidden-window", "--hidden-window --title '#1'"):
            command = f"./{APP} --render-benchmark {tail}"
            for name, wrap in (("tools/x.sh", str), ("docs/a.md", fence)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [])
        self.assertEqual(self.flagged("tools/x.sh", f"(./{APP} --no-audio --hidden-window)\n"), [])
        self.assertEqual(self.flagged("tools/x.sh", f"./{APP} --no-audio --hidden-window > out.log 2>&1 &\n"), [])
        for tail in ("'out file.json' --hidden-window", "\"it`\" s\" '--hidden-window'", "'it''s' \"--hidden-window\"",
                     "out` file.json --hidden-window", "@('out file.json', '--hidden-window')",
                     "@('--hidden-window'),'out file.json'"):
            command = f"& ./{APP} --render-benchmark {tail}"
            with self.subTest(command=command):
                self.assertEqual(self.flagged("tools/x.ps1", command + "\n"), [])

    def test_unbalanced_quotes_fail_closed(self):
        for tail in ("'out.json --hidden-window", '"out.json --hidden-window', "'out.json' --hidden-window '",
                     '--hidden-window "', "out.json' --hidden-window"):
            command = f"./{APP} --render-benchmark {tail}"
            for name, wrap, number in (("tools/x.sh", str, 1), ("tools/x.ps1", str, 1), ("docs/a.md", fence, 2)):
                with self.subTest(command=command, name=name):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [number])
        self.assertEqual(self.flagged("tools/x.ps1", f"& ./{APP} @('--hidden-window\n"), [1])
        self.assertEqual(lint._tokenize("a 'b c", False), None)
        self.assertEqual(lint._tokenize('a "b c', True), None)
        self.assertEqual(lint._tokenize("a 'b'' c", True), None)

    def test_quoted_client_launches_inside_another_command_use_their_own_arguments(self):
        for good in (f"ssh host \"./{APP} --no-audio --hidden-window\"",
                     f"ssh host './{APP} --no-audio \"--hidden-window\"'"):
            with self.subTest(command=good):
                self.assertEqual(self.flagged("tools/x.sh", good + "\n"), [])
        for bad in (f"ssh host \"./{APP} --render-benchmark 'out --hidden-window'\"",
                    f"ssh host \"./{APP} --render-benchmark out.json,--hidden-window\"",
                    f"ssh host \"./{APP} --no-audio\""):
            with self.subTest(command=bad):
                self.assertEqual(self.flagged("tools/x.sh", bad + "\n"), [1])
        # A launch with its own binary argument needs the flag as an argument of the command.
        self.assertEqual(self.flagged("tools/x.sh", f"./{APP} --title './{APP} --hidden-window'\n"), [1])

    def test_tokenizer_forms_complete_arguments(self):
        cases = (
            (False, "a 'b c' \"d e\" f\\ g h'i'", ["a", "b c", "d e", "f g", "hi"]),
            (False, "a,b 'c','d' ''", ["a,b", "c,d", ""]),
            (False, "\"a\\\"b\\\\c\\n\" '\\n'", ['a"b\\c\\n', "\\n"]),
            (False, "(a --f)", ["a", "--f"]),
            (True, "@('a','b c', \"d\" ,e) 'it''s' \"x`\"y\" \"p\"\"q\" a` b", ["a", "b c", "d", "e", "it's", 'x"y', 'p"q', "a b"]),
            (True, "--x,--y '--z,--w'", ["--x", "--y", "--z,--w"]),
        )
        for powershell, text, expected in cases:
            with self.subTest(text=text):
                self.assertEqual(lint._tokenize(text, powershell), expected)

    def test_python_string_recipes_keep_their_shell_quotes_and_arguments(self):
        docstring = f'"""Run it:\n\n    "./{APP}" --no-audio\n"""\n'
        self.assertEqual(self.flagged("tools/x.py", docstring), [3])
        self.assertEqual(self.flagged("tools/x.py", docstring.replace("--no-audio", "--no-audio --hidden-window")), [])
        quoted = f"RECIPE = '\"./{APP}\" --no-audio'\n"
        self.assertEqual(self.flagged("tools/x.py", quoted), [1])
        self.assertEqual(self.flagged("tools/x.py", quoted.replace("--no-audio", "--hidden-window")), [])
        escaped = f'RECIPE = "\\"./{APP}\\" --no-audio"\n'
        self.assertEqual(self.flagged("tools/x.py", escaped), [1])
        multiline = f'RECIPE = """\n./{APP} \\\n  --no-audio\n"""\n'
        self.assertEqual(self.flagged("tools/x.py", multiline), [2])
        self.assertEqual(self.flagged("tools/x.py", multiline.replace("--no-audio", "--hidden-window")), [])
        # A name or path that only mentions the binary is not a launch, and an f-string stays one command.
        self.assertEqual(self.flagged("tools/x.py", f'NAME = "{APP}"\n'), [])
        self.assertEqual(self.flagged("tools/x.py", f'CMD = f"./{APP} --a {{x}} --hidden-window"\n'), [])
        self.assertEqual(self.flagged("tools/x.py", f'CMD = f"./{APP} --a {{x}}"\n'), [1])
        self.assertEqual(self.flagged("tools/x.py", f'CMD = "./{APP} --a"  # {lint.EXEMPT}\n'), [])

    def test_assignments_apply_in_command_order_on_one_line(self):
        for name, assignment, invoke in (("tools/x.ps1", "$exe = ", "& $exe"), ("tools/x.sh", "exe=", "$exe")):
            with self.subTest(name=name):
                later = f"{assignment}'{APP}.exe'\n{invoke} --no-audio; {assignment}'other.exe'\n"
                self.assertEqual(self.flagged(name, later), [2])
                same = f"{assignment}'{APP}.exe'; {invoke} --no-audio\n"
                self.assertEqual(self.flagged(name, same), [1])
                cleared = f"{assignment}'{APP}.exe'\n{assignment}'other.exe'; {invoke} --no-audio\n"
                self.assertEqual(self.flagged(name, cleared), [])

    def test_bare_qa_launch_is_reported(self):
        self.assertEqual(self.flagged("docs/a.md", fence(f"build/debug/bin/{QA}")), [2])
        self.assertEqual(self.flagged("tools/x.ps1", f"& .\\bin\\{QA}.exe\n"), [1])
        self.assertEqual(self.flagged("tools/x.ps1", f"& .\\bin\\{QA}.exe --hidden-window\n"), [])


class MovingHitchGateContractTests(unittest.TestCase):
    """Static contract for the PowerShell gate: no PowerShell is available to run it here."""

    def setUp(self):
        self.gate = (ROOT / "tools/gates/validate-moving-hitch.ps1").read_text(encoding="utf-8")

    def test_failed_runs_are_rejected_before_parsing(self):
        gate = self.gate
        self.assertIn("$clientExit = $LASTEXITCODE", gate)
        self.assertRegex(gate, r"if \(\$clientExit -ne 0\) \{[^}]*FAIL:[^}]*\$log[^}]*exit 1")
        self.assertLess(gate.index("if ($clientExit -ne 0)"), gate.index("ReadAllText"))

    def test_evidence_is_explicit_profiling_telemetry_not_slow_frame_counts(self):
        gate = self.gate
        self.assertRegex(gate, r"if \(\$clean -notmatch 'Entering world'\) \{[^}]*insufficient measurement evidence[^}]*exit 1")
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        self.assertIn("Entering world.", source)
        # The client brackets the fly with start and completed end records; the gate requires both.
        self.assertIn('"PROFILEFLY start seconds={:.3f}"', source)
        self.assertIn('"PROFILEFLY end frames={} slow_frames={} elapsed={:.3f} completed={}"', source)
        self.assertIn("PROFILEFLY start seconds=", gate)
        self.assertIn("PROFILEFLY end frames=([0-9]+) slow_frames=([0-9]+) elapsed=([0-9.]+) completed=([01])", gate)
        self.assertRegex(gate, r"Groups\[4\]\.Value -ne '1'[^{]*\{[^}]*insufficient measurement evidence[^}]*exit 1")
        # Slow-frame records exist only for slow frames, so their absence must not fail a run:
        # the failure exits are the exit code, the entry marker, the fly telemetry, stream
        # completeness, water-measurement completeness and the ceilings.
        self.assertEqual(gate.count("exit 1"), 6)
        self.assertNotIn("throw \"no SLOWFRAME", gate)
        self.assertNotRegex(gate, r"\$null -eq \$worst")
        self.assertNotRegex(gate, r"if \(@\(\$steady\)\.Count -eq 0[^{]*\{[^}]*exit 1")

    def test_zero_steady_state_slow_frames_report_zero_and_pass(self):
        gate = self.gate
        self.assertRegex(gate, r"if \(@\(\$steady\)\.Count -eq 0\) \{\s*Write-Host[^}]*no slow frames[^}]*\}")
        self.assertRegex(gate, r"function Max-Phase[^}]*\$m = 0\.0")
        self.assertNotIn("$m = $null", gate)
        self.assertLess(gate.index("no slow frames"), gate.index("$worstFoliage = Max-Phase"))
        self.assertTrue(gate.rstrip().endswith("exit 0"))

    def test_profile_fly_stream_is_uncapped_and_verified_complete(self):
        gate = self.gate
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        # Loading must not spend the general 400-record cap that the fly window depends on.
        self.assertIn("(profile_fly_frame || g_app.telemetry.slowFrameCount++ < 400)", source)
        self.assertIn('"  profile-fly: t={:.3f} frame={}"', source)
        self.assertLess(source.index("stream-split: process_completed"), source.index('"  profile-fly: t='))
        # Every slow frame the client counted in the window must be parsed, else the run fails.
        self.assertRegex(gate, r"if \(\[uint64\]\$flyRecords\.Count -ne \$flySlow\) \{[^}]*incomplete profiling stream[^}]*exit 1")
        self.assertNotIn("400", gate.split("#>", 1)[1])

    def test_warmup_is_fly_time_since_world_entry_not_a_record_count(self):
        gate = self.gate
        self.assertIn("[double]$WarmupSeconds", gate)
        self.assertNotIn("WarmupFrames", gate)
        self.assertIn("$steadyRecords = @($flyRecords | Where-Object { $_.T -ge $WarmupSeconds })", gate)
        # Slow frames before the fly (loading) carry no fly time and never reach the steady state.
        self.assertIn("$flyRecords = @($records | Where-Object { $null -ne $_.T })", gate)

    def test_every_profile_fly_record_needs_a_parseable_water_split(self):
        gate = self.gate
        # Only a stream-split line with a water value is a record's split.
        self.assertRegex(gate, r"if \(\$line -cmatch 'stream-split:'\) \{\s*if \(\$line -cmatch 'water=\[0-9\.\]\+'\) \{ \$current\.Split = \$line \}")
        # A fly record without one fails the run, naming the record, before any steady-state filtering.
        self.assertRegex(gate, r"\$unsplit = @\(\$flyRecords \| Where-Object \{ \$null -eq \$_\.Split \}\)\s*if \(\$unsplit\.Count -gt 0\) \{(?s:.*?)no parseable stream-split water measurement(?s:.*?)exit 1\n\}")
        self.assertLess(gate.index("$unsplit = @("), gate.index("$steadyRecords = @("))
        # The steady-state split must not silently drop records without a split.
        self.assertIn("$steadySplit = @($steadyRecords | ForEach-Object { $_.Split })", gate)
        self.assertNotRegex(gate, r"\$steadySplit[^\n]*Where-Object")


POWERSHELL = shutil.which("pwsh") or shutil.which("powershell")


@unittest.skipUnless(POWERSHELL, "PowerShell 5.1 or 7 is required to run the gate's offline log parser")
class MovingHitchGateParseLogTests(unittest.TestCase):
    """Drive the gate through -ParseLog on synthetic logs; the client is never launched."""

    GATE = ROOT / "tools/gates/validate-moving-hitch.ps1"

    @staticmethod
    def record(t: float, frame: int, water: float | None = 1.5) -> list[str]:
        lines = ["[warn] SLOWFRAME 20.0ms (50fps): sim=1.0 stream=2.0 foliage_inst=3.0 scatter=4.0"]
        if water is not None:
            lines.append(f"[warn]   stream-split: process_completed=0.1 telemetry=0.1 activation=0.2 water={water:.1f} meshing_pass=0.3 collision=0.1")
        lines.append(f"[warn]   profile-fly: t={t:.3f} frame={frame}")
        return lines

    def run_gate(self, records: list[list[str]]) -> subprocess.CompletedProcess:
        lines = ["Entering world.", "PROFILEFLY start seconds=22.000"]
        for record in records:
            lines.extend(record)
        lines.append(f"PROFILEFLY end frames=1000 slow_frames={len(records)} elapsed=22.000 completed=1")
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "hitch.txt"
            log.write_text("\n".join(lines) + "\n", encoding="utf-8")
            return subprocess.run(
                [POWERSHELL, "-NoProfile", "-NonInteractive", "-File", str(self.GATE), "-ParseLog", str(log)],
                capture_output=True, text=True, timeout=60)

    def test_complete_split_stream_passes(self):
        result = self.run_gate([self.record(1.0, 10), self.record(5.0, 50), self.record(9.0, 90)])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS", result.stdout)

    def test_a_record_without_a_stream_split_fails_naming_it(self):
        result = self.run_gate([self.record(1.0, 10), self.record(5.0, 50, water=None), self.record(9.0, 90)])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("no parseable stream-split water measurement", result.stdout)
        self.assertIn("t=5 frame=50", result.stdout)
        self.assertNotIn("PASS", result.stdout)

    def test_a_missing_split_in_the_only_steady_record_cannot_read_as_zero_water(self):
        result = self.run_gate([self.record(1.0, 10), self.record(8.0, 80, water=None)])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("t=8 frame=80", result.stdout)

    def test_a_split_line_without_a_water_value_fails(self):
        broken = self.record(8.0, 80)
        broken[1] = "[warn]   stream-split: process_completed=0.1 telemetry=0.1"
        result = self.run_gate([self.record(1.0, 10), broken])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("t=8 frame=80", result.stdout)

    def test_a_run_with_no_slow_frames_still_passes(self):
        result = self.run_gate([])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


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
