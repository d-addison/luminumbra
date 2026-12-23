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
        commas = f"./{APP} --render-benchmark @('out.json','--hidden-window')\n"
        # Not a PowerShell command in a shell file, an sh fence or an untagged fence: the array is not one.
        self.assertEqual(self.flagged("tools/x.sh", commas), [1])
        self.assertEqual(self.flagged("docs/a.md", fence(commas)), [2])
        self.assertEqual(self.flagged("docs/a.md", "```\n" + commas + "```\n"), [2])
        self.assertEqual(self.flagged("docs/a.md", "```text\n" + commas + "```\n"), [2])
        # PowerShell by file, by fence language, or by the way the command is written.
        self.assertEqual(self.flagged("tools/x.ps1", commas), [])
        self.assertEqual(self.flagged("docs/a.md", "```powershell\n" + commas + "```\n"), [])
        self.assertEqual(self.flagged("docs/a.md", "```pwsh\n" + commas + "```\n"), [])
        for command in (f"& ./{APP} --render-benchmark @('out.json','--hidden-window')",
                        f"PS C:\\work> .\\{APP}.exe @('--render-benchmark','out.json','--hidden-window')",
                        f"Start-Process ./{APP} -ArgumentList '--render-benchmark','out.json','--hidden-window'"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged("docs/a.md", "```\n" + command + "\n```\n"), [])
                self.assertEqual(self.flagged("tools/x.txt", command + "\n"), [])
                self.assertEqual(self.flagged("tools/x.py", f"RECIPE = {command!r}\n"), [])
        # A shell file or sh fence wins over what the command looks like.
        marked = f"& ./{APP} --render-benchmark @('out.json','--hidden-window')"
        self.assertEqual(self.flagged("tools/x.sh", marked + "\n"), [1])
        self.assertEqual(self.flagged("docs/a.md", fence(marked)), [2])
        # PowerShell arrays still need the flag as an element of their own.
        self.assertEqual(self.flagged("tools/x.ps1", f"./{APP} --render-benchmark @('out.json','a --hidden-window')\n"), [1])
        self.assertEqual(self.flagged("tools/x.ps1", f"./{APP} --render-benchmark @('out.json','--hidden-window-x')\n"), [1])

    def test_a_bare_fence_line_is_not_a_backtick_continuation(self):
        self.assertEqual(self.flagged("docs/a.md", f"```\n./{APP} --no-audio\n```\n"), [2])
        self.assertEqual(self.flagged("docs/a.md", f"```\n./{APP} --no-audio --hidden-window\n```\n"), [])
        self.assertEqual(self.flagged("docs/a.md", f"~~~\n& ./{APP} --a @('x','--hidden-window')\n~~~\n"), [])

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
        for shell, text in (("posix", "a 'b c"), ("powershell", 'a "b c'), ("powershell", "a 'b'' c"), ("cmd", 'a "b c')):
            with self.subTest(shell=shell, text=text):
                self.assertFalse(lint._segment(text, shell)[1])
        # A flag inside a quote that never closes is not an argument, even in a nested command string.
        self.assertEqual(self.flagged("tools/x.sh", f"bash -c \"./{APP} --no-audio --hidden-window 'x\"\n"), [1])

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

    def test_segmenter_forms_commands_and_complete_arguments(self):
        cases = (
            ("posix", "a 'b c' \"d e\" f\\ g h'i'", [["a", "b c", "d e", "f g", "hi"]]),
            ("posix", "a,b 'c','d' ''", [["a,b", "c,d", ""]]),
            ("posix", "\"a\\\"b\\\\c\\n\" '\\n'", [['a"b\\c\\n', "\\n"]]),
            ("posix", "(a --f)", [["a", "--f"]]),
            ("posix", "a --f > out b 2>&1 | c &> log; d >&2 & e", [["a", "--f", "b"], ["c"], ["d"], ["e"]]),
            ("posix", "a && b || c; d |& e", [["a"], ["b"], ["c"], ["d"], ["e"]]),
            # A substitution stays one argument of its command; its body is validated as nested commands before it.
            ("posix", "a $(b --x) `c` <Seconds> # gone; z", [["b", "--x"], ["a", "$(b --x)", "`c`", "<Seconds>"]]),
            ("posix", "x=$(b $(c)) \"$(d 'e)')\" f", [["c"], ["b", "$(c)"], ["d", "e)"], ["x=$(b $(c))", "$(d 'e)')", "f"]]),
            ("posix", "a\nb", [["a"], ["b"]]),
            ("powershell", "x @('a','b c', \"d\" ,e) 'it''s' \"x`\"y\" \"p\"\"q\" a` b",
             [["x", "a", "b c", "d", "e", "it's", 'x"y', 'p"q', "a b"]]),
            ("powershell", "x --x,--y '--z,--w' a, b", [["x", "--x,--y", "--z,--w", "a,b"]]),
            ("powershell", "Start-Process a --x,--y", [["Start-Process", "a", "--x", "--y"]]),
            ("powershell", "& ./a --x; & ./b | . ./c 2>&1", [["./a", "--x"], ["./b"], ["./c"]]),
            ("powershell", "a { b --x } ${exe} $(c)", [["a"], ["b", "--x"], ["${exe}", "c"]]),
            ("cmd", "a --x & b && c | d ^& e \"f & g\"", [["a", "--x"], ["b"], ["c"], ["d", "&", "e", "f & g"]]),
        )
        for shell, text, expected in cases:
            with self.subTest(shell=shell, text=text):
                commands, balanced = lint._segment(text, shell)
                self.assertTrue(balanced)
                self.assertEqual([[word.text for word in command.words] for command in commands], expected)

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

    def check(self, bad: list[str], good: list[str], names=("tools/x.sh", "tools/x.ps1", "docs/a.md")) -> None:
        """Each bad command is reported and each good command passes, as a script and in a fence."""
        for name in names:
            number = 2 if name.endswith(".md") else 1
            wrap = fence if name.endswith(".md") else str
            for command in bad:
                with self.subTest(expect="report", name=name, command=command):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [number])
            for command in good:
                with self.subTest(expect="pass", name=name, command=command):
                    self.assertEqual(self.flagged(name, wrap(command + "\n")), [])

    def test_powershell_native_arguments_keep_commas_literal(self):
        # 1: out.json,--hidden-window is ONE native argument, so it does not supply the flag.
        for name in ("tools/x.ps1", "docs/a.md", "tools/x.txt"):
            bad = [f"& ./{APP}.exe --render-benchmark out.json,--hidden-window",
                   f"& ./{APP}.exe --render-benchmark 'out.json','--hidden-window'",
                   f"& ./{APP}.exe --render-benchmark out.json , --hidden-window",
                   f"PS C:\\w> .\\{APP}.exe --render-benchmark out.json,--hidden-window"]
            good = [f"& ./{APP}.exe --render-benchmark out.json --hidden-window",
                    f"& ./{APP}.exe @('--render-benchmark','out.json','--hidden-window')",
                    f"& ./{APP}.exe --render-benchmark (1,'--hidden-window')",
                    f"Start-Process ./{APP}.exe -ArgumentList '--render-benchmark','out.json','--hidden-window'"]
            for text, expected in [(command, [1 if name != "docs/a.md" else 2]) for command in bad] + [
                    (command, []) for command in good]:
                body = "```powershell\n" + text + "\n```\n" if name == "docs/a.md" else text + "\n"
                with self.subTest(name=name, command=text):
                    self.assertEqual(self.flagged(name, body), expected)

    def test_start_process_argument_list_is_the_childs_command_line(self):
        # 2 and 6: Start-Process <client> -ArgumentList is a launch; its argument list is the child's arguments.
        target = f"./{APP}.exe"
        good = [f"Start-Process {target} -ArgumentList '--no-audio --hidden-window'",
                f'Start-Process {target} -ArgumentList "--no-audio --hidden-window"',
                f"Start-Process {target} -ArgumentList '--no-audio','--hidden-window'",
                f"Start-Process {target} -ArgumentList @('--no-audio', '--hidden-window') -Wait",
                f"Start-Process -FilePath {target} -ArgumentList '--no-audio --hidden-window' -PassThru",
                f"Start-Process -Wait {target} -Args '--hidden-window'",
                f"Start-Process {target} -ArgumentList:'--no-audio --hidden-window'",
                f"Start-Process {target} '--no-audio --hidden-window'",
                f"saps {target} -ArgumentList '--hidden-window --title \"a b\"'",
                f"Start-Process cmd -ArgumentList '/c {target} --no-audio --hidden-window'",
                f"Start-Process {target} -ArgumentList '--hidden-window' -WorkingDirectory build",
                # Array elements are joined with spaces into one command line, so this element is two arguments.
                f"Start-Process {target} -ArgumentList '--title','x --hidden-window' -Wait"]
        bad = [f"Start-Process {target} -ArgumentList '--no-audio'",
               f"Start-Process {target} -ArgumentList '--no-audio','--other'",
               f"Start-Process {target}",
               f"Start-Process -FilePath {target} -WindowStyle Hidden",
               f"Start-Process {target} -ArgumentList '--title \"x --hidden-window\"'",
               f"Start-Process {target} -ArgumentList '--no-audio' -WorkingDirectory --hidden-window",
               f"Start-Process {target} -ArgumentList '--no-audio'; Start-Process {target} -ArgumentList '--hidden-window'",
               f"Start-Process {target} -ArgumentList '--no-audio --hidden-window'; Start-Process {target} -ArgumentList '--no-audio'",
               f"Start-Process cmd -ArgumentList '/c {target} --no-audio'",
               f"Start-Process {target} -ArgumentList '--no-audio \"--hidden-window'"]
        self.check(bad, good, names=("tools/x.ps1", "tools/x.txt"))
        self.assertEqual(self.flagged("tools/x.py", f"RECIPE = \"Start-Process ./{APP} -ArgumentList '--no-audio'\"\n"), [1])
        self.assertEqual(self.flagged("tools/x.py", f"RECIPE = \"Start-Process ./{APP} -ArgumentList '--hidden-window'\"\n"), [])
        # The target may be a tracked client variable.
        assign = f"$exe = '{APP}.exe'\n"
        self.assertEqual(self.flagged("tools/x.ps1", assign + "Start-Process $exe -ArgumentList '--no-audio'\n"), [2])
        self.assertEqual(self.flagged("tools/x.ps1", assign + "Start-Process $exe -ArgumentList '--hidden-window'\n"), [])
        # A non-client target does not make anything a launch.
        self.assertEqual(self.flagged("tools/x.ps1", f"Start-Process notepad -ArgumentList 'notes.txt'\n"), [])

    def test_single_ampersand_is_a_command_boundary(self):
        # 3: a background & ends the command; redirections and the PowerShell call operator are not boundaries.
        bad = [f"./{APP} --no-audio & echo --hidden-window",
               f"./{APP} --no-audio &echo --hidden-window",
               f"./{APP} --no-audio 2>&1 & echo --hidden-window",
               f"./{APP} --hidden-window & ./{APP} --no-audio",
               f"echo a >&2 && ./{APP} --no-audio",
               f"./{APP} --no-audio >&2",
               f"./{APP} --no-audio &> out.log",
               f"./{APP} --no-audio > out.log 2>&1 &"]
        good = [f"./{APP} --hidden-window & echo hi",
                f"./{APP} --hidden-window > out.log 2>&1 &",
                f"./{APP} --hidden-window 2>&1 | tee out.log",
                f"./{APP} --hidden-window &> out.log",
                f"./{APP} --hidden-window >&2",
                f"./{APP} --hidden-window 2>/dev/null &",
                f"./{APP} --hidden-window & ./{APP} --hidden-window"]
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))
        ps_bad = [f"& ./{APP}.exe --no-audio",
                  f"& ./{APP}.exe --no-audio; & ./{APP}.exe --hidden-window",
                  f"& ./{APP}.exe --no-audio 2>&1 | Out-Null",
                  f"& ./{APP}.exe --no-audio *> out.log"]
        ps_good = [f"& ./{APP}.exe --no-audio --hidden-window",
                   f"& ./{APP}.exe --hidden-window 2>&1 | Out-Null",
                   f"if ($ok) {{ & ./{APP}.exe --hidden-window }}",
                   f"& ./{APP}.exe --hidden-window; & ./{APP}.exe --hidden-window"]
        self.check(ps_bad, ps_good, names=("tools/x.ps1",))

    def test_nested_shell_wrapper_commands_are_validated_independently(self):
        # 4: every command inside a wrapper's command string is validated on its own.
        cases = (
            ('ssh host "{}"', "posix"), ("ssh -p 22 -i key host '{}'", "posix"), ('bash -c "{}"', "posix"),
            ("sh -c '{}'", "posix"), ('bash -lc "{}"', "posix"), ("sudo bash -c '{}'", "posix"),
            ('eval "{}"', "posix"), ('ssh host bash -c "\'{}\'"', "posix"),
            ("pwsh -NoProfile -Command \"{}\"", "ps"), ("powershell -c '{}'", "ps"),
            ('cmd /c "{}"', "cmd"), ("wsl.exe -d Ubuntu -- bash -c '{}'", "posix"),
        )
        for template, kind in cases:
            visible, hidden = f"./{APP} --no-audio", f"./{APP} --no-audio --hidden-window"
            if kind == "ps":
                inner_bad = [f"& {visible}; echo --hidden-window", f"echo --hidden-window; & {visible}",
                             f"& {hidden}; & {visible}"]
                inner_good = [f"& {hidden}; echo hi", f"echo --hidden-window; & {hidden}"]
            elif kind == "cmd":
                inner_bad = [f"{visible} & echo --hidden-window", f"echo --hidden-window && {visible}"]
                inner_good = [f"{hidden} & echo hi", f"echo --hidden-window & {hidden}"]
            else:
                inner_bad = [f"{visible}; echo --hidden-window", f"echo --hidden-window && {visible}",
                             f"{hidden}; {visible}", f"{visible} & echo --hidden-window", f"{visible} | tee --hidden-window"]
                inner_good = [f"{hidden}; echo hi", f"echo --hidden-window && {hidden}", f"{hidden} | tee log"]
            for inner in inner_bad:
                command = template.format(inner)
                with self.subTest(expect="report", command=command):
                    self.assertEqual(self.flagged("tools/x.sh", command + "\n"), [1])
                    self.assertEqual(self.flagged("docs/a.md", fence(command)), [2])
            for inner in inner_good:
                command = template.format(inner)
                with self.subTest(expect="pass", command=command):
                    self.assertEqual(self.flagged("tools/x.sh", command + "\n"), [])
        # Two levels of wrapping, and an unquoted tail that runs on the far side.
        self.check([f"ssh host \"bash -c './{APP} --no-audio; echo --hidden-window'\"",
                    f"ssh host ./{APP} --no-audio \\; echo --hidden-window",
                    f"ssh host ./{APP}"],
                   [f"ssh host \"bash -c './{APP} --no-audio --hidden-window; echo hi'\"",
                    f"ssh host ./{APP} --no-audio --hidden-window",
                    f"sudo -u me ./{APP} --hidden-window"], names=("tools/x.sh", "docs/a.md"))

    def test_a_wrappers_own_flag_does_not_satisfy_a_nested_launch(self):
        # 7 and 9: the flag must be an argument of the nested client command, not of the wrapper.
        # bash -c and cmd /c do not append the wrapper's later arguments to the command string.
        bad = [f'bash -c "./{APP} --no-audio" --hidden-window',
               f"sh -c './{APP} --no-audio' x --hidden-window",
               f'ssh host --hidden-window "./{APP} --no-audio"',
               f'ssh -o Opt=--hidden-window host "./{APP} --no-audio"',
               f'cmd /c "./{APP} --no-audio" --hidden-window']
        good = [f'bash -c "./{APP} --no-audio --hidden-window" extra',
                f'ssh host "./{APP} --no-audio --hidden-window"',
                f'ssh host --hidden-window-ignored "./{APP} --hidden-window"']
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))

    def test_wrappers_that_append_their_arguments_validate_the_joined_command(self):
        # Follow-up 2: ssh, eval and powershell -Command join their arguments with spaces, so a later
        # argument reaches the client as one of its own.
        good = [f'ssh host "./{APP} --no-audio" --hidden-window',
                f"ssh -p 22 host './{APP}' --hidden-window",
                f'eval "./{APP} --no-audio" --hidden-window',
                f'pwsh -Command "& ./{APP} --no-audio" --hidden-window']
        bad = [f'ssh host "./{APP} --no-audio"',
               f'ssh host "./{APP} --no-audio" extra',
               f"ssh host ./{APP} --render-benchmark \\'out --hidden-window\\'",
               f'eval "./{APP} --no-audio" extra',
               f'pwsh -Command "& ./{APP} --no-audio" extra']
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))

    def test_segmentation_follows_the_selected_shells_escapes(self):
        # 5: PowerShell backtick escapes inside double quotes keep a quoted ; or " inside one argument.
        ps_good = [f'& ./{APP}.exe --title "say `"; hi" --hidden-window',
                   f'& ./{APP}.exe --title "a `" | b" --hidden-window',
                   f"& ./{APP}.exe --title 'a;b' --hidden-window",
                   f"& ./{APP}.exe --title a`;b --hidden-window",
                   f'& ./{APP}.exe --title "say ""; hi" --hidden-window']
        ps_bad = [f'& ./{APP}.exe --title "say `"; hi"',
                  f'& ./{APP}.exe --title "say `"; hi"; echo --hidden-window',
                  f'& ./{APP}.exe --title "x `" --hidden-window"',
                  f"& ./{APP}.exe --title a`;b; echo --hidden-window"]
        self.check(ps_bad, ps_good, names=("tools/x.ps1",))
        # POSIX escapes differ: a backslash, not a backtick, escapes inside double quotes.
        posix_good = [f'./{APP} --title "say \\"; hi" --hidden-window', f"./{APP} --title a\\;b --hidden-window"]
        posix_bad = [f'./{APP} --title "say \\"; hi"; echo --hidden-window']
        self.check(posix_bad, posix_good, names=("tools/x.sh",))

    def test_syntax_markers_apply_only_at_command_position(self):
        # 8: -ArgumentList or @( inside an argument never makes an untagged command PowerShell.
        bad = [f"./{APP} --note -ArgumentList --render-benchmark out.json,--hidden-window",
               f"./{APP} --note @( --render-benchmark out.json,--hidden-window",
               f"./{APP} --note Start-Process --render-benchmark out.json,--hidden-window",
               f"./{APP} --title 'Start-Process' out.json,--hidden-window",
               f"echo '& x' && ./{APP} --render-benchmark out.json,--hidden-window"]
        good = [f"Start-Process ./{APP} -ArgumentList '--a','--hidden-window'",
                f"echo hi; Start-Process ./{APP} -ArgumentList '--a','--hidden-window'",
                f"& ./{APP} @('--a','--hidden-window')",
                f"PS> ./{APP} @('--a','--hidden-window')"]
        for name in ("tools/x.txt", "docs/a.md"):
            for command in bad:
                body = "```\n" + command + "\n```\n" if name == "docs/a.md" else command + "\n"
                with self.subTest(expect="report", name=name, command=command):
                    self.assertEqual(self.flagged(name, body), [2 if name == "docs/a.md" else 1])
            for command in good:
                body = "```\n" + command + "\n```\n" if name == "docs/a.md" else command + "\n"
                with self.subTest(expect="pass", name=name, command=command):
                    self.assertEqual(self.flagged(name, body), [])

    def test_wrapped_and_prefixed_launches_are_at_command_position(self):
        self.check([f"sudo ./{APP}", f"env DISPLAY=:0 ./{APP} --no-audio", f"nohup ./{APP} &", f"FOO=1 ./{APP}",
                    f"timeout 5 ./{APP} --no-audio"],
                   [f"sudo ./{APP} --hidden-window", f"env DISPLAY=:0 ./{APP} --hidden-window",
                    f"FOO=1 ./{APP} --hidden-window"], names=("tools/x.sh", "docs/a.md"))
        # Text arguments are never commands.
        self.check([], [f'echo "ssh host ./{APP} --no-audio"', f"printf '%s' bash -c './{APP} --no-audio'"],
                   names=("tools/x.sh",))

    def test_command_substitution_keeps_its_enclosing_assignment_and_command(self):
        # Follow-up 1: a substitution is part of its command, so the assignment is tracked and flags after it count.
        self.check([f"client=$(command -v {APP}); $client --no-audio",
                    f"./{APP} $(echo x) --no-audio",
                    f"./{APP} --title $(echo --hidden-window)",
                    f'./{APP} --title "$(echo --hidden-window)"',
                    f"echo $(./{APP} --no-audio)",
                    f'x="$(./{APP} --no-audio)"',
                    f"./{APP} $(echo $(./{APP} --no-audio)) --hidden-window"],
                   [f"client=$(command -v {APP}); $client --no-audio --hidden-window",
                    f"./{APP} $(echo x) --hidden-window",
                    f"./{APP} --hidden-window $(echo x)",
                    f"./{APP} --title $(echo 'a)b') --hidden-window",
                    f"echo $(./{APP} --hidden-window)",
                    f"client=$(echo x); $client --no-audio"],
                   names=("tools/x.sh", "docs/a.md"))
        self.assertEqual(self.flagged("tools/x.sh", f"client=$(command -v {APP})\n$client\n"), [2])
        self.assertEqual(self.flagged("tools/x.sh", f"client=$(command -v {APP})\n$client --hidden-window\n"), [])

    def test_windows_command_line_applies_backslash_parity_before_quotes(self):
        # Follow-up 3: an even number of backslashes before a quote leaves the quote as a delimiter.
        target = f"./{APP}.exe"
        dir_arg = '--runtime-artifact-dir "C:\\my dir\\\\"'
        odd_arg = '--runtime-artifact-dir "C:\\my dir\\\\\\" --hidden-window'
        good = [f"Start-Process {target} -ArgumentList '{dir_arg} --hidden-window'",
                f"Start-Process {target} -ArgumentList '--out C:\\a\\b --hidden-window'",
                f"Start-Process {target} -ArgumentList '--out \"C:\\a\\\\\\\\\" --hidden-window'"]
        bad = [f"Start-Process {target} -ArgumentList '{odd_arg}'",
               f"Start-Process {target} -ArgumentList '{dir_arg}'",
               f"Start-Process {target} -ArgumentList '--out \"C:\\a\\\\\\\\\\\" --hidden-window'"]
        self.check(bad, good, names=("tools/x.ps1",))
        self.assertEqual(lint._split_command_line('a\\"b c\\\\"d e\\\\\\"f" g'), (['a"b', 'c\\d e\\"f', 'g'], True))
        self.assertEqual(lint._split_command_line('x\\\\y "q\\\\" z'), (['x\\\\y', "q\\", "z"], True))

    def test_wrapper_switches_without_values_do_not_hide_the_launch(self):
        # Follow-up 4: sudo -E and env -i are switches; options that take a value still consume it.
        bad = [f"sudo -E ./{APP} --no-audio", f"env -i ./{APP} --no-audio", f"sudo -E ./{APP}",
               f"sudo -E -u me ./{APP} --no-audio", f"sudo -Eu me ./{APP} --no-audio",
               f"env -i FOO=1 ./{APP} --no-audio", f"nohup -- ./{APP} --no-audio",
               f"timeout -k 5 10 ./{APP} --no-audio", f"sudo -E env -i ./{APP}",
               f"wsl -d Ubuntu -e ./{APP} --no-audio", f"xvfb-run -a ./{APP} --no-audio"]
        good = [f"sudo -E ./{APP} --hidden-window", f"env -i ./{APP} --hidden-window",
                f"sudo -E -u me ./{APP} --hidden-window", f"env -i FOO=1 ./{APP} --hidden-window",
                f"nohup -- ./{APP} --hidden-window", f"timeout -k 5 10 ./{APP} --hidden-window",
                f"xvfb-run -a ./{APP} --hidden-window",
                # The binary as the value of another option of a wrapped runner is still not a launch.
                f"sudo -E python run.py --client ./{APP} --out out", f"env -i python run.py --client ./{APP}",
                f"sudo -u ./{APP} id", f"sudo -E command -v {APP}", f"command -v ./{APP}"]
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))

    def test_text_programs_are_exempt_before_direct_launch_recognition(self):
        # Follow-up 5: echo, printf and the like print their arguments; an executable substitution still runs.
        good = [f"echo ./{APP} --no-audio", f"echo ./{APP}", f"printf '%s\\n' ./{APP} --no-audio",
                f"cat ./{APP} --no-audio", f"sudo echo ./{APP} --no-audio", f"echo $(./{APP} --hidden-window)",
                f"echo {APP} --no-audio >> notes.txt"]
        bad = [f"echo $(./{APP} --no-audio)", f"echo ./{APP} --no-audio; ./{APP} --no-audio",
               f"echo hi && ./{APP}", f"echo ./{APP} | ./{APP} --no-audio"]
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))
        self.check([], [f"echo ./{APP}.exe --no-audio", f"Write-Host ./{APP}.exe --no-audio"], names=("tools/x.ps1",))

    def test_nested_payloads_invoking_tracked_client_variables_are_validated(self):
        # Follow-up 6: the payload names no binary text, only a variable that holds the client path.
        bad = [f"client=./{APP}\nbash -c '\"$client\" --no-audio'",
               f"client=./{APP}\nbash -c \"$client --no-audio\"",
               f"client=./{APP}\nssh host '$client --no-audio'",
               f"client=./{APP}\nsh -c '${{client}}'",
               f"client=./{APP}\neval \"$client --no-audio\""]
        good = [f"client=./{APP}\nbash -c '\"$client\" --no-audio --hidden-window'",
                f"client=./{APP}\nbash -c \"$client --hidden-window\"",
                f"client=./{APP}\nbash -c 'echo hi'",
                f"client=other\nbash -c '\"$client\" --no-audio'"]
        for name in ("tools/x.sh", "docs/a.md"):
            for command in bad + good:
                number = 3 if name.endswith(".md") and command in bad else None
                text = fence(command) if name.endswith(".md") else command + "\n"
                with self.subTest(name=name, command=command):
                    found = self.flagged(name, text)
                    self.assertEqual(bool(found), command in bad)
        self.assertEqual(self.flagged("tools/x.sh", bad[0] + "\n"), [2])
        self.assertEqual(self.flagged("tools/x.ps1", f"$exe = '{APP}.exe'\npwsh -Command '& $exe --no-audio'\n"), [2])
        self.assertEqual(self.flagged("tools/x.ps1", f"$exe = '{APP}.exe'\npwsh -Command '& $exe --hidden-window'\n"), [])

    def test_a_leading_redirection_is_not_a_prompt(self):
        # Follow-up 7: only `$ ` and a PowerShell prompt are stripped; `> out.log ./client` redirects stdout.
        bad = [f"> out.log ./{APP}", f"> out.log ./{APP} --no-audio", f">> out.log ./{APP}", f"2> err.log ./{APP}",
               f"$ > out.log ./{APP}", f"$ ./{APP}", f"$ $ ./{APP} --no-audio"]
        good = [f"> out.log ./{APP} --hidden-window", f"$ ./{APP} --hidden-window",
                f"> out.log echo ./{APP}"]
        self.check(bad, good, names=("tools/x.sh", "docs/a.md"))
        for command in (f"PS C:\\work> .\\{APP}.exe --no-audio", f"PS> .\\{APP}.exe --no-audio"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged("docs/a.md", fence(command)), [2])
                self.assertEqual(self.flagged("docs/a.md", fence(command + " --hidden-window")), [])
        self.assertEqual(lint._strip_prompt("> out.log ./x"), "> out.log ./x")
        self.assertEqual(lint._strip_prompt("  $ ./x"), "./x")
        self.assertEqual(lint._strip_prompt("PS C:\\w> ./x"), "./x")

    def test_shell_markers_inside_quoted_or_escaped_text_do_not_select_powershell(self):
        # Follow-up 8: a quoted `; Start-Process` or `& x` is text, so the POSIX lexer applies and the later
        # @( ) is not an array that supplies the flag.
        bad = [f"echo 'x; Start-Process y' && ./{APP} --a @('x','--hidden-window')",
               f"./{APP} --title 'a; Start-Process b' @('--hidden-window')",
               f'./{APP} --title "a | Start-Process b" @(\'--hidden-window\')',
               f"./{APP} --title a\\;Start-Process @('--hidden-window')",
               f"./{APP} --title 'it'\\''s; saps x' @('--hidden-window')",
               f"./{APP} --title 'a & x' --note 'PS C:> y' @('--hidden-window')"]
        good = [f"echo hi; Start-Process ./{APP} -ArgumentList '--a','--hidden-window'",
                f"echo 'quoted; text'; Start-Process ./{APP} -ArgumentList '--a','--hidden-window'",
                f"& ./{APP} @('--a','--hidden-window')"]
        for name in ("tools/x.txt", "docs/a.md"):
            for command in bad:
                body = "```\n" + command + "\n```\n" if name == "docs/a.md" else command + "\n"
                with self.subTest(expect="report", name=name, command=command):
                    self.assertEqual(self.flagged(name, body), [2 if name == "docs/a.md" else 1])
            for command in good:
                body = "```\n" + command + "\n```\n" if name == "docs/a.md" else command + "\n"
                with self.subTest(expect="pass", name=name, command=command):
                    self.assertEqual(self.flagged(name, body), [])
        self.assertFalse(lint._starts_in_powershell("echo 'x; Start-Process y'"))
        self.assertTrue(lint._starts_in_powershell("echo x; Start-Process y"))
        self.assertTrue(lint._starts_in_powershell("Start-Process y"))

    def test_bare_qa_launch_is_reported(self):
        self.assertEqual(self.flagged("docs/a.md", fence(f"build/debug/bin/{QA}")), [2])
        self.assertEqual(self.flagged("tools/x.ps1", f"& .\\bin\\{QA}.exe\n"), [1])
        self.assertEqual(self.flagged("tools/x.ps1", f"& .\\bin\\{QA}.exe --hidden-window\n"), [])


class ReviewFollowUpTests(unittest.TestCase):
    """Regressions for the review follow-ups of the shell command lexer and wrapper recognizer."""

    def flagged(self, text: str, name: str = "tools/x.sh") -> list[int]:
        return [finding.line for finding in lint.scan_text(name, text)]

    def test_substitution_assignments_stay_inside_the_subshell(self):
        tracked = f"client=./{APP}\n"
        for body in ('echo "$(client=other)"', "echo $(client=other)", 'echo "$(echo x; client=other)"'):
            with self.subTest(body=body):
                self.assertEqual(self.flagged(f'{tracked}{body}\n"$client" --no-audio\n'), [3])
                self.assertEqual(self.flagged(f'{tracked}{body}\n"$client" --no-audio --hidden-window\n'), [])
        self.assertEqual(self.flagged(f'client=./{APP}; echo "$(echo x; client=other)"; $client --no-audio\n'), [1])
        # The other direction: an assignment of the client inside a substitution does not track the name outside it.
        self.assertEqual(self.flagged(f'client=other\necho "$(client=./{APP})"\n"$client" --no-audio\n'), [])
        # Inside the substitution the assignment still applies, and a client path from a substitution is tracked.
        self.assertEqual(self.flagged(f'echo "$(c=./{APP}; "$c" --no-audio)"\n'), [1])
        self.assertEqual(self.flagged(f'echo "$(c=./{APP}; "$c" --no-audio --hidden-window)"\n'), [])
        self.assertEqual(self.flagged(f'exe=$(echo ./{APP})\n"$exe" --no-audio\n'), [2])

    def test_closing_parenthesis_scan_follows_nested_quotes_and_substitutions(self):
        good = f'./{APP} --hidden-window --render-benchmark "$(echo "$(echo ")")")"\n'
        self.assertEqual(self.flagged(good), [])
        self.assertEqual(self.flagged(good.replace("--hidden-window ", "")), [1])
        self.assertEqual(lint._segment('a "$(b "$(c ")")")" d', "posix")[1], True)
        self.assertEqual(self.flagged(f"./{APP} --hidden-window \"$(echo ')' \\\")\"\n"), [])

    def test_comments_in_a_multiline_substitution_do_not_end_it(self):
        good = f'x="$(echo a # )\n./{APP} --no-audio --hidden-window\n)"'
        bad = good.replace(" --hidden-window", "")
        self.assertFalse(lint._launches(good, set()))
        self.assertTrue(lint._launches(bad, set()))
        # A comment runs to the end of its line, and the next line is a command again.
        self.assertTrue(lint._launches(f"echo a # note\n./{APP} --no-audio", set()))
        self.assertFalse(lint._launches(f"echo a # note\n./{APP} --no-audio --hidden-window", set()))
        self.assertTrue(lint._launches(f"echo a # note\ncmd; ./{APP} --no-audio # --hidden-window", set()))

    def test_lookup_only_wrapper_modes_are_not_launches(self):
        for command in (f"command -pv {APP}", f"command -v ./{APP}", f"command -V ./{APP}", f"command -p -v {APP}",
                        f"sudo -l ./{APP}", f"sudo -ll ./{APP}", f"sudo --list ./{APP}", f"sudo -lu bob ./{APP}",
                        f"sudo -v ./{APP}", f"sudo --validate ./{APP}", f"sudo -V ./{APP}",
                        f"env --version ./{APP}"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [])
        for command in (f"command -p ./{APP} --no-audio", f"sudo -u bob ./{APP} --no-audio",
                        f"sudo -E -u l ./{APP}", f"sudo -nu v ./{APP}", f"command -p ./{APP}"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [1])
                self.assertEqual(self.flagged(command + " --hidden-window\n"), [])

    def test_runaway_substitution_nesting_is_a_controlled_failure(self):
        def nested(depth: int) -> str:
            return f"./{APP} --hidden-window --render-benchmark " + '"$(echo ' * depth + "x" + ')"' * depth + "\n"

        self.assertEqual(self.flagged(nested(8)), [])
        for depth in (60, 400, 3000):
            with self.subTest(depth=depth):
                self.assertEqual(self.flagged(nested(depth)), [1])
                self.assertEqual(self.flagged(f"client=./{APP}\n" + 'echo $(echo ' * depth + ")" * depth + "\n"), [])
                self.assertEqual(self.flagged(f"client=./{APP}\n" + '"$client" ' + '$(echo ' * depth + ")" * depth + "\n"),
                                 [2])
        self.assertEqual(self.flagged(f"./{APP} --hidden-window\n" + "echo " + "$(" * 400 + ")" * 400 + "\n"), [])

    def test_tracked_variables_are_checked_where_a_wrapper_runs_them(self):
        tracked = f"client=./{APP}\n"
        for command in ('xvfb-run -a "$client"', 'sudo -E "$client"', "time $client", 'nice -n 5 "$client"',
                        'env -i HOME=/tmp "$client"', 'timeout 30 "${client}"', 'xvfb-run -a sudo -u bob "$client"'):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(tracked + command + " --no-audio\n"), [2])
                self.assertEqual(self.flagged(tracked + command + " --no-audio --hidden-window\n"), [])
        for command in ('xvfb-run -a echo "$client"', 'xvfb-run -a other "$client" --no-audio',
                        'sudo -l "$client" --no-audio', 'xvfb-run -a "$client=x"'):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(tracked + command + "\n"), [])

    def test_command_string_wrappers_leave_launch_decisions_to_the_payload(self):
        for command in (f"ssh host echo ./{APP} --no-audio", f"ssh -p 22 host printf %s ./{APP} --no-audio",
                        f"sudo ssh host echo ./{APP} --no-audio", f"eval echo ./{APP} --no-audio",
                        f"ssh host ./{APP} --no-audio --hidden-window", f"ssh host 'echo ./{APP} --no-audio'"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [])
        for command in (f"ssh host ./{APP} --no-audio", f"ssh -p 22 host ./{APP}", f"sudo ssh host ./{APP} --no-audio",
                        f"eval ./{APP} --no-audio", f"ssh host 'echo hi; ./{APP} --no-audio'"):
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [1])

    def test_env_split_string_is_validated_as_a_command(self):
        bad = (f"env -S './{APP} --no-audio'", f"env --split-string './{APP} --no-audio'",
               f"env --split-string='./{APP} --no-audio'", f"env -S'./{APP} --no-audio'",
               f"env -iS './{APP} --no-audio'", f"env -i -S 'A=b ./{APP} --no-audio'", f"env -S './{APP}'",
               f"env -S './{APP}' --no-audio", f"sudo env -S './{APP} --no-audio'", f"env -u X -S './{APP} --x'",
               f"env -S 'nice ./{APP} --no-audio'")
        for command in bad:
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [1])
        good = (f"env -S './{APP} --no-audio --hidden-window'", f"env -S './{APP}' --no-audio --hidden-window",
                f"env --split-string='./{APP} --hidden-window'", f"env -S 'echo ./{APP} --no-audio'",
                f"env -S 'echo hi'", f"env -S")
        for command in good:
            with self.subTest(command=command):
                self.assertEqual(self.flagged(command + "\n"), [])
        self.assertEqual(self.flagged(f"env -S './{APP} --no-audio'\n", "docs/a.md"), [])
        self.assertEqual(self.flagged(fence(f"env -S './{APP} --no-audio'"), "docs/a.md"), [2])


class HiddenWindowLintFollowUpTests(unittest.TestCase):
    """Regressions for the review follow-ups of the shell recognizer: env -S, ssh clusters, comments, scopes."""

    def flagged(self, text: str, name: str = "tools/x.sh") -> list[int]:
        return [finding.line for finding in lint.scan_text(name, text)]

    def test_typed_powershell_assignments_track_the_client(self):
        for constraint in ("[string]", "[System.String]", "[string[]]", "[ValidateNotNullOrEmpty()][string]"):
            with self.subTest(constraint=constraint):
                text = f"{constraint}$client='./{APP}.exe'\n& $client --no-audio\n"
                self.assertEqual(self.flagged(text, "tools/x.ps1"), [2])
                self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window"), "tools/x.ps1"), [])
                cleared = text.splitlines()[0] + f"\n{constraint}$client='other.exe'\n& $client --no-audio\n"
                self.assertEqual(self.flagged(cleared, "tools/x.ps1"), [])

    def test_inline_powershell_assignments_select_the_shell(self):
        for prefix in ("", "[string]"):
            with self.subTest(prefix=prefix):
                text = f"Set `{prefix}$client = './{APP}.exe'`.\nRun `& $client --no-audio`.\n"
                self.assertEqual(self.flagged(text, "docs/a.md"), [2])
                self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window"), "docs/a.md"), [])
        for text in (f"Print `echo '$client = ./{APP}'`.\nRun `& $client --no-audio`.\n",
                     f"Print `echo '[string]$client = ./{APP}'`.\nRun `& $client --no-audio`.\n"):
            self.assertEqual(self.flagged(text, "docs/a.md"), [])

    def test_posix_condition_assignments_track_the_client(self):
        for keyword in ("if", "elif", "while", "until"):
            with self.subTest(keyword=keyword):
                text = f'{keyword} client=$(command -v {APP}); then "$client" --no-audio; fi\n'
                self.assertEqual(self.flagged(text), [1])
                self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window")), [])
                self.assertEqual(self.flagged(
                    f'client=./{APP}\n{keyword} client=other; then "$client" --no-audio; fi\n'), [])

    def test_command_local_assignments_preserve_parent_tracking(self):
        for program in ("true", "env true", "runner --option"):
            with self.subTest(program=program):
                text = f'client=./{APP}\nclient=other {program}\n"$client" --no-audio\n'
                self.assertEqual(self.flagged(text), [3])
                self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window")), [])
                self.assertEqual(self.flagged(f'client=./{APP} {program}\n"$client" --no-audio\n'), [])
                self.assertEqual(self.flagged(f'client=./{APP}\nclient=other "$client" --no-audio\n'), [2])

    def check(self, good: list[str], bad: list[str], name: str = "tools/x.sh") -> None:
        for command in good:
            with self.subTest(accepted=command):
                self.assertEqual(self.flagged(command + "\n", name), [])
        for command in bad:
            with self.subTest(rejected=command):
                self.assertEqual(self.flagged(command + "\n", name), [1])

    def test_env_split_string_appends_later_arguments_without_reparsing_them(self):
        self.check(
            [f"env -S './{APP}' --render-benchmark 'capture (1).json' --hidden-window",
             f"env -S './{APP} --hidden-window' --render-benchmark 'capture (1).json'",
             f"env -S \"./{APP} --render-benchmark 'cap (1).json'\" --hidden-window",
             f"env --split-string='./{APP}' --render-benchmark 'a;b.json' --hidden-window"],
            [f"env -S './{APP}' --render-benchmark 'capture (1).json'",
             f"env -S './{APP}' --render-benchmark 'out --hidden-window'",
             f"env -S './{APP} --no-audio' 'x (1).json'",
             f"env -S \"./{APP} --render-benchmark 'cap (1).json'\"",
             f"env -S './{APP} --no-audio' 'a;--hidden-window'"])

    def test_env_split_end_of_options_precedes_the_command_word(self):
        self.check(
            [f"env -S '-- ./{APP} --hidden-window'", f"env -S '-- echo ./{APP} --no-audio'",
             f"env -S '-- NAME=value echo ./{APP} --no-audio'", f"env -S '-- ls ./{APP}'",
             f"env -S 'ls ./{APP}'", f"env -S '-u NAME -- ./{APP}' --hidden-window"],
            [f"env -S '-- ./{APP} --no-audio'", f"env -S '-- ./{APP}'", f"env -S '-i -- ./{APP}'",
             f"env -S '-- NAME=value ./{APP}'", f"env --split-string='--' ./{APP}"])

    def test_env_split_string_follows_env_quoting_rules(self):
        self.check(
            [f"env -S './{APP} --title \"a b\" --hidden-window'", f"env -S './{APP} --hidden-window #--no-audio'"],
            [f"env -S './{APP} --title \"a --hidden-window\"'", f"env -S './{APP} --title \"a b'"])

    def test_assignment_tracking_only_reads_assignment_positions(self):
        for argument in ("client=other", "'client=other'", '"client=other"', "$client=other"):
            for program in ("echo", "printf %s", "runner"):
                with self.subTest(program=program, argument=argument):
                    text = f'client=./{APP}\n{program} {argument}\n"$client" --no-audio\n'
                    self.assertEqual(self.flagged(text), [3])
                    self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window")), [])
        # Declaration operands assign, including quoted operands and options; other operands do not.
        for declaration in ("export", "declare", "local", "readonly"):
            with self.subTest(declaration=declaration):
                self.assertEqual(self.flagged(f'{declaration} client=./{APP}\n"$client" --no-audio\n'), [2])
                self.assertEqual(self.flagged(
                    f'client=./{APP}\n{declaration} -- "client=other"\n"$client" --no-audio\n'), [])
        self.assertEqual(self.flagged(f'first=other client=./{APP}\n"$first" --no-audio\n'), [])
        self.assertEqual(self.flagged(f'client=./{APP} second=other\n"$client" --no-audio\n'), [2])
        self.assertEqual(self.flagged(f"echo client=./{APP}\n\"$client\" --no-audio\n"), [])
        self.assertEqual(self.flagged(f'"client=./{APP}"\n"$client" --no-audio\n'), [])
        self.assertEqual(self.flagged(f'client=./{APP}\n"then" client=other\n"$client" --no-audio\n'), [3])
        self.assertEqual(self.flagged(f'"export" client=./{APP}\n"$client" --no-audio\n'), [2])
        marker = f"# {lint.EXEMPT}\n"
        self.assertEqual(self.flagged(f'client=./{APP}\n{marker}echo client=other\n"$client" --no-audio\n'), [4])
        self.assertEqual(self.flagged(
            f'$client = "./{APP}"\nWrite-Output "$client=other"\n& $client --no-audio\n', "tools/x.ps1"), [3])
        self.assertEqual(self.flagged(
            f'Use `client=./{APP}`.\nPrint `echo client=other`.\nRun `"$client" --no-audio`.\n', "docs/a.md"), [3])
        self.assertEqual(self.flagged(
            f'Print `echo client=./{APP}`.\nRun `"$client" --no-audio`.\n', "docs/a.md"), [])
        self.assertEqual(self.flagged(
            f'client=./{APP}\n{marker}client=other\n"$client" --no-audio\n'), [])
        for declaration in ("export", "declare", "local", "readonly"):
            self.assertEqual(self.flagged(
                f'client=./{APP}\n{declaration} -p client\n"$client" --no-audio\n'), [3])

    def test_env_split_payload_precedes_trailing_text_and_lookup_programs(self):
        for option in ("-S", "--split-string", "--split-string=", "-iS"):
            for tail in ("echo", "printf", "command -v", "sudo -l", "env --version"):
                separator = "" if option.endswith("=") else " "
                command = f"env {option}{separator}'./{APP} --render-benchmark' {tail}"
                with self.subTest(command=command):
                    self.check([command + " --hidden-window"], [command])
        self.check(
            [f"env -S 'echo' ./{APP} --no-audio", f"env -S 'command -v' ./{APP}",
             f"command -v env -S './{APP}'", f"env --version -S './{APP}'",
             f"env -S 'env -S \"echo\"' ./{APP}"],
            [f"sudo env -S './{APP} --render-benchmark' echo",
             f"env -S 'env -S \"./{APP} --no-audio\"' echo",
             f"env -S 'A=b ./{APP} --no-audio' echo",
             f"env -S './{APP}' echo", f"env -S 'nice ./{APP}' echo"])
        self.assertEqual(self.flagged(f'client=./{APP}\nenv -S \'"$client" --no-audio\' echo\n'), [2])
        self.check([f"env -S '' echo ./{APP}", f"env -S '# empty' echo ./{APP}"],
                   [f'env -S \'./{APP} --hidden-window\' "unfinished'])

    def test_nested_substitution_keeps_the_surrounding_word_open(self):
        for word in ("$(printf capture)#1", "$(printf capture)$(printf suffix)#1", "''#1", '""#1'):
            command = f'./{APP} --render-benchmark "$(printf %s {word}).json"'
            with self.subTest(word=word):
                self.check([command + " --hidden-window"], [command])
        # Whitespace and operators close a word, so comments still hide their parentheses.
        for separator in (" ", ";", "|", "&&"):
            command = f'./{APP} --title "$(printf %s $(printf capture){separator}# )\n echo x)"'
            with self.subTest(separator=separator):
                self.assertFalse(lint._launches(command + " --hidden-window", set()))
                self.assertTrue(lint._launches(command, set()))
        self.check([], [f'./{APP} --hidden-window "$(printf %s $(printf capture)#1"'])

    def test_env_single_quotes_honour_escaped_apostrophes_and_backslashes(self):
        for quoted, expected in ((r"'it\'s.json'", "it's.json"), (r"'capture\\'", "capture\\"),
                                 (r"'a\nb\_c\c'", r"a\nb\_c\c"), ("''", "")):
            with self.subTest(quoted=quoted):
                self.assertEqual(lint._env_split_words(quoted), ([expected], True))
                # PowerShell preserves these backslashes; POSIX removes one layer inside double quotes.
                for name, payload in (("tools/x.ps1", quoted), ("tools/x.sh", quoted.replace("\\", "\\\\"))):
                    command = f'env -S "./{APP} --render-benchmark {payload} --hidden-window"'
                    self.check([command], [command.replace(" --hidden-window", "")], name)
        self.check([f'env -S "./{APP} --render-benchmark \'it\\\'s.json\' --hidden-window"'], [])
        for invalid in ("'unfinished", "'trailing\\", r"'escaped\'", "\\"):
            with self.subTest(invalid=invalid):
                self.assertFalse(lint._env_split_words(invalid)[1])
        self.check([], [f'env -S "./{APP} --render-benchmark \'unfinished --hidden-window"'])

    def test_ssh_clustered_options_consume_their_separate_values(self):
        self.check(
            [f"ssh -tp 22 host ./{APP} --hidden-window", f"ssh -tp22 host ./{APP} --no-audio --hidden-window",
             f"ssh -Tp 22 -o X=y host './{APP} --no-audio --hidden-window'", f"ssh -tp 22 host echo ./{APP}"],
            [f"ssh -tp 22 host ./{APP}", f"ssh -tp 22 host ./{APP} --no-audio", f"ssh -tp22 host ./{APP} --no-audio",
             f"ssh -tp 22 -i key host './{APP} --no-audio'", f"ssh -t -p 22 host ./{APP}",
             f"ssh -qtl user host ./{APP} --no-audio"])

    def test_escaped_whitespace_does_not_start_a_comment_in_a_substitution(self):
        title = '--title "$(printf %s release\\ #1)"'
        self.check([f"./{APP} --hidden-window {title}"], [f"./{APP} --no-audio {title}"])
        self.check([f"./{APP} --hidden-window --title \"$(printf %s a\\;#1)\""], [])
        # A real comment still hides its parenthesis, and an escaped backslash is not an escaped space.
        real = f'x="$(echo a # )\n./{APP} --no-audio --hidden-window\n)"'
        self.assertFalse(lint._launches(real, set()))
        self.assertTrue(lint._launches(real.replace(" --hidden-window", ""), set()))
        self.assertFalse(lint._launches(f'./{APP} --hidden-window --title "$(echo a\\\\ #1\n)"\n', set()))

    def test_sibling_substitutions_do_not_share_variable_state(self):
        tracked = f"client=./{APP}; "
        self.check(
            [tracked + 'echo "$(client=other)" "$("$client" --no-audio --hidden-window)"',
             f'client=other; echo "$(client=./{APP})" "$("$client" --no-audio)"',
             f'client=other; echo "$(client=./{APP})" "$(client=./{APP})" "$("$client" --no-audio)"'],
            [tracked + 'echo "$(client=other)" "$("$client" --no-audio)"',
             tracked + 'echo "$(client=other)" "$(client=other)" "$("$client" --no-audio)"',
             tracked + 'echo $(client=other) $("$client" --no-audio)',
             tracked + 'echo "$(echo "$(client=other)" "$("$client" --no-audio)")"'])
        text = f'client=./{APP}\necho "$(client=other)" "$(client=./{APP})"\n"$client" --no-audio\n'
        self.assertEqual(self.flagged(text), [3])

    def test_assignment_tracking_ignores_comments(self):
        for comment in ("echo ready # client=other", "echo ready # x; client=other", "echo ready #client=other"):
            with self.subTest(comment=comment):
                text = f'client=./{APP}\n{comment}\n"$client" --no-audio\n'
                self.assertEqual(self.flagged(text), [3])
                self.assertEqual(self.flagged(text.replace("--no-audio", "--hidden-window")), [])
        # A comment never tracks a client either.
        self.assertEqual(self.flagged(f'client=other # ./{APP}\n"$client" --no-audio\n'), [])
        self.assertEqual(self.flagged(f'client=other # client=./{APP}\n"$client" --no-audio\n'), [])
        # A # inside a word or a quote is not a comment.
        self.assertEqual(self.flagged(f'client=./{APP}\necho a#b; client=other\n"$client" --no-audio\n'), [])
        self.assertEqual(self.flagged(f"client=./{APP}\necho 'x # y'; client=other\n\"$client\" --no-audio\n"), [])

    def test_over_nested_scopes_keep_their_top_level_assignments(self):
        deep = "echo " + "$(echo " * 60 + ")" * 60
        marker = "# hidden-window-lint: exempt"
        self.assertEqual(self.flagged(f'{marker}\nclient=./{APP}; {deep}\n"$client" --no-audio\n'), [3])
        self.assertEqual(self.flagged(f'{marker}\n{deep}; client=./{APP}\n"$client" --no-audio\n'), [3])
        self.assertEqual(self.flagged(f'client=./{APP}\n{marker}\n{deep}; client=other\n"$client" --no-audio\n'), [])
        # The marker also exempts the line below it, so the launch is two lines further down.
        self.assertEqual(self.flagged(f'client=./{APP}; {deep} {marker}\ntrue\n"$client" --no-audio\n'), [3])
        self.assertEqual(self.flagged(f'{deep}; client=./{APP} {marker}\ntrue\n"$client" --no-audio\n'), [3])
        self.assertEqual(self.flagged(f'{marker}\nclient=./{APP}; {deep}\n"$client" --no-audio --hidden-window\n'), [])
        # The over-nested text itself stays rejected when it names the client and the scope is not exempt.
        self.assertEqual(self.flagged(f"echo {'$(echo ' * 60}./{APP} --no-audio{')' * 60}\n"), [1])
        self.assertEqual(self.flagged(f"echo {'$(echo ' * 60}./{APP} --no-audio{')' * 60} {marker}\n"), [])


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
