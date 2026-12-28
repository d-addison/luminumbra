#!/usr/bin/env python3
"""Offline policy tests for draft guards and existing workflow routing.

Read the workflows' indented job/step blocks using only the standard library.
This is deliberately scoped to their current YAML layout, not a YAML parser.

The 72-case baseline launched 772 subprocesses on POSIX; aggregate cancellation,
ASan admission and Bash syntax cases accounted for 340, 210 and 79 launches.
Windows qualification exhausted the suite's 30-second CTest deadline without
per-case timings. Disjoint registrations isolate those workloads and keep
each 30-second deadline. Each selected case reports elapsed time so a slow case
remains visible. Native per-case qualification is still required; local timings
do not establish that every Windows case fits its deadline. Direct invocation
and unittest discovery retain the complete suite.
"""

import argparse
import ast
from collections import deque
from concurrent.futures import Future, ThreadPoolExecutor, wait
from contextlib import closing
from http.client import IncompleteRead
from itertools import islice, product
import fnmatch
import hashlib
import importlib.util
import io
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from pathlib import Path
from typing import NamedTuple
from unittest.mock import MagicMock, patch


sys.path.insert(0, str(Path(__file__).resolve().parent))
import ci_shell as shell
import base_match
import ctest_shards as shards
from check_workflow_trusted_checkout import load_yaml, workflow_files
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


REQUIRE_JQ = r"""
command -v jq >/dev/null 2>&1 || {
  echo 'Workflow recovery contracts require jq on the selected Bash PATH; install jq before running contracts.' >&2
  exit 127
}
jq --version >/dev/null || {
  echo 'Workflow recovery contracts require a working jq executable.' >&2
  exit 127
}
"""
BASH = shell.bash_executable()
ROOT = Path(__file__).resolve().parents[2]
# actions/attest-build-provenance v4.2.2, the pin release.yml already uses.
ATTEST_ACTION_SHA = "4d101475d8b20a2381f78447822ac1eab6504dd8"


def write_bash_script(path, script):
    path.write_bytes(script.replace("\r\n", "\n").encode("utf-8"))
    return path.as_posix()


def run_bash_script(script, *, flags=("-e", "-o", "pipefail"), executable=BASH, arguments=(), **kwargs):
    if kwargs.get("text") or kwargs.get("universal_newlines"):
        kwargs.setdefault("encoding", "utf-8")
    # Close the LF-only file before Bash opens it; keep scripts out of Windows argv.
    with tempfile.TemporaryDirectory(prefix="workflow shell ") as directory:
        path = write_bash_script(Path(directory) / "script.sh", script)
        return subprocess.run([executable, "--noprofile", "--norc", *flags, path, *arguments], **kwargs)


def ubuntu_workflow_script(script):
    # These workflows run on Ubuntu. Use this suite's interpreter with Ubuntu
    # text streams even when the fixture runs under native Windows Python.
    bootstrap = ("import runpy, sys; sys.stdout.reconfigure(newline='\\n'); "
                 "sys.stderr.reconfigure(newline='\\n'); sys.argv = sys.argv[1:]; "
                 "runpy.run_path(sys.argv[0], run_name='__main__')")
    command = shlex.quote(Path(sys.executable).as_posix()) + " -I -B -c " + shlex.quote(bootstrap)
    return script.replace("python3 -I -B", command)


GUARDED = {
    "ci.yml": ("linux-result", "Linux / GCC"),
    "asan.yml": ("asan", "Linux / GCC ASan"),
    "performance.yml": ("preview-frame", "Preview frame / software OpenGL"),
}
REQUIRED_CONTEXT_JOBS = {
    "ci.yml": {"linux-result": "Linux / GCC",
               "public-tree": "Public tree / inventory honesty", "lint": "Format changed files",
               "tidy": "Static analysis / clang-tidy", "gns-compile-probe": "GNS transport / compile probe",
               "diligent-rhi": "Diligent RHI / software GL"},
    "asan.yml": {"asan": "Linux / GCC ASan"},
    "docs.yml": {"doxygen": "Build Doxygen reference"},
    "performance.yml": {"runner-contract": "Runner contract / ${{ matrix.os }}",
                        "preview-frame": "Preview frame / software OpenGL"},
}

READY = "github.event_name != 'pull_request' || github.event.pull_request.draft == false"


def ci_event_condition(condition=None):
    return "${{ " + condition + " }}" if condition else None


ASAN_MINIMUM_TESTS = 2320
ASAN_REQUIRED_TESTS = (
    "ConsoleFixture.CompleteInventoryDefaultsBindingsAndUnavailableRows",
    "UiFixture.DefaultPassiveHudRendersWithoutShellOrFocusAndCanBeDisabled",
    "DeveloperPersistence.DirectConstructionMatchesFactoryDefaultsAndInitializesRecords",
)
ASAN_MERGE_COMMAND = ('python3 tools/ci/ctest_shards.py merge --profile asan --directory build/asan-shards '
                      '--output build/debug-asan/ctest.junit.xml --needs-heavy "$CI_NEEDS_HEAVY" '
                      '--reason "$CI_HEAVY_REASON"')
WINDOWS_GUARD = ("github.event_name != 'pull_request' || (github.event.pull_request.head.repo.full_name == "
                 "github.repository && contains(github.event.pull_request.labels.*.name, 'windows-proof'))")
UCRT_ROUTE = (
    "github.event_name == 'pull_request' || github.event_name == 'schedule' || "
    "github.event_name == 'workflow_dispatch' || "
    "(github.event_name == 'push' && github.ref == 'refs/heads/main')"
)
SERVER_ROUTE = (
    "((github.event_name == 'pull_request' && (github.base_ref == 'main' || "
    "(github.base_ref == 'devel' && (needs.changes.result != 'success' || "
    "needs.changes.outputs.needs_server_perf != 'false')))) || "
    "(github.event_name == 'push' && "
    "(github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel') && "
    "github.event.before != '0000000000000000000000000000000000000000'))"
)


def bash_executable() -> str:
    # Prefer Git Bash over the Windows WSL launcher. CI's shell: bash uses
    # this same Git installation; native paths work with its MSYS tools.
    git = shutil.which("git")
    if git:
        bash = Path(git).resolve().parent.parent / "bin/bash.exe"
        if bash.is_file():
            return str(bash)
    return "bash"


class WorkflowShellTests(unittest.TestCase):
    def test_release_fixture_requires_real_jq_with_a_clear_missing_dependency_error(self):
        with tempfile.TemporaryDirectory() as directory:
            result = run_bash_script(REQUIRE_JQ + "\nprintf 'body executed'\n",
                                     env={**os.environ, "PATH": Path(directory).as_posix()},
                                     capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, 127)
        self.assertIn("Workflow recovery contracts require jq on the selected Bash PATH", result.stderr)
        self.assertNotIn("body executed", result.stdout)
        result = run_bash_script("jq() { return 1; }\n" + REQUIRE_JQ,
                                 capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, 127)
        self.assertIn("require a working jq executable", result.stderr)

    def test_external_fetches_use_cached_dependencies(self):
        violations = []
        for path in sorted((ROOT / ".github/workflows").glob("*.y*ml")):
            for name, job in jobs(path.read_text(encoding="utf-8")).items():
                for reason in external_fetches(job):
                    violations.append(f"{path.name}/{name} {reason}")
        self.assertFalse(violations, "\n".join(violations))

    def test_dependency_actions_pin_cache_operations(self):
        for name in ("packages", "sources"):
            action = (ROOT / "tools/ci" / name / "action.yml").read_text(encoding="utf-8")
            self.assertEqual(re.findall(r"uses: (.+)$", action, re.M), [
                f"actions/cache/{operation}@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0"
                for operation in ("restore", "save")])
            self.assertFalse(external_fetches(action))

    def test_pacman_key_tracks_the_pinned_base_and_only_the_helper_installs(self):
        import package_cache
        for file, family in (("windows-build", "ucrt64"), ("ucrt-attribution", "attribution")):
            workflow = (ROOT / f".github/workflows/{file}.yml").read_text(encoding="utf-8")
            self.assertIn("uses: msys2/setup-msys2@" + package_cache.MSYS2_ACTION, workflow)
            self.assertIn("msys-root: ${{ steps.msys.outputs.msys2-location }}", workflow)
            self.assertLess(workflow.index("uses: msys2/setup-msys2@"), workflow.index(f"list: pacman/{family}.txt"))
            if family == "attribution":
                self.assertLess(workflow.index("uses: ./tools/ci/sources"),
                                workflow.index("bash tools/ci/ucrt_attribution.sh --cached"))
        fixture = "      - uses: msys2/setup-msys2@pin\n        with:\n          update: false\n"
        self.assertFalse(external_fetches(fixture))
        self.assertTrue(external_fetches(fixture.replace("false", "true")))
        self.assertTrue(external_fetches(fixture + "          install: git\n"))

    def test_package_cache_keys_and_lists_are_bound(self):
        import package_cache
        action = (ROOT / "tools/ci/packages/action.yml").read_text(encoding="utf-8")

        def check(text):
            self.assertNotIn("restore-keys:", text)
            self.assertEqual(re.findall(r"^        key: (.+)$", text, re.M), ["${{ steps.plan.outputs.key }}"] * 2)
            self.assertEqual(re.findall(r"^        path: (.+)$", text, re.M), ["${{ steps.plan.outputs.path }}"] * 2)
            self.assertEqual(text.count("PACKAGES: ${{ inputs.list }}"), 2)
            self.assertIn('plan "$PACKAGES"', text)
            self.assertIn('install "$PACKAGES" --cache "$CACHE_PATH" --key "$CACHE_KEY" --hit "$HIT"', text)
            self.assertIn("CACHE_KEY: ${{ steps.plan.outputs.key }}", text)
            self.assertIn("CACHE_PATH: ${{ steps.plan.outputs.path }}", text)
            self.assertIn("HIT: ${{ steps.restore.outputs.cache-hit }}", text)
            self.assertIn("if: success() && steps.restore.outputs.cache-hit != 'true'", text)
            self.assertNotIn("continue-on-error:", text)

        check(action)
        for token in ("key: ${{ steps.plan.outputs.key }}", 'plan "$PACKAGES"', 'install "$PACKAGES"',
                      "HIT: ${{ steps.restore.outputs.cache-hit }}", "PACKAGES: ${{ inputs.list }}"):
            with self.subTest(token=token), self.assertRaises(AssertionError):
                check(action.replace(token, "unrelated", 1))
        lists = set()
        for workflow in sorted((ROOT / ".github/workflows").glob("*.y*ml")):
            for job in jobs(workflow.read_text(encoding="utf-8")).values():
                for step in re.split(r"(?=^      - )", job, flags=re.M)[1:]:
                    if not re.search(r"uses: \./(?:head/)?tools/ci/packages$", step, re.M):
                        continue
                    self.assertIsNone(value(step, "continue-on-error", 8))
                    name = value(step, "list", 10)
                    self.assertRegex(name, r"^(?:apt|pip|pacman)/[a-z0-9-]+\.txt$")
                    self.assertNotRegex(step, r"(?m)^          (?:key|path|restore-keys):")
                    path = package_cache.LISTS / name
                    lists.add(path)
                    self.assertTrue(path.is_file(), name)
                    if name.startswith("apt/"):
                        bound = 5 if path.stem in {"docs", "format", "python"} else 10
                        limit = value(step, "timeout-minutes", 8) or value(job, "timeout-minutes", 4)
                        self.assertGreaterEqual(min(map(int, re.findall(r"\b[0-9]+\b", limit))), bound * 2 + 1)
        self.assertEqual(lists, set(package_cache.LISTS.glob("*/*.txt")))
        for path in lists:
            if path.parent.name == "pip":
                for line in path.read_text(encoding="utf-8").splitlines():
                    self.assertRegex(line, r"^[\w.-]+==[\d.]+(?: --hash=sha256:[a-f0-9]{64})+$")
            else:
                self.assertTrue(package_cache.package_names(path))
        sbom = package_cache.LISTS / "pip/requirements-sbom.txt"
        self.assertCountEqual([line.split()[0] for line in sbom.read_text(encoding="utf-8").splitlines()],
                              [line for line in (ROOT / "tools/release/requirements-sbom.txt").read_text(
                                  encoding="utf-8").splitlines() if "==" in line])

    def test_engine_configures_consume_the_staged_sources(self):
        action = (ROOT / "tools/ci/sources/action.yml").read_text(encoding="utf-8")
        self.assertNotIn("restore-keys:", action)
        self.assertIn("steps.sources.outputs.cache-primary-key", action)
        self.assertIn('stage --build-local "${args[@]}"', action)
        self.assertIn('if [[ "$HIT" != true ]]', action)
        self.assertIn("${{ inputs.profile }}", action)
        self.assertIn("tools/ci/deps-lock.json", action)
        self.assertIn("bytes > 500000000", action)
        self.assertIn("steps.stage.outputs.oversize != 'true'", action)
        self.assertIn("steps.sources.outputs.cache-hit != 'true'", action)
        for workflow in sorted((ROOT / ".github/workflows").glob("*.y*ml")):
            for name, job in jobs(workflow.read_text(encoding="utf-8")).items():
                for match in re.finditer(r"(?<![\w.])cmake (?:--preset |-S (?:\.|base|head) ).*", job):
                    with self.subTest(workflow=workflow.name, job=name, command=match[0]):
                        prefix = next((p + "/" for p in ("base", "head") if f"-S {p} " in match[0]), "")
                        before = job[:match.start()]
                        self.assertIn("-C " + prefix + "scratch/offline-init.cmake", match[0])
                        self.assertIn("tools/ci/sources", before)
                        if prefix:
                            self.assertIn("checkout: " + prefix, before)
                        elif name in ("gns-compile-probe", "diligent-rhi"):
                            self.assertIn("profile: " + name.split("-")[0], before)

    def test_direct_package_fetch_detector(self):
        for command in ("sudo /usr/bin/apt-get -qq update", "apt install jq", "python3 -I -m pip install x",
                        "pip3 --quiet download foo", "pacman --noconfirm -Syu", "pacman --sync jq",
                        "pacman -U https://example.invalid/package",
                        "git -c foo=bar clone repo", "echo hello && curl -fL URL", "wget URL",
                        "python -m pip \\\n install x", "curl.exe URL"):
            with self.subTest(command=command):
                self.assertTrue(external_fetches("      - run: |\n" + textwrap.indent(command, "          ")))
        self.assertFalse(external_fetches("      - run: pacman -Q\n      - run: |\n          # apt-get update\n"))

    def test_both_windows_lanes_provision_jq_before_contracts(self):
        windows = jobs((ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8"))
        msvc = windows["windows-msvc-python-contracts"]
        self.assertLess(msvc.index("Stage jq"), msvc.index("Run standalone Python contracts"))
        for fragment in ("$version = '1.8.1'", "$expected = '23cb60a1354eed6bcc8d9b9735e8c7b388cd1fdcb75726b93bc299ef22dd9334'",
                         "Get-FileHash -Algorithm SHA256",
                         "if ($actual -ne $expected)", "jq-windows-amd64.exe", "$env:GITHUB_PATH"):
            self.assertIn(fragment, msvc)
        self.assertNotIn("sha256sum.txt", msvc)
        self.assertNotIn("$entries", msvc)
        ucrt = windows["windows-ucrt64"]
        self.assertIn("list: pacman/ucrt64.txt", ucrt)
        self.assertIn("jq", (ROOT / "tools/ci/packages/pacman/ucrt64.txt").read_text(encoding="utf-8").split())

    def test_windows_candidates_prefer_git_over_wsl_for_all_git_layouts(self):
        root = r"C:\Program Files\Git"
        wsl = r"C:\Windows\System32\bash.exe"
        expected = [root + r"\bin\bash.exe", root + r"\usr\bin\bash.exe", wsl]
        for location in (r"cmd\git.exe", r"bin\git.exe", r"mingw64\bin\git.exe",
                         r"mingw32\bin\git.exe", r"usr\bin\git.exe"):
            with self.subTest(location=location):
                self.assertEqual(shell._windows_candidates(root + "\\" + location, wsl, ""), expected)
        self.assertEqual(shell._windows_candidates(None, wsl, ""), [wsl])
        self.assertEqual(shell._windows_candidates(r"relative\git.exe", None, ""), [])
        self.assertEqual(shell._windows_candidates(None, None, ""), [])

    def test_active_msys_keeps_its_path_shell_and_deduplicates_git_siblings(self):
        msys = r"D:\MSYS installation\usr\bin\bash.exe"
        git = r"D:\MSYS installation\usr\bin\git.exe"
        self.assertEqual(shell._windows_candidates(git, msys, "UCRT64"),
                         [msys, r"D:\MSYS installation\bin\bash.exe"])
        self.assertEqual(shell._windows_candidates(None, msys, "UCRT64"), [msys])

    def test_lookup_excludes_empty_and_relative_path_entries_and_cwd_results(self):
        entries = ["", ".", "relative/bin", str(ROOT / "directory with spaces")]
        with patch.object(shell.os, "get_exec_path", return_value=entries), patch.object(
                shell.shutil, "which", return_value=str(ROOT / "directory with spaces/bash")) as which:
            self.assertEqual(shell._absolute_which("bash"), str(ROOT / "directory with spaces/bash"))
            which.assert_called_once_with("bash", path=entries[-1])
            which.return_value = "bash.exe"
            self.assertIsNone(shell._absolute_which("bash"))
        with patch.object(shell.os, "get_exec_path", return_value=["", "."]), patch.object(
                shell.shutil, "which") as which:
            self.assertIsNone(shell._absolute_which("bash"))
            which.assert_not_called()

    def windows_resolution(self, msystem="", responses=None):
        git = r"C:\Program Files\Git\cmd\git.exe"
        wsl = r"C:\Windows\System32\bash.exe"

        def path(candidate):
            result = MagicMock()
            result.is_absolute.return_value = True
            result.is_file.return_value = True
            result.resolve.return_value = result
            result.__str__.return_value = candidate
            return result

        with patch.object(shell.sys, "platform", "win32"), patch.dict(
                os.environ, MSYSTEM=msystem), patch.object(
                shell, "_absolute_which", side_effect=lambda name: git if name == "git" else wsl), patch.object(
                shell, "Path", side_effect=path), patch.object(shell.os, "access", return_value=True), patch.object(
                shell.subprocess, "run", side_effect=responses) as run:
            return shell.bash_executable(), run.call_args_list

    def test_native_windows_resolution_uses_absolute_git_path_as_one_argument(self):
        success = subprocess.CompletedProcess([], 0, b"ci-bash-ready\n", b"")
        executable, calls = self.windows_resolution(responses=[success])
        self.assertEqual(executable, r"C:\Program Files\Git\bin\bash.exe")
        self.assertEqual(len(calls), 1)
        args, kwargs = calls[0]
        self.assertEqual(args[0][:-1], [executable, "--noprofile", "--norc", "-e", "-c"])
        self.assertIn('[[ "$OSTYPE" == msys* || "$OSTYPE" == cygwin ]] || { ci_bash_observe ostype; exit 12; };', args[0][-1])
        self.assertIn('[[ -n "$BASH_VERSION" ]] || { ci_bash_observe bash-version; exit 11; };', args[0][-1])
        self.assertEqual(kwargs["stdin"], subprocess.DEVNULL)
        self.assertTrue(kwargs["capture_output"])
        self.assertEqual(kwargs["timeout"], shell.PROBE_TIMEOUT_SECONDS)
        self.assertNotIn("shell", kwargs)

    def test_windows_rejects_wsl_collision_and_tries_git_siblings(self):
        wsl = subprocess.CompletedProcess([], 1, "Windows Subsystem for Linux has no installed distributions".encode("utf-16"), b"")
        success = subprocess.CompletedProcess([], 0, b"ci-bash-ready\n", b"")
        executable, calls = self.windows_resolution("UCRT64", [wsl, OSError("unusable"), success])
        self.assertEqual(executable, r"C:\Program Files\Git\usr\bin\bash.exe")
        self.assertEqual([call.args[0][0] for call in calls], [
            r"C:\Windows\System32\bash.exe", r"C:\Program Files\Git\bin\bash.exe", executable])
        with self.assertRaisesRegex(RuntimeError, "usable native Bash"):
            self.windows_resolution(responses=[wsl, wsl, wsl])

    def test_posix_lookup_preserves_path_selection_and_does_not_query_git(self):
        with patch.object(shell.sys, "platform", "linux"), patch.object(
                shell, "_absolute_which", return_value=BASH) as which:
            self.assertEqual(shell.bash_executable(), BASH)
            which.assert_called_once_with("bash")
        with patch.object(shell.sys, "platform", "linux"), patch.object(
                shell, "_absolute_which", return_value=None), self.assertRaises(RuntimeError):
            shell.bash_executable()

    def test_overrides_require_absolute_regular_executable_files_without_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve(strict=True)
            for candidate in ("", "relative/bash", str(root / "missing"), str(root)):
                with self.subTest(candidate=candidate), patch.object(shell, "_absolute_which") as which, patch.object(
                        shell.subprocess, "run") as run, self.assertRaises(RuntimeError):
                    shell.bash_executable(candidate)
                which.assert_not_called()
                run.assert_not_called()
        for failure in (False, PermissionError("denied"), RuntimeError("link loop")):
            with self.subTest(failure=failure), patch.object(shell.os, "access", **(
                    {"return_value": failure} if failure is False else {"side_effect": failure})), patch.object(
                    shell.subprocess, "run") as run, self.assertRaises(RuntimeError):
                shell.bash_executable(BASH)
            run.assert_not_called()

    def test_probe_refuses_partial_output_wsl_errors_deadline_and_unusable_binaries(self):
        failures = [
            subprocess.CompletedProcess([], 1, b"ci-bash-ready\n", b""),
            subprocess.CompletedProcess([], 0, b"ci-bash", b""),
            subprocess.CompletedProcess([], 0, b"ci-bash-ready\n", b"warning"),
            subprocess.CompletedProcess([], 0, "Windows Subsystem for Linux has no installed distributions".encode("utf-16-le"), b""),
            subprocess.TimeoutExpired([BASH], 2), PermissionError("denied"), OSError("invalid executable"),
        ]
        for failure in failures:
            with self.subTest(failure=failure), patch.object(shell.subprocess, "run", **(
                    {"side_effect": failure} if isinstance(failure, Exception) else {"return_value": failure})), self.assertRaises(RuntimeError):
                shell.bash_executable(BASH)

    def test_probe_does_not_run_inherited_shell_startup_hooks(self):
        untrusted = dict(BASH_ENV="untrusted", ENV="untrusted", SHELLOPTS="untrusted", BASHOPTS="untrusted",
                         OSTYPE="msys", BASH_VERSION="untrusted")
        untrusted["BASH_FUNC_exit%%"] = "() { return 0; }"
        with patch.dict(os.environ, untrusted), patch.object(
                shell.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, b"ci-bash-ready\n", b"")) as run:
            self.assertEqual(shell.bash_executable(BASH), BASH)
        self.assertFalse(untrusted.keys() & run.call_args.kwargs["env"].keys())

    def test_resolved_bash_executes_literal_arguments_cwd_crlf_and_exit_status(self):
        with tempfile.TemporaryDirectory(prefix="shell contract ") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "input with spaces.txt").write_bytes(b"first\r\nsecond\r\n")
            script = ('[[ "$1" == \'C:/directory with spaces/file\' && "$2" == \'a "quote"\' && -z "$3" ]]\n'
                      '[[ "$CONTRACT_VALUE" == kept ]]\n'
                      'IFS= read -r line < "input with spaces.txt"\n'
                      '[[ "$line" == $\'first\\r\' ]]\n'
                      'printf \'contract passed\\n\'\nexit 7')
            result = run_bash_script(script, executable=shell.bash_executable(),
                                    arguments=("C:/directory with spaces/file", 'a "quote"', ""),
                                    cwd=root, env=dict(os.environ, CONTRACT_VALUE="kept"),
                                    capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 7, result.stdout + result.stderr)
            self.assertEqual(result.stdout, "contract passed\n")
            self.assertEqual(result.stderr, "")

    def test_script_files_preserve_bytes_and_cleanup_after_process_failures(self):
        script = 'while read -r value; do\r\n  printf \'%s\\n\' \'a "quote" [path]\\tail\'\r\ndone\r\n'
        expected = script.replace("\r\n", "\n").encode("utf-8")
        for response in (subprocess.CompletedProcess([], 0, b"", b""),
                         subprocess.CompletedProcess([], 7, b"partial", b"\xfferror"),
                         PermissionError("denied"),
                         subprocess.TimeoutExpired([BASH], 10, output=b"partial", stderr=b"\xfferror")):
            paths = []
            def launch(command, **kwargs):
                self.assertEqual(command[:6], [BASH, "--noprofile", "--norc", "-e", "-o", "pipefail"])
                self.assertEqual(len(command), 7)
                self.assertNotIn("\\", command[-1])
                path = Path(command[-1])
                paths.append(path)
                self.assertEqual(path.read_bytes(), expected)
                # Windows refuses to rename a file that the parent left open.
                moved = path.with_suffix(".moved")
                path.rename(moved)
                moved.rename(path)
                self.assertEqual(kwargs, dict(capture_output=True, timeout=HANG_GUARD_SECONDS))
                if isinstance(response, Exception):
                    raise response
                return response
            with self.subTest(response=response), patch.object(subprocess, "run", side_effect=launch):
                if isinstance(response, Exception):
                    with self.assertRaises(type(response)):
                        run_bash_script(script, capture_output=True, timeout=HANG_GUARD_SECONDS)
                else:
                    self.assertIs(run_bash_script(script, capture_output=True, timeout=HANG_GUARD_SECONDS), response)
            self.assertEqual(len(paths), 1)
            self.assertFalse(paths[0].parent.exists())


class WorkflowShellDiagnosticTests(unittest.TestCase):
    @staticmethod
    def candidate_path(candidate):
        path = MagicMock()
        path.is_absolute.return_value = True
        path.is_file.return_value = True
        path.resolve.return_value = path
        path.__str__.return_value = candidate
        return path

    def failure(self, override=BASH, platform="linux", discoveries=None, path=None,
                access=True, response=None):
        if response is None:
            response = subprocess.CompletedProcess([], 1, b"", b"")
        run_options = ({"side_effect": response} if isinstance(response, (Exception, list))
                       else {"return_value": response})
        access_options = {"side_effect": access} if isinstance(access, Exception) else {"return_value": access}
        with patch.object(shell.sys, "platform", platform), patch.object(
                shell, "_absolute_which", side_effect=lambda name: (discoveries or {}).get(name)) as which, patch.object(
                shell, "Path", side_effect=path or self.candidate_path) as construct, patch.object(
                shell.os, "access", **access_options) as executable, patch.object(
                shell.subprocess, "run", **run_options) as run, self.assertRaises(RuntimeError) as caught:
            shell.bash_executable(override)
        message = str(caught.exception)
        self.assertTrue(message.startswith("A usable native Bash is required"))
        self.assertLess(len(message), 24 * 1024)
        return message, which, construct, executable, run

    def test_failure_reports_actual_absolute_discovery_and_allowlisted_platform_context(self):
        environment = {
            "PATH": os.pathsep.join(("", ".", "relative/bin", str(ROOT / "absolute bin"))),
            "PATHEXT": ".EXE;.CMD", "MSYSTEM": "UCRT64", "MSYS2_ARG_CONV_EXCL": "*",
            "MSYS_NO_PATHCONV": "1", "MSYS2_ENV_CONV_EXCL": "PATH", "MSYS2_PATH_TYPE": "minimal",
            "ACCESS_TOKEN": "private-value", "BASH_ENV": "private-hook", "BASH_FUNC_exit%%": "private-function",
        }
        entries = ["", ".", "relative/bin", str(ROOT / "absolute bin")]
        for found in (None, "bash.exe"):
            with self.subTest(found=found), patch.dict(os.environ, environment, clear=True), patch.object(
                    shell.sys, "platform", "linux"), patch.object(shell.sys, "executable", "C:/runtime/python.exe"), patch.object(
                    shell.os, "get_exec_path", return_value=entries) as get_path, patch.object(
                    shell.shutil, "which", return_value=found) as which, patch.object(
                    shell.subprocess, "run") as run, self.assertRaises(RuntimeError) as caught:
                shell.bash_executable()
            message = str(caught.exception)
            for fragment in ("interpreter='C:/runtime/python.exe'", "python=", "sys.platform='linux'",
                             f"path_module={os.path.__name__!r}", f"pathsep={os.pathsep!r}", "os.name=",
                             f"discovery.bash.absolute_PATH={entries[-1]!r}", f"discovery.bash.which={found!r}",
                             "discovery.bash=None", "candidates=0", "absolute PATH entries only"):
                self.assertIn(fragment, message)
            for name, value in environment.items():
                if name not in ("ACCESS_TOKEN", "BASH_ENV", "BASH_FUNC_exit%%"):
                    self.assertIn(f"{name}={value!r}", message)
            for private in ("ACCESS_TOKEN", "private-value", "private-hook", "private-function", "BASH_ENV", "BASH_FUNC_"):
                self.assertNotIn(private, message)
            get_path.assert_called_once_with()
            which.assert_called_once_with("bash", path=entries[-1])
            run.assert_not_called()

    def test_nested_discovery_keeps_failure_observations_isolated(self):
        outer_path = str(ROOT / "outer bin")
        inner_path = str(ROOT / "inner bin")
        inner_messages = []

        def lookup(name, *, path):
            self.assertEqual(name, "bash")
            if path == outer_path:
                with self.assertRaises(RuntimeError) as inner:
                    shell.bash_executable()
                inner_messages.append(str(inner.exception))
            return None

        with patch.object(shell.sys, "platform", "linux"), patch.object(
                shell.os, "get_exec_path", side_effect=[[outer_path], [inner_path]]) as get_path, patch.object(
                shell.shutil, "which", side_effect=lookup) as which, patch.object(
                shell.subprocess, "run") as run, self.assertRaises(RuntimeError) as outer:
            shell.bash_executable()
        self.assertEqual(get_path.call_count, 2)
        self.assertEqual(which.call_count, 2)
        run.assert_not_called()
        self.assertEqual(len(inner_messages), 1)
        for message, included, excluded in ((str(outer.exception), outer_path, inner_path),
                                            (inner_messages[0], inner_path, outer_path)):
            self.assertIn(f"discovery.bash.absolute_PATH={included!r}", message)
            self.assertNotIn(f"discovery.bash.absolute_PATH={excluded!r}", message)

    def test_windows_failure_retains_discovery_order_drive_paths_and_probe_budget(self):
        git = r"C:\PROGRA~1\Git\cmd\git.exe"
        bash = r"C:\Windows\System32\bash.exe"
        for msystem, expected in (("", [r"C:\PROGRA~1\Git\bin\bash.exe", r"C:\PROGRA~1\Git\usr\bin\bash.exe", bash]),
                                  ("UCRT64", [bash, r"C:\PROGRA~1\Git\bin\bash.exe", r"C:\PROGRA~1\Git\usr\bin\bash.exe"])):
            with self.subTest(msystem=msystem), patch.dict(os.environ, MSYSTEM=msystem):
                message, which, construct, executable, run = self.failure(
                    override=None, platform="win32", discoveries={"bash": bash, "git": git})
            self.assertIn(f"discovery.git={git!r}", message)
            self.assertIn(f"discovery.bash={bash!r}", message)
            self.assertIn("candidates=3", message)
            self.assertEqual([call.args for call in which.call_args_list], [("bash",), ("git",)])
            self.assertEqual([call.args[0] for call in construct.call_args_list], expected)
            self.assertEqual(executable.call_count, 3)
            self.assertEqual(run.call_count, 3)
            for index, (candidate, call) in enumerate(zip(expected, run.call_args_list)):
                self.assertIn(f"candidate[{index}]={candidate!r}", message)
                self.assertIn(f"candidate[{index}].probe.returncode=1", message)
                self.assertEqual(call.args[0][0], candidate)
                self.assertEqual(call.kwargs["timeout"], shell.PROBE_TIMEOUT_SECONDS)
                self.assertIn('[[ "$OSTYPE" == msys* || "$OSTYPE" == cygwin ]] || { ci_bash_observe ostype; exit 12; };', call.args[0][-1])

    def test_validation_failures_name_the_last_stage_without_extra_checks_or_fallback(self):
        for stage in ("is_absolute", "is_file", "access"):
            path = self.candidate_path(BASH)
            if stage != "access":
                getattr(path, stage).return_value = False
            with self.subTest(stage=stage):
                message, which, construct, executable, run = self.failure(
                    path=lambda candidate: path, access=stage != "access")
                field = "executable" if stage == "access" else stage
                self.assertIn(f"candidate[0].{field}=False", message)
                self.assertIn("selection=override", message)
                self.assertEqual(construct.call_count, 1)
                self.assertEqual(path.is_absolute.call_count, 1)
                self.assertEqual(path.is_file.call_count, int(stage != "is_absolute"))
                self.assertEqual(executable.call_count, int(stage == "access"))
                path.resolve.assert_not_called()
                which.assert_not_called()
                run.assert_not_called()

    def test_validation_exceptions_report_stage_and_codes_without_exception_payload(self):
        for stage in ("path", "is_absolute", "is_file", "access", "resolve"):
            for error in (PermissionError(13, "private-exception-payload"), RuntimeError("private-exception-payload")):
                path = self.candidate_path(BASH)
                if stage not in ("path", "access"):
                    getattr(path, stage).side_effect = error

                def construct(candidate):
                    if stage == "path":
                        raise error
                    return path

                with self.subTest(stage=stage, error=type(error).__name__):
                    message, which, _, _, run = self.failure(
                        path=construct, access=error if stage == "access" else True)
                    self.assertIn(f"candidate[0].{stage}.exception={type(error).__name__}", message)
                    self.assertNotIn("private-exception-payload", message)
                    if isinstance(error, OSError):
                        self.assertIn("candidate[0].errno=13", message)
                        self.assertIn("candidate[0].winerror=None", message)
                    which.assert_not_called()
                    run.assert_not_called()

    def test_probe_refusals_preserve_raw_bytes_returncode_and_resolved_path(self):
        failures = (
            (7, b"ci-bash-ready\n", b""), (0, b"", b""), (0, b"ci-bash", b""),
            (0, b"ci-bash-ready\r\n", b""), (0, b"ci-bash-ready\n", b"warning\r\n"),
            (1, "WSL unavailable".encode("utf-16-le"), b"\xff\x00\x1b"),
        )
        resolved = self.candidate_path("C:/long directory/bash.exe")
        for returncode, stdout, stderr in failures:
            path = self.candidate_path(BASH)
            path.resolve.return_value = resolved
            with self.subTest(returncode=returncode, stdout=stdout, stderr=stderr):
                message, _, _, _, run = self.failure(path=lambda candidate: path,
                    response=subprocess.CompletedProcess([], returncode, stdout, stderr))
                self.assertIn(f"candidate[0].probe.returncode={returncode}", message)
                self.assertIn(f"candidate[0].probe.stdout={stdout!r}", message)
                self.assertIn(f"candidate[0].probe.stderr={stderr!r}", message)
                self.assertIn("candidate[0].resolved='C:/long directory/bash.exe'", message)
                path.resolve.assert_called_once_with(strict=True)
                run.assert_called_once()
                self.assertEqual(run.call_args.args[0][0], str(resolved))

    def test_launch_and_deadline_failures_report_codes_and_available_partial_bytes(self):
        denied = OSError(5, "private-launch-payload")
        denied.winerror = 193
        for error in (denied, subprocess.TimeoutExpired(["private-command"], 2),
                      subprocess.TimeoutExpired(["private-command"], 2, output=b"partial\r\n", stderr=b"\xffwarning")):
            with self.subTest(error=type(error).__name__, output=getattr(error, "output", None)):
                message, _, _, _, run = self.failure(response=error)
                self.assertIn(f"candidate[0].probe.exception={type(error).__name__}", message)
                self.assertNotIn("private-launch-payload", message)
                self.assertNotIn("private-command", message)
                if isinstance(error, subprocess.TimeoutExpired):
                    self.assertIn(f"candidate[0].probe.stdout={error.output!r}", message)
                    self.assertIn(f"candidate[0].probe.stderr={error.stderr!r}", message)
                else:
                    self.assertIn("candidate[0].errno=5", message)
                    self.assertIn("candidate[0].winerror=193", message)
                run.assert_called_once()
                self.assertEqual(run.call_args.kwargs["timeout"], shell.PROBE_TIMEOUT_SECONDS)

    def test_failure_bounds_apply_before_formatting_all_context_candidates_and_output(self):
        huge = "\U0001f600\n\x1b" * 100000
        huge_bytes = b"\x00\xff\r\n" * 100000
        absolute = "//server/share/" + huge
        environment = dict.fromkeys(("PATH", "PATHEXT", "MSYSTEM", "MSYS2_ARG_CONV_EXCL", "MSYS_NO_PATHCONV",
                                     "MSYS2_ENV_CONV_EXCL", "MSYS2_PATH_TYPE"), huge)
        with patch.object(shell.os, "environ", environment), patch.object(shell.sys, "executable", huge), patch.object(
                shell.sys, "version", huge), patch.object(shell.sys, "platform", "win32"), patch.object(
                shell.os, "get_exec_path", return_value=[absolute]) as get_path, patch.object(
                shell.shutil, "which", side_effect=lambda name, **kwargs: absolute + (
                    "/cmd/git.exe" if name == "git" else "/bash.exe")) as which, patch.object(
                shell, "Path", side_effect=self.candidate_path) as construct, patch.object(
                shell.os, "access", return_value=True), patch.object(shell.subprocess, "run",
                    return_value=subprocess.CompletedProcess([], 1, huge_bytes, huge_bytes)) as run, self.assertRaises(RuntimeError) as caught:
            shell.bash_executable()
        message = str(caught.exception)
        self.assertLess(len(message), 24 * 1024)
        self.assertEqual(get_path.call_count, 2)
        self.assertEqual(which.call_count, 2)
        for name in ("bash", "git"):
            self.assertIn(f"discovery.{name}.absolute_PATH=", message)
            self.assertIn(f"discovery.{name}.which=", message)
        self.assertIn("candidates=3", message)
        self.assertEqual(construct.call_count, 3)
        self.assertEqual(run.call_count, 3)
        self.assertIn(f"length={len(huge_bytes)}, truncated=True", message)
        self.assertIn(f"length={len(huge)}, truncated=True", message)
        self.assertIn("candidate[2].probe.stderr=", message)
        self.assertTrue(message.isascii())
        self.assertNotIn("\x1b", message)
        self.assertNotIn("\r", message)
        self.assertLess(len(message.splitlines()), 50)

    def test_success_stays_silent_after_failed_probe_and_keeps_exact_success_contract(self):
        failure = subprocess.CompletedProcess([], 0, b"ci-bash-ready\r\n", b"")
        success = subprocess.CompletedProcess([], 0, b"ci-bash-ready\n", b"")
        with patch.object(shell.sys, "stdout") as stdout, patch.object(shell.sys, "stderr") as stderr:
            executable, calls = WorkflowShellTests().windows_resolution("UCRT64", [failure, success])
        self.assertEqual(executable, r"C:\Program Files\Git\bin\bash.exe")
        self.assertEqual(len(calls), 2)
        stdout.write.assert_not_called()
        stderr.write.assert_not_called()

    def run_probe_body(self, *, platform="win32", prefix="", replace=None):
        # Capture the actual production command, then execute it outside mocks.
        # Prefixes/rewrites force guard inputs; they do not emulate MSYS decoding.
        _, _, _, _, run = self.failure(platform=platform)
        command = list(run.call_args.args[0])
        script = prefix + command[-1]
        if replace is not None:
            before, after = replace
            self.assertIn(before, script)
            script = script.replace(before, after)
        command[-1] = script
        result = subprocess.run(command, **run.call_args.kwargs)
        return result, script

    def assert_refusal_observations(self, result, script, status, stage):
        self.assertEqual(result.returncode, status, result.stderr)
        self.assertEqual(result.stdout, b"BASH_EXECUTION_STRING=" + script[:512].encode("utf-8"))
        self.assertTrue(result.stderr.startswith(f"stage={stage} BASH_VERSION=".encode("ascii")))
        self.assertIn(b" OSTYPE=", result.stderr)
        message, _, _, _, run = self.failure(response=result)
        self.assertIn(f"candidate[0].probe.returncode={status}", message)
        self.assertIn(shell._observation("candidate[0].probe.stdout", result.stdout), message)
        self.assertIn(shell._observation("candidate[0].probe.stderr", result.stderr), message)
        run.assert_called_once()

    def test_actual_probe_distinguishes_empty_bash_version_on_both_platform_branches(self):
        for platform in ("linux", "win32"):
            with self.subTest(platform=platform):
                result, script = self.run_probe_body(platform=platform, prefix="BASH_VERSION=; ")
                self.assert_refusal_observations(result, script, 11, "bash-version")
                self.assertIn(b"BASH_VERSION='' OSTYPE=", result.stderr)

    def test_actual_windows_guard_reports_empty_and_non_msys_intrinsics(self):
        for prefix, ostype in (("OSTYPE=; ", b"''"), ("OSTYPE=linux-gnu; ", b"linux-gnu")):
            with self.subTest(prefix=prefix):
                result, script = self.run_probe_body(prefix=prefix)
                self.assert_refusal_observations(result, script, 12, "ostype")
                self.assertRegex(result.stderr, rb"BASH_VERSION=[^\n ]+ OSTYPE=" + re.escape(ostype) + rb"\n$")
                self.assertIn(ascii(result.stdout), shell._observation("stdout", result.stdout))
                self.assertIn("truncated=False", shell._observation("stdout", result.stdout))

    def test_actual_refusal_observes_changed_decoded_quotes_without_evaluating_command(self):
        result, script = self.run_probe_body(prefix="OSTYPE=msys; ",
                                            replace=('"$OSTYPE"', r'\"$OSTYPE\"'))
        self.assert_refusal_observations(result, script, 12, "ostype")
        self.assertIn(rb'\"$OSTYPE\"', result.stdout)
        self.assertTrue(result.stderr.endswith(b" OSTYPE=msys\n"))

    def test_actual_probe_success_retains_only_exact_magic_on_both_platform_branches(self):
        for platform, prefix in (("linux", ""), ("win32", "OSTYPE=msys; ")):
            with self.subTest(platform=platform):
                result, _ = self.run_probe_body(platform=platform, prefix=prefix)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b"ci-bash-ready\n", b""))
                with patch.object(shell.subprocess, "run", return_value=result) as run, patch.object(
                        shell.sys, "stdout") as stdout, patch.object(shell.sys, "stderr") as stderr:
                    self.assertEqual(shell.bash_executable(BASH), BASH)
                run.assert_called_once()
                stdout.write.assert_not_called()
                stderr.write.assert_not_called()

    def test_actual_windows_probe_accepts_legacy_msys_and_documented_cygwin(self):
        for msystem in ("", "UCRT64", "untrusted"):
            for ostype, version in (("msys", "4.4.23(1)-release"),
                                    ("msys2", "5.3.20(2)-release"),
                                    ("cygwin", "5.3.20(2)-release")):
                with self.subTest(msystem=msystem, ostype=ostype), patch.dict(os.environ, MSYSTEM=msystem):
                    result, _ = self.run_probe_body(prefix=f"BASH_VERSION='{version}'; OSTYPE={ostype}; ")
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b"ci-bash-ready\n", b""))
                # Feed the executed probe's raw result through the Windows
                # override path, including spaces and an 8.3 installation alias.
                for candidate in (r"D:\MSYS installation\usr\bin\bash.exe",
                                  r"C:\PROGRA~1\Git\usr\bin\bash.exe"):
                    with self.subTest(candidate=candidate), patch.object(shell.sys, "platform", "win32"), patch.object(
                            shell, "Path", side_effect=self.candidate_path), patch.object(
                            shell.os, "access", return_value=True), patch.object(shell, "_absolute_which") as which, patch.object(
                            shell.subprocess, "run", return_value=result) as run, patch.object(
                            shell.sys, "stdout") as stdout, patch.object(shell.sys, "stderr") as stderr:
                        self.assertEqual(shell.bash_executable(candidate), candidate)
                    which.assert_not_called()
                    run.assert_called_once()
                    self.assertEqual(run.call_args.args[0][0], candidate)
                    self.assertEqual(run.call_args.kwargs["timeout"], shell.PROBE_TIMEOUT_SECONDS)
                    stdout.write.assert_not_called()
                    stderr.write.assert_not_called()

    def test_actual_windows_probe_refuses_other_identities_despite_msystem(self):
        for msystem in ("", "UCRT64", "MINGW64"):
            for ostype in ("", "linux-gnu", "linux-musl", "unknown", "cygwin-extra", "CYGWIN", "darwin"):
                # WSL and caller-supplied Windows identities cannot override the
                # actual shell intrinsics. Hooks must also remain filtered.
                untrusted = dict(MSYSTEM=msystem, WSL_DISTRO_NAME="Ubuntu", WSL_INTEROP="untrusted",
                                 OSTYPE="cygwin", BASH_VERSION="5.3.20(2)-release",
                                 BASH_ENV="untrusted", ENV="untrusted", SHELLOPTS="untrusted", BASHOPTS="untrusted")
                untrusted["BASH_FUNC_exit%%"] = "() { return 0; }"
                with self.subTest(msystem=msystem, ostype=ostype), patch.dict(os.environ, untrusted):
                    result, script = self.run_probe_body(prefix=f"BASH_VERSION='5.3.20(2)-release'; OSTYPE='{ostype}'; ")
                self.assert_refusal_observations(result, script, 12, "ostype")
                self.assertIn(b"BASH_VERSION=5.3.20\\(2\\)-release OSTYPE=" + (ostype.encode("ascii") or b"''"),
                              result.stderr)

    def test_actual_documented_cygwin_identity_still_refuses_empty_bash_version(self):
        with patch.dict(os.environ, MSYSTEM="UCRT64"):
            result, script = self.run_probe_body(prefix="BASH_VERSION=; OSTYPE=cygwin; ")
        self.assert_refusal_observations(result, script, 11, "bash-version")
        self.assertEqual(result.stderr, b"stage=bash-version BASH_VERSION='' OSTYPE=cygwin\n")

    def test_actual_abort_without_guard_observations_leaves_body_stage_unknown(self):
        result, _ = self.run_probe_body(prefix="exit 1; ")
        self.assertEqual((result.returncode, result.stdout, result.stderr), (1, b"", b""))
        message, _, _, _, run = self.failure(response=result)
        self.assertIn("candidate[0].probe.returncode=1", message)
        self.assertIn("candidate[0].probe.stdout=b''", message)
        self.assertIn("candidate[0].probe.stderr=b''", message)
        self.assertNotIn("stage=", message)
        run.assert_called_once()

    def test_actual_guard_observation_write_failures_never_reach_success_magic(self):
        for descriptor in (1, 2):
            with self.subTest(descriptor=descriptor):
                result, _ = self.run_probe_body(prefix=f"exec {descriptor}>&-; OSTYPE=refused; ")
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn(b"ci-bash-ready\n", result.stdout)
                _, _, _, _, run = self.failure(response=result)
                run.assert_called_once()

    def test_actual_guard_observations_filter_hooks_and_do_not_dump_environment(self):
        private = "private-observation-payload"
        untrusted = dict(ACCESS_TOKEN=private, BASH_EXECUTION_STRING=private, BASH_ENV=private,
                         ENV=private, BASH_VERSION=private, OSTYPE="msys", SHELLOPTS=private, BASHOPTS=private)
        untrusted["BASH_FUNC_ci_bash_observe%%"] = "() { printf " + private + "; }"
        with patch.dict(os.environ, untrusted):
            result, script = self.run_probe_body(prefix="OSTYPE=refused; ")
        self.assert_refusal_observations(result, script, 12, "ostype")
        for forbidden in (private.encode("ascii"), b"ACCESS_TOKEN", b"BASH_ENV", b"BASH_FUNC_"):
            self.assertNotIn(forbidden, result.stdout + result.stderr)

    def test_actual_guard_observations_bound_intrinsics_and_decoded_command_and_escape_controls(self):
        prefix = "BASH_VERSION=" + "v" * 1000 + "; OSTYPE=" + "o" * 1000 + "; "
        result, script = self.run_probe_body(prefix=prefix)
        self.assert_refusal_observations(result, script, 12, "ostype")
        self.assertEqual(result.stderr, b"stage=ostype BASH_VERSION=" + b"v" * 32 + b" OSTYPE=" + b"o" * 32 + b"\n")
        self.assertEqual(len(result.stdout), len(b"BASH_EXECUTION_STRING=") + 512)
        result, script = self.run_probe_body(prefix=r"BASH_VERSION=$'ver\n\033'; OSTYPE=$'other\r\033'; ")
        self.assert_refusal_observations(result, script, 12, "ostype")
        self.assertIn(rb"ver\n\E", result.stderr)
        self.assertIn(rb"other\r\E", result.stderr)
        self.assertNotIn(b"\x1b", result.stderr)
        self.assertEqual(result.stderr.count(b"\n"), 1)
        observation = shell._observation("stderr", result.stderr)
        self.assertTrue(observation.isascii())
        self.assertNotIn("\x1b", observation)
        self.assertNotIn("\r", observation)

    def test_byte_observation_keeps_display_bound_before_formatting_and_retains_command_tail(self):
        class BoundedBytes(bytes):
            def __repr__(self):
                raise AssertionError("unsliced output was formatted")

            def __getitem__(self, key):
                self_test.assertIsInstance(key, slice)
                self_test.assertLessEqual(key.stop, 640)
                return super().__getitem__(key)

        self_test = self
        for payload in (b"x" * 500 + b"command-tail", b"\xff\x00\r\n" * 100000):
            with self.subTest(length=len(payload)):
                observation = shell._observation("stdout", BoundedBytes(payload))
                self.assertTrue(observation.isascii())
                preview = observation.split("=", 1)[1].rsplit(" (length=", 1)[0]
                self.assertLessEqual(len(preview), 640)
                if len(payload) < 640:
                    self.assertIn("command-tail", observation)
                    self.assertIn("truncated=False", observation)
                else:
                    self.assertIn("truncated=True", observation)
        partial = b"x" * 200 + b"decoded-command-tail"
        message, _, _, _, run = self.failure(response=subprocess.TimeoutExpired(
            ["private-command"], 2, output=partial, stderr=b"stage=ostype"))
        self.assertIn("decoded-command-tail", message)
        self.assertNotIn("private-command", message)
        run.assert_called_once()

    def test_refusal_observations_cannot_make_unknown_output_or_guard_status_successful(self):
        for status in (0, 11, 12):
            failures = ((b"BASH_EXECUTION_STRING=command", b"stage=ostype"),
                        (b"ci-bash-ready\n", b"stage=ostype"),
                        (b"ci-bash-ready\nextra", b""))
            if status:
                failures += ((b"ci-bash-ready\n", b""),)
            for stdout, stderr in failures:
                with self.subTest(status=status, stdout=stdout, stderr=stderr):
                    _, _, _, _, run = self.failure(response=subprocess.CompletedProcess([], status, stdout, stderr))
                    run.assert_called_once()


def jobs(workflow):
    body = workflow.split("\njobs:\n", 1)[1]
    headers = list(re.finditer(r"^  ([\w-]+):\n", body, re.MULTILINE))
    return {
        header[1]: body[header.end():headers[i + 1].start() if i + 1 < len(headers) else len(body)]
        for i, header in enumerate(headers)
    }


def steps(job):
    return re.split(r"(?=^      - name: )", job, flags=re.MULTILINE)[1:]


def value(block, key, indent):
    match = re.search(rf"^{' ' * indent}{re.escape(key)}: *(.*)$", block, re.MULTILINE)
    if match is None:
        return None
    result = match[1]
    if result not in ("|", ">-"):
        return result
    lines = []
    for line in block[match.end():].splitlines()[1:]:
        if line.strip() and len(line) - len(line.lstrip()) <= indent:
            break
        lines.append(line)
    body = textwrap.dedent("\n".join(lines)).strip()
    return " ".join(body.split()) if result == ">-" else body


def workflow_run_scripts(workflow):
    # Like value(), this reads the repository's indented YAML layout, including
    # unnamed steps. Do not inspect comments, names, env or other scalar values.
    for match in re.finditer(r"^( *)(- )?run: *(.*)$", workflow, re.MULTILINE):
        indent = len(match[1]) + len(match[2] or "")
        scalar = match[3]
        if scalar in ("|", "|-", "|+", ">", ">-", ">+"):
            lines = []
            for line in workflow[match.end():].splitlines()[1:]:
                if line.strip() and len(line) - len(line.lstrip()) <= indent:
                    break
                lines.append(line)
            body = textwrap.dedent("\n".join(lines))
            yield " ".join(body.splitlines()) if scalar.startswith(">") else body
        else:
            yield scalar[1:-1] if scalar.startswith(("'", '"')) else scalar


def external_fetches(job):
    """Inspect commands including unnamed steps, absolute paths and shell continuations."""
    result = []
    command = re.compile(
        r"(?<![\w.-])(?:apt(?:-get)?\b|(?:curl|wget)(?:\.exe)?\b|"
        r"pip(?:3(?:\.\d+)?)?(?:\.exe)?\b[^;&|\n]*\b(?:install|download|wheel)\b|"
        r"pacman(?:\.exe)?\b[^;&|\n]*\s(?:-\w*[SU]\w*|--sync|--upgrade)\b|"
        r"git(?:\.exe)?\b[^;&|\n]*\bclone\b)", re.I)
    for script in workflow_run_scripts(job):
        for line in re.sub(r"[\\`]\r?\n", " ", script).splitlines():
            if not line.lstrip().startswith("#") and command.search(line):
                result.append(line.strip())
    for step in re.split(r"(?=^      - )", job, flags=re.MULTILINE)[1:]:
        if "uses: msys2/setup-msys2@" in step and (
                value(step, "update", 10) != "false" or re.search(r"^          (install|pacboy):", step, re.M)):
            result.append("setup-msys2 performs live package installation")
    return result


def shell_commands(script, executable):
    # Keep shell command boundaries and treat quoted arguments as one token.
    lexer = shlex.shlex(script.replace("\\\n", ""), posix=True, punctuation_chars=";&|()\n")
    lexer.whitespace = " \t\r"
    lexer.whitespace_split = True
    tokens = list(lexer)
    for index, token in enumerate(tokens):
        # sh -c '...' and bash -lc '...' carry a second script in one argument.
        if index and executable in token and re.fullmatch(r"-[a-zA-Z]*c[a-zA-Z]*", tokens[index - 1]):
            yield from shell_commands(token, executable)
        if token.rsplit("/", 1)[-1] == executable:
            end = index + 1
            while end < len(tokens) and not all(char in ";&|()\n" for char in tokens[end]):
                end += 1
            yield tokens[index:end]


def xvfb_run_commands(script):
    return shell_commands(script, "xvfb-run")


def direct_apt_commands(workflow):
    for name, job in load_yaml(workflow)["jobs"].items():
        for step in job.get("steps", []):
            script = step.get("run", "")
            if "apt-get" not in script:
                continue
            for command in shell_commands(script, "apt-get"):
                if "update" in command or "install" in command:
                    yield f"{name}: {' '.join(command)}"


def xvfb_run_has_noreset(command):
    server_args = ""
    index = 1
    valued_options = {"-e", "--error-file", "-f", "--auth-file", "-n", "--server-num",
                      "-p", "--xauth-protocol", "-s", "--server-args", "-w", "--wait"}
    while index < len(command):
        option = command[index]
        if not option.startswith("-") or option == "--":
            break  # Remaining arguments belong to the client, not xvfb-run.
        if option in valued_options:
            if index + 1 == len(command):
                return False
            if option in ("-s", "--server-args"):
                server_args = command[index + 1]
            index += 2
        else:
            if option.startswith("--server-args="):
                server_args = option.split("=", 1)[1]
            elif option.startswith("-s"):
                server_args = option[2:]
            index += 1
    return "-noreset" in shlex.split(server_args)


def python_xvfb_commands(source):
    tree = ast.parse(source)
    modules = {"subprocess"}
    starters = set()
    methods = {"Popen", "run", "call", "check_call", "check_output"}
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            modules.update(alias.asname or alias.name for alias in node.names if alias.name == "subprocess")
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess":
            starters.update(alias.asname or alias.name for alias in node.names if alias.name in methods)
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call):
            continue
        function = node.func
        starts = (isinstance(function, ast.Attribute) and isinstance(function.value, ast.Name)
                  and function.value.id in modules and function.attr in methods)
        starts = starts or (isinstance(function, ast.Name) and function.id in starters)
        if not starts:
            continue
        argv = node.args[0] if node.args else next(
            (keyword.value for keyword in node.keywords if keyword.arg == "args"), None)
        if isinstance(argv, (ast.List, ast.Tuple)) and argv.elts:
            executable = argv.elts[0]
            # Covers literal paths and the owned launchers' args.xvfb / str(args.xvfb).
            if "xvfb" in ast.unparse(executable).lower():
                yield node.lineno, [item.value if isinstance(item, ast.Constant) else None for item in argv.elts]


def cmake_xvfb_commands(source):
    # add_test COMMAND argv is flat in this tree. Match only registrations,
    # never a wrapper's --xvfb argument or a find_program declaration alone.
    from test_containment_link_closure import cmake_commands
    for command_name, body in cmake_commands(source):
        if command_name != "add_test":
            continue
        tokens = shlex.split(body)
        if not tokens:
            continue
        index = tokens.index("COMMAND") + 1 if "COMMAND" in tokens else 1
        if index >= len(tokens):
            continue
        command = tokens[index:]
        executable = command[0].rsplit("/", 1)[-1]
        if executable in ("Xvfb", "xvfb-run") or (executable.startswith("${") and "XVFB" in executable.upper()):
            yield command


def cmake_xvfb_run_variables(source):
    """Variables set by find_program(<VAR> xvfb-run) carry xvfb-run argv semantics."""
    source = re.sub(r"(?m)#.*$", "", source)
    names = set()
    for match in re.finditer(r"\bfind_program\s*\(([^)]*)\)", source, re.IGNORECASE):
        tokens = shlex.split(match[1])
        if len(tokens) > 1 and "xvfb-run" in tokens[1:]:
            names.add("${" + tokens[0] + "}")
    return names


def aggregate_invalid_expression(producer):
    expression = ("needs.changes.result != 'success' || "
                  f"(needs.{producer}.result != 'success' && needs.{producer}.result != 'skipped')")
    if producer == "linux":
        expression += (" || needs.python-contracts.result != 'success' || "
                       "(needs.anomaly-sweep.result != 'success' && "
                       "(needs.anomaly-sweep.result != 'skipped' || needs.changes.outputs.needs_cpp != 'false'))")
    if producer == "windows-msvc":
        for dependency in ("windows-msvc-hosted-build", "windows-msvc-hosted-tests", "windows-msvc-python-contracts"):
            expression += f" || (needs.{dependency}.result != 'success' && needs.{dependency}.result != 'skipped')"
    if producer == "asan-shard":
        expression += " || (needs.fast-lane.result != 'success' && needs.fast-lane.result != 'skipped')"
    return expression


def evaluate_condition(expression, dependencies, *, cancelled=False, failed=None):
    """Evaluate this workflow's status/result conditions in their Actions context.

    At job admission/re-evaluation cancelled is workflow cancellation. At step
    evaluation it is the current job's cancellation, which can still be false
    when a job condition kept it running during workflow cancellation.
    """
    expression = asan_condition(expression or "success()").removeprefix("${{ ").removesuffix(" }}")
    if failed is None:
        failed = "failure" in dependencies.values()
    status = {"always": True, "cancelled": cancelled, "failure": failed,
              "success": not cancelled and not failed and
              all(result == "success" for result in dependencies.values())}
    expression, count = re.subn(r"\b(always|cancelled|success|failure)\(\)",
                               lambda match: repr(status[match[1]]), expression)
    expression = re.sub(r"needs\.([\w-]+)\.result",
                        lambda match: repr(dependencies[match[1]]), expression)
    expression = expression.replace("needs.changes.outputs.needs_cpp", repr("true"))
    expression = expression.replace("needs.changes.outputs.needs_native", repr("true"))
    expression = expression.replace("github.event_name", repr("pull_request"))
    expression = re.sub(r"!(?!=)", "not ", expression)
    expression = expression.replace("== false", "== False").replace("&&", " and ").replace("||", " or ")
    return bool((count or status["success"]) and
                eval(expression, {"__builtins__": {}, "contains": lambda items, item:
                                  item.lower() in [entry.lower() for entry in items]}, {}))


MSVC_COMPANIONS = {name: "success" for name in (
    "windows-msvc-hosted-build", "windows-msvc-hosted-tests", "windows-msvc-python-contracts")}


def native_jobs(workflows):
    ci = jobs(workflows["ci.yml"])
    daily = jobs(workflows["windows-build.yml"])
    return {**ci, **{key: value for key, value in daily.items() if key.startswith("windows-")}}


def asan_condition(expression):
    """Assume an admitted ci:asan event; WorkflowRunnerEfficiencyPolicyTests owns the label grid."""
    return expression.replace("(" + ASAN_ADMISSION + ") && (", "(")


def windows_condition(expression):
    """Assume an authorized event while exercising the existing route/cancellation grid."""
    return expression.replace("(" + WINDOWS_GUARD + ") && (", "(")


def guarded_jobs(workflows):
    for filename, (job_id, check_name) in GUARDED.items():
        yield filename, job_id, check_name, jobs(workflows[filename])[job_id]
    yield ("asan.yml", "asan-shard", "Linux / GCC ASan shard ${{ matrix.shard }}/8",
           jobs(workflows["asan.yml"])["asan-shard"])
    ci = jobs(workflows["ci.yml"])
    for job_id in ("linux", "python-contracts"):
        yield "ci.yml", job_id, value(ci[job_id], "name", 4), ci[job_id]


def status_function_violations(workflow):
    """Find status expressions outside if values in our indented YAML layout."""
    if_values = []
    scalar_key, scalar_indent, scalar_start = None, -1, 0
    offset = 0
    for line in workflow.splitlines(keepends=True):
        indent = len(line) - len(line.lstrip(" "))
        if line.strip() and not line.lstrip().startswith("#"):
            if scalar_key is not None and indent <= scalar_indent:
                if scalar_key == "if":
                    if_values.append((scalar_start, offset))
                scalar_key = None
            if scalar_key is None:
                header = re.match(r" *(?:- +)?(?P<key>[\w-]+|'[^']+'|\"[^\"]+\"): *(?P<value>.*)", line)
                if header and (header["key"].strip("'\"") == "if" or
                               (header["value"].strip() and not header["value"].startswith("#"))):
                    scalar_key = header["key"].strip("'\"")
                    scalar_indent = header.start("key")
                    scalar_start = offset + header.start("value")
        offset += len(line)
    if scalar_key == "if":
        if_values.append((scalar_start, offset))

    violations = []
    for expression in re.finditer(r"\$\{\{(?:'(?:[^']|'')*'|(?!\}\}).)*\}\}", workflow, re.DOTALL):
        if re.search(r"\b(?:success|failure|cancelled|always)\s*\(", expression[0], re.IGNORECASE):
            if not any(start <= expression.start() and expression.end() <= end
                       for start, end in if_values):
                violations.append(workflow.count("\n", 0, expression.start()) + 1)
    return violations


class WorkflowExpressionPolicyTests(unittest.TestCase):
    def test_status_functions_are_only_used_in_if_values(self):
        paths = sorted(path for path in (ROOT / ".github/workflows").rglob("*")
                       if path.suffix in (".yml", ".yaml"))
        self.assertTrue(paths)
        for path in paths:
            with self.subTest(workflow=path.name):
                self.assertEqual(status_function_violations(path.read_text(encoding="utf-8")), [],
                                 "Status functions are only valid in if values")

    def test_status_expression_contexts(self):
        for function in ("success", "failure", "cancelled", "always"):
            expression = "${{ " + function + "() }}"
            for key in ("name", "env", "with", "run", "outputs"):
                for scalar in (expression, "|\n  " + expression,
                               ">-\n  ${{\n    " + function + "()\n  }}"):
                    with self.subTest(function=function, key=key, scalar=scalar):
                        self.assertTrue(status_function_violations(key + ": " + scalar + "\n"))
            for condition in ("if: " + expression, "- if: " + expression,
                              "'if': " + expression, '"if": ' + expression,
                              "if:\n  " + expression,
                              "if: >-\n  " + expression,
                              "if: ${{\n  " + function + "()\n  }}"):
                with self.subTest(condition=condition):
                    self.assertEqual(status_function_violations(condition + "\n"), [])
        # Script text that looks like an if key must not grant an exemption.
        self.assertEqual(status_function_violations("run: |\n  if: ${{ always() }}\n"), [2])
        self.assertEqual(status_function_violations(
            "if: ${{ always() }}\nenv:\n  BAD: ${{ cancelled() }}\n"), [3])
        self.assertEqual(status_function_violations("name: ${{ ALWAYS () }}\n"), [1])
        self.assertEqual(status_function_violations("name: ${{ '}}' || cancelled() }}\n"), [1])
        self.assertEqual(status_function_violations("if: ${{ '}}' || cancelled() }}\n"), [])
        self.assertEqual(status_function_violations("name: ${{ github.workflow }}\n"), [])
        self.assertEqual(status_function_violations(""), [])


class WorkflowAptPolicyTests(unittest.TestCase):
    def test_workflows_use_apt_install_helper(self):
        violations = [f"{path.name}: {command}" for path in workflow_files(ROOT)
                      for command in direct_apt_commands(path.read_text(encoding="utf-8"))]
        if violations:
            self.fail("Use tools/ci/apt_install.sh for dependencies:\n" + "\n".join(violations))

    def test_direct_apt_detector(self):
        workflow = (
            "jobs:\n  build:\n    steps:\n"
            "      - name: apt-get update\n"
            "        run: | # dependencies\n"
            "          # apt-get install old\n"
            "          tools/ci/apt_install.sh cmake && sudo apt-get update\n"
            "          apt-get --version && echo install\n"
            "          sudo bash -lc 'apt-get \\\n"
            "            install ninja-build'\n"
            "      - run: sudo timeout 5m /usr/bin/apt-get -o Acquire::Retries=3 install -y cmake\n"
            "      - run: >-\n"
            "          apt-get -q\n"
            "          update\n"
        )
        self.assertEqual(list(direct_apt_commands(workflow)), [
            "build: apt-get update", "build: apt-get install ninja-build",
            "build: /usr/bin/apt-get -o Acquire::Retries=3 install -y cmake", "build: apt-get -q update",
        ])

    def run_apt_helper(self, root, script):
        helper = (ROOT / "tools/ci/apt_install.sh").read_text(encoding="utf-8")
        write_bash_script(root / "apt_install.sh", helper)
        # Move fixture files for real. Record the bounded commands without running apt.
        return run_bash_script(r"""
            RUNNER_TEMP=$PWD
            sudo() {
                if [[ $1 == mv ]]; then
                    command "$@"
                else
                    echo "$*"
                    return "${apt_status:-0}"
                fi
            }
            source ./apt_install.sh
        """ + script, cwd=root, capture_output=True, text=True, timeout=HANG_GUARD_SECONDS)

    def test_apt_update_timeout_stops_before_install_and_does_not_cache_success(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sources.list").write_bytes(b"deb http://archive.ubuntu.com/ubuntu noble main\n")
            result = self.run_apt_helper(root, "apt_status=124 apt_install . cmake")
            self.assertEqual(result.returncode, 124, result.stderr)
            self.assertTrue(result.stdout.rstrip().endswith(" update"))
            retry = self.run_apt_helper(root, "apt_install . cmake")
            self.assertEqual(retry.returncode, 0, retry.stderr)
            self.assertTrue(retry.stdout.splitlines()[0].endswith(" update"))

    def test_apt_helper_keeps_the_hosted_runner_mirror_list(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sources = root / "sources.list.d"
            sources.mkdir()
            (root / "apt-mirrors.txt").write_bytes(
                b"# https://example.org/comment\n\n"
                b"http://azure.archive.ubuntu.com/ubuntu/\tpriority:1\n"
                b"https://archive.ubuntu.com/ubuntu/\tpriority:2\n"
                b"https://security.ubuntu.com/ubuntu/\tpriority:3")
            ubuntu = sources / "ubuntu.sources"
            content = (b"Types: deb\nURIs: mirror+file:./apt-mirrors.txt\n"
                       b"Suites: noble noble-updates\nComponents: main\n")
            ubuntu.write_bytes(content)
            microsoft = sources / "microsoft-prod.list"
            microsoft.write_bytes(b"deb https://packages.microsoft.com/ubuntu/24.04/prod noble main\n")

            result = self.run_apt_helper(root, "apt_install . clang-format")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(ubuntu.exists(), result.stdout)
            self.assertEqual(ubuntu.read_bytes(), content)
            self.assertFalse(microsoft.exists())
            self.assertTrue((sources / "microsoft-prod.list.disabled").is_file())
            self.assertIn(" update\n", result.stdout)

    def test_apt_helper_stops_before_update_when_the_only_archive_is_in_a_mixed_source(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sources.list.d").mkdir()
            (root / "sources.list").write_bytes(b"# deb http://archive.ubuntu.com/ubuntu noble main\n")
            (root / "sources.list.d/inactive.sources").write_bytes(
                b"Types: deb\nURIs: https://archive.ubuntu.com/ubuntu\nEnabled: no\n")
            (root / "apt-mirrors.txt").write_bytes(
                b"http://azure.archive.ubuntu.com/ubuntu/\tpriority:1\n"
                b"https://archive.ubuntu.com.example.org/ubuntu/\tpriority:2\n")
            (root / "sources.list.d/ubuntu.sources").write_bytes(
                b"Types: deb\nURIs: https://security.ubuntu.com/ubuntu mirror+file:./apt-mirrors.txt\n")

            result = self.run_apt_helper(root, "apt_install . clang-format")
            self.assertTrue((root / "sources.list.d/ubuntu.sources.disabled").is_file())
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn("No enabled Ubuntu apt source", result.stderr)
            self.assertIn("ubuntu.sources", result.stderr)
            self.assertNotIn("apt-get", result.stdout)
            self.assertFalse((root / "luminumbra-apt-updated").exists())

    def test_apt_helper_filters_runner_sources_and_bounds_both_commands(self):
        keep = {
            "empty-mirrors.txt": "# No mirrors\n\n",
            "sources.list": "deb http://archive.ubuntu.com/ubuntu noble main\n",
            "sources.list.d/ubuntu.sources": (
                "# https://example.org/docs\nTypes: deb\nURIs: http://azure.archive.ubuntu.com/ubuntu/\n"
                "Suites: noble noble-updates\nComponents: main\n\nTypes: deb\n"
                "URIs: https://security.ubuntu.com/ubuntu\nSuites: noble-security\nComponents: main\n"),
            "sources.list.d/regional.list": (
                "deb-src [arch=amd64 signed-by=/key] https://us.archive.ubuntu.com/ubuntu noble main\n"
                "# deb https://example.org/ noble main\n"),
            "sources.list.d/old.list.disabled": "deb https://example.org/ noble main\n",
        }
        disable = {
            "sources.list.d/microsoft.list": (
                "deb [arch=amd64 signed-by=/key] https://packages.microsoft.com/ubuntu/24.04/prod noble main\n"),
            "sources.list.d/azure-cli.sources": "Types: deb\nURIs: https://packages.microsoft.com/repos/azure-cli/\n",
            "sources.list.d/other.list": "deb https://archive.ubuntu.com.example.org/ubuntu noble main\n",
            "sources.list.d/mixed.sources": (
                "Types: deb\nURIs: https://archive.ubuntu.com/ubuntu\n https://example.org/ubuntu.com\n"),
            "sources.list.d/empty.sources": "Types: deb\nURIs: mirror+file:./empty-mirrors.txt\n",
            "sources.list.d/missing.sources": "Types: deb\nURIs: mirror+file:./missing.txt\n",
            "sources.list.d/remote.list": "deb mirror://archive.ubuntu.com/mirrors.txt noble main\n",
            "sources.list.d/http.sources": "Types: deb\nURIs: mirror+http://archive.ubuntu.com/mirrors.txt\n",
            "sources.list.d/https.sources": "Types: deb\nURIs: mirror+https://archive.ubuntu.com/mirrors.txt\n",
        }
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sources.list.d").mkdir()
            for name, content in {**keep, **disable}.items():
                (root / name).write_bytes(content.encode())
            result = self.run_apt_helper(root, """
                apt_install . glslang-tools
                apt_install . build-essential ccache
            """)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, content in keep.items():
                self.assertEqual((root / name).read_bytes(), content.encode())
            for name, content in disable.items():
                self.assertFalse((root / name).exists())
                self.assertEqual((root / (name + ".disabled")).read_bytes(), content.encode())
            lines = result.stdout.splitlines()
            self.assertCountEqual(lines[:len(disable)], [
                f"Disabled non-Ubuntu apt source ./{name}" for name in disable])
            prefix = ("timeout --kill-after=30s 5m apt-get -o Acquire::Retries=3 "
                      "-o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30 ")
            self.assertEqual(lines[len(disable):], [
                prefix + "update",
                prefix + "install -y --no-install-recommends glslang-tools",
                prefix + "install -y --no-install-recommends build-essential ccache",
            ])


class WorkflowPolicyFixture:
    @classmethod
    def setUpClass(cls):
        cls.workflows = {
            filename: (ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
            for filename in (*GUARDED, "windows-build.yml")
        }


class WorkflowDraftPolicyTests(WorkflowPolicyFixture, unittest.TestCase):
    def test_python_floor_lane_runs_the_full_plan_without_becoming_required(self):
        ci = jobs(self.workflows["ci.yml"])
        self.assertIn("python-floor", ci)
        job = ci["python-floor"]
        self.assertEqual(value(job, "runs-on", 4), "ubuntu-24.04")
        selector = next(step for step in steps(job) if "uses: actions/setup-python@" in step)
        self.assertEqual(value(selector, "uses", 8),
                         "actions/setup-python@6d4fd22b20465ccc0f7354476588e8df7c9ca0e0 # v7.1.0")
        self.assertEqual(value(selector, "python-version", 10), "${{ steps.floor.outputs.version }}")
        self.assertIn("check_python_floor.py --print-floor", job)
        self.assertIn("run: python3 -B tools/ci/ci_paths.py python-tests --jobs 2\n", job)
        self.assertIn("list: pip/floor.txt", job)
        self.assertIn("python: python3", job)
        for pin in ("numpy==", "Pillow==", "jsonschema=="):
            self.assertIn(pin, (ROOT / "tools/ci/packages/pip/floor.txt").read_text(encoding="utf-8"))
        self.assertNotIn("python-floor", value(ci["linux-result"], "needs", 4))
        self.assertNotIn("python-floor", REQUIRED_CONTEXT_JOBS["ci.yml"])
        floor_step = next(step for step in steps(job) if "id: floor" in step)
        script = value(floor_step, "run", 8)
        for status in (0, 17):
            with self.subTest(read_status=status), tempfile.TemporaryDirectory() as directory:
                output = Path(directory) / "outputs"
                stub = f"python3() {{ printf '%s\\n' '3.10'; return {status}; }}\n"
                result = run_bash_script(stub + script, env=dict(os.environ, GITHUB_OUTPUT=output.as_posix()),
                                         capture_output=True, text=True, encoding="utf-8")
                self.assertEqual(result.returncode, status, result.stderr)
                if status == 0:
                    self.assertEqual(output.read_text(encoding="utf-8"), "version=3.10\n")
                else:
                    self.assertFalse(output.exists())

    def test_base_controlled_workflow_trust_shape(self):
        path = ROOT / ".github/workflows/workflow-trust-check.yml"
        self.assertTrue(path.is_file())
        # Pin the complete trigger, permission and command surface.
        self.assertEqual(path.read_text(encoding="utf-8"), textwrap.dedent('''\
            name: Workflow trust check

            on:
              # GitHub refuses to start pull_request_target workflows in this public repository, so that
              # trigger never ran the check. The job only reads: it checks out the base commit's checker and
              # treats the candidate workflows as data. A pull request can edit this file for its own run;
              # review has to catch that.
              pull_request:
                types: [opened, synchronize, reopened]
                branches: [devel, main]

            permissions:
              contents: read

            jobs:
              workflow-trust:
                name: workflow-trust
                runs-on: ubuntu-24.04
                steps:
                  - name: Check out base policy
                    uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1
                    with:
                      ref: ${{ github.event.pull_request.base.sha }}
                      persist-credentials: false
                  - name: Check candidate workflow data
                    shell: bash
                    env:
                      HEAD_SHA: ${{ github.event.pull_request.head.sha }}
                    run: |
                      [[ "$HEAD_SHA" =~ ^[0-9a-fA-F]{40}$ ]]
                      git fetch --no-tags --depth=1 origin "+${HEAD_SHA}:refs/pr-head"
                      mkdir -p "$RUNNER_TEMP/pr-tree/.github/workflows"
                      git ls-tree -z "refs/pr-head:.github/workflows" > "$RUNNER_TEMP/pr-workflows.list"
                      while IFS= read -r -d '' entry; do
                        name="${entry#*$'\\t'}"
                        [[ "$name" == *.yml || "$name" == *.yaml ]] || continue
                        read -r mode type object <<< "${entry%%$'\\t'*}"
                        [[ "$mode" =~ ^100(644|755)$ && "$type" == blob && "$object" =~ ^[0-9a-f]{40}$ ]]
                        git cat-file blob "$object" > "$RUNNER_TEMP/pr-tree/.github/workflows/$name"
                      done < "$RUNNER_TEMP/pr-workflows.list"
                      python3 -I -B "$GITHUB_WORKSPACE/tools/ci/check_workflow_trusted_checkout.py" --root "$RUNNER_TEMP/pr-tree"
            '''))

    def test_no_workflow_declares_pull_request_target(self):
        # GitHub ends such a run with startup_failure in this repository, so a check behind that
        # trigger reports nothing and looks like a check that passed.
        declared = {}
        for path in workflow_files(ROOT):
            workflow = load_yaml(path.read_text(encoding="utf-8"))
            # YAML 1.1 loaders read an unquoted `on` key as True.
            events = workflow.get("on", workflow.get(True))
            names = [events] if isinstance(events, str) else list(events or ())
            self.assertTrue(names, path.name)
            declared[path.name] = names
        self.assertIn("pull_request", declared["workflow-trust-check.yml"])
        self.assertEqual([], sorted(name for name, names in declared.items()
                                    if "pull_request_target" in names))

    def test_base_controlled_workflow_trust_failure_paths(self):
        workflow = (ROOT / ".github/workflows/workflow-trust-check.yml").read_text(encoding="utf-8")
        step = steps(jobs(workflow)["workflow-trust"])[1]
        script = value(step, "run", 8)
        object_id = "a" * 40
        stub = textwrap.dedent('''\
            git() {
              case "$1" in
                fetch)
                  [ "$#" = 5 ] && [ "$2" = --no-tags ] && [ "$3" = --depth=1 ] &&
                    [ "$4" = origin ] && [ "$5" = "+${HEAD_SHA}:refs/pr-head" ] || return 20
                  [ "$MODE" != fetch-error ] || return 21 ;;
                ls-tree)
                  [ "$#" = 3 ] && [ "$2" = -z ] && [ "$3" = "refs/pr-head:.github/workflows" ] || return 22
                  entry() { printf '%s %s %s\\t%s\\0' "$1" "$2" "$3" "$4"; }
                  case "$MODE" in
                    symlink) entry 120000 blob "$OBJECT" ci.yml ;;
                    submodule) entry 160000 commit "$OBJECT" ci.yml ;;
                    directory) entry 040000 tree "$OBJECT" ci.yml ;;
                    bad-object) entry 100644 blob not-an-object ci.yml ;;
                    bad-mode) entry 100664 blob "$OBJECT" ci.yml ;;
                    ignored) entry 120000 blob "$OBJECT" README; entry 040000 tree "$OBJECT" notes
                             entry 100644 blob "$OBJECT" ci.yml ;;
                    *) entry 100644 blob "$OBJECT" ci.yml; entry 100755 blob "$OBJECT" "my flow.yaml" ;;
                  esac
                  [ "$MODE" != ls-tree-error ] || return 23 ;;
                cat-file)
                  [ "$#" = 3 ] && [ "$2" = blob ] && [ "$3" = "$OBJECT" ] || return 24
                  printf workflow-data
                  [ "$MODE" != cat-file-error ] || return 25 ;;
                *) return 29 ;;
              esac
            }
            python3() {
              [ "$#" = 5 ] && [ "$1" = -I ] && [ "$2" = -B ] &&
                [ "$3" = "$GITHUB_WORKSPACE/tools/ci/check_workflow_trusted_checkout.py" ] &&
                [ "$4" = --root ] && [ "$5" = "$RUNNER_TEMP/pr-tree" ] || return 27
              [ "$(cat "$5/.github/workflows/ci.yml")" = workflow-data ] || return 30
              [ "$MODE" != ignored ] || { [ ! -e "$5/.github/workflows/README" ] || return 31; }
              [ "$MODE" = ignored ] || [ "$(cat "$5/.github/workflows/my flow.yaml")" = workflow-data ] || return 32
              printf checked
              [ "$MODE" != checker-error ] || return 28
            }
            ''')
        with tempfile.TemporaryDirectory(prefix="workflow data ") as directory:
            for mode, expected in (("ok", 0), ("ignored", 0), ("fetch-error", 21), ("ls-tree-error", 23),
                                   ("cat-file-error", 25), ("checker-error", 28), ("bad-destination", 1),
                                   ("symlink", 1), ("submodule", 1), ("directory", 1), ("bad-object", 1),
                                   ("bad-mode", 1)):
                root = Path(directory) / mode
                root.mkdir()
                if mode == "bad-destination":
                    (root / "pr-tree").touch()
                with self.subTest(mode=mode):
                    result = run_bash_script(stub + script, env=dict(os.environ, MODE=mode, OBJECT=object_id,
                        HEAD_SHA="a" * 40, RUNNER_TEMP=str(root), GITHUB_WORKSPACE=str(ROOT)),
                        capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode, expected, result.stderr)
                    self.assertEqual(result.stdout, "checked" if mode in ("ok", "ignored", "checker-error") else "")
            for sha in ("", "main", "a" * 39, "a" * 41, "g" * 40, "$(exit 0)", "a" * 40 + "\n"):
                with self.subTest(sha=sha):
                    result = run_bash_script(stub + script, env=dict(os.environ, MODE="ok", OBJECT=object_id,
                        HEAD_SHA=sha, RUNNER_TEMP=directory, GITHUB_WORKSPACE=str(ROOT)),
                        capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, "")

    def test_base_controlled_workflow_trust_scans_attribute_hidden_workflows(self):
        # #1856: git archive honors the candidate's .gitattributes, so `export-ignore` removed an
        # unsafe workflow from the tree the base-controlled checker scanned.
        workflow = (ROOT / ".github/workflows/workflow-trust-check.yml").read_text(encoding="utf-8")
        script = ubuntu_workflow_script(value(steps(jobs(workflow)["workflow-trust"])[1], "run", 8))
        unsafe = textwrap.dedent('''\
            on: workflow_dispatch
            permissions:
              contents: read
            jobs:
              build:
                runs-on: [self-hosted, windows]
                steps:
                  - uses: actions/checkout@v4
                    with:
                      ref: ${{ inputs.commit }}
            ''')
        identity = {"GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
                    "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid",
                    "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull}
        env = dict(os.environ, **identity)

        def git(*arguments, cwd):
            return subprocess.run(["git", *arguments], cwd=cwd, env=env, check=True, capture_output=True,
                                  text=True).stdout.strip()

        with tempfile.TemporaryDirectory(prefix="workflow attributes ") as directory:
            origin = Path(directory) / "origin"
            workflows = origin / ".github" / "workflows"
            workflows.mkdir(parents=True)
            git("init", "-q", "-b", "main", cwd=origin)
            (workflows / "safe.yml").write_text("on: workflow_dispatch\njobs: {}\n", encoding="utf-8")
            git("add", "-A", cwd=origin)
            git("commit", "-q", "-m", "base", cwd=origin)
            git("checkout", "-q", "-b", "candidate", cwd=origin)
            (workflows / "unsafe.yml").write_text(unsafe, encoding="utf-8")
            (origin / ".gitattributes").write_text(".github/workflows/unsafe.yml export-ignore\n", encoding="utf-8")
            git("add", "-A", cwd=origin)
            git("commit", "-q", "-m", "candidate", cwd=origin)
            head = git("rev-parse", "HEAD", cwd=origin)
            work = Path(directory) / "work"
            git("clone", "-q", "--branch", "main", str(origin), str(work), cwd=directory)
            temp = Path(directory) / "runner temp"
            temp.mkdir()
            result = run_bash_script(script, env=dict(env, HEAD_SHA=head, RUNNER_TEMP=str(temp),
                GITHUB_WORKSPACE=str(ROOT), MSYS_NO_PATHCONV="1", MSYS2_ARG_CONV_EXCL="*"),
                cwd=work, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("unsafe.yml", result.stdout)
            self.assertTrue((temp / "pr-tree/.github/workflows/unsafe.yml").is_file())

    def test_xvfb_workflow_servers_do_not_reset_between_clients(self):
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for script in workflow_run_scripts(path.read_text(encoding="utf-8")):
                if "xvfb-run" not in script:
                    continue
                for command in xvfb_run_commands(script):
                    with self.subTest(path=path.name, command=command):
                        self.assertTrue(xvfb_run_has_noreset(command), "xvfb-run server args require -noreset")

    def test_xvfb_owned_python_servers_do_not_reset_between_clients(self):
        for directory in ("tools", "test"):
            for path in sorted((ROOT / directory).rglob("*.py")):
                source = path.read_text(encoding="utf-8")
                if "xvfb" not in source.lower():
                    continue
                for line, command in python_xvfb_commands(source):
                    with self.subTest(path=path.relative_to(ROOT), line=line):
                        self.assertIn("-noreset", command, "owned Xvfb requires -noreset in its argv")

    def test_xvfb_cmake_servers_do_not_reset_between_clients(self):
        paths = sorted(ROOT.rglob("CMakeLists.txt")) + sorted((ROOT / "cmake").rglob("*.cmake"))
        for path in paths:
            source = path.read_text(encoding="utf-8")
            if "xvfb" not in source.lower():
                continue
            wrappers = cmake_xvfb_run_variables(source)
            for command in cmake_xvfb_commands(source):
                with self.subTest(path=path.relative_to(ROOT), command=command):
                    if command[0].rsplit("/", 1)[-1] == "xvfb-run" or command[0] in wrappers:
                        self.assertTrue(xvfb_run_has_noreset(command))
                    else:
                        self.assertIn("-noreset", command)

    def test_xvfb_detector_checks_server_arguments_per_invocation(self):
        good = '-screen 0 1280x1024x24 -noreset'
        for option in (f'-s "{good}"', f"-s '{good}'", f'--server-args="{good}"',
                       f'--server-args "{good}"', f'-s"{good}"'):
            command, = xvfb_run_commands(f'env A=1 /usr/bin/xvfb-run -a {option} ctest')
            self.assertTrue(xvfb_run_has_noreset(command))
        for bad in ('', '-s "-screen 0 1280x1024x24"', '-s "-noreset-other"',
                    '-s "-noreset" -s "-screen 0 1280x1024x24"', '-s', '--server-args='):
            command, = xvfb_run_commands(f'xvfb-run -a {bad} ctest -noreset')
            self.assertFalse(xvfb_run_has_noreset(command))
        for separator in ('\n', '; ', ' && ', ' | '):
            commands = list(xvfb_run_commands('xvfb-run -a ctest' + separator +
                                             f'xvfb-run -a \\\n -s "{good}" ctest # xvfb-run ignored'))
            self.assertEqual([xvfb_run_has_noreset(command) for command in commands], [False, True])
        self.assertEqual(list(xvfb_run_commands('# xvfb-run -a ctest\ntrue')), [])
        self.assertFalse(xvfb_run_has_noreset(['xvfb-run', '-s']))
        self.assertFalse(xvfb_run_has_noreset(['xvfb-run', '--', 'ctest', '-s', '-noreset']))
        with self.assertRaises(ValueError):
            list(xvfb_run_commands('xvfb-run -s "unfinished'))

    def test_xvfb_detector_resolves_cmake_xvfb_run_variables(self):
        source = ('find_program(LOCAL_XVFB_RUN xvfb-run)\nfind_program(LOCAL_XVFB Xvfb)\n'
                  '# find_program(IGNORED_XVFB_RUN xvfb-run)\n')
        self.assertEqual(cmake_xvfb_run_variables(source), {"${LOCAL_XVFB_RUN}"})
        good, = cmake_xvfb_commands(
            'add_test(NAME A COMMAND "${LOCAL_XVFB_RUN}" -a -s "-screen 0 64x64x24 -noreset" t)')
        self.assertTrue(xvfb_run_has_noreset(good))
        self.assertNotIn("-noreset", good)
        bad, = cmake_xvfb_commands('add_test(NAME A COMMAND "${LOCAL_XVFB_RUN}" -a t -noreset)')
        self.assertFalse(xvfb_run_has_noreset(bad))

    def test_xvfb_detector_reads_only_workflow_run_scalars(self):
        for scalar in ('|', '|-', '|+', '>', '>-', '>+'):
            source = f'      - name: xvfb-run ignored\n        run: {scalar}\n          xvfb-run -a ctest\n        env:\n          OTHER: xvfb-run ignored\n'
            script, = workflow_run_scripts(source)
            self.assertEqual(script.strip(), 'xvfb-run -a ctest')
        for scalar in ('xvfb-run -a ctest', "'xvfb-run -a ctest'", '"xvfb-run -a ctest"'):
            self.assertEqual(list(workflow_run_scripts(f'      - run: {scalar}\n')), ['xvfb-run -a ctest'])
        script, = workflow_run_scripts('      - run: >-\n          xvfb-run -a\n          -s "-noreset" ctest\n')
        command, = xvfb_run_commands(script)
        self.assertTrue(xvfb_run_has_noreset(command))
        self.assertEqual(list(workflow_run_scripts('env:\n  OTHER: xvfb-run\n')), [])

    def test_xvfb_detector_checks_python_subprocess_argv_only(self):
        for executable in ("'/usr/bin/Xvfb'", 'args.xvfb', 'str(args.xvfb)'):
            for start in ('subprocess.Popen', 'subprocess.run', 'sp.check_call', 'launch'):
                imports = 'import subprocess as sp\nfrom subprocess import Popen as launch\n'
                for flag in ('', ", '-noreset'"):
                    source = imports + f"{start}(args=[{executable}, '-screen', '0'{flag}])"
                    command, = python_xvfb_commands(source)
                    self.assertEqual('-noreset' in command[1], bool(flag))
        for source in ("subprocess.Popen(['ctest', '-noreset'])", "subprocess.Popen([])",
                       "subprocess.Popen()", "other.Popen(['Xvfb'])", "text = 'Xvfb -noreset'"):
            self.assertEqual(list(python_xvfb_commands(source)), [])
        command, = python_xvfb_commands("subprocess.Popen(['Xvfb'], env={'OTHER': '-noreset'})")
        self.assertNotIn('-noreset', command[1])
        with self.assertRaises(SyntaxError):
            list(python_xvfb_commands('subprocess.Popen(['))

    def test_xvfb_detector_checks_cmake_registrations_only(self):
        for executable in ('Xvfb', '/usr/bin/Xvfb', '${STATIC_PREVIEW_XVFB}'):
            for flag in ('', ' -noreset'):
                command, = cmake_xvfb_commands(f'add_test(NAME display COMMAND "{executable}" :1{flag})')
                self.assertEqual('-noreset' in command, bool(flag))
        command, = cmake_xvfb_commands('add_test(display Xvfb :1 -noreset)')
        self.assertIn('-noreset', command)
        for source in ('find_program(STATIC_PREVIEW_XVFB Xvfb REQUIRED)',
                       'add_test(NAME display COMMAND python3 wrapper.py --xvfb "${STATIC_PREVIEW_XVFB}")',
                       '# add_test(NAME display COMMAND Xvfb :1)\n', 'add_test()', 'add_test(NAME empty COMMAND)'):
            self.assertEqual(list(cmake_xvfb_commands(source)), [])
        command, = cmake_xvfb_commands('add_test(NAME display COMMAND xvfb-run -a -s "-noreset" ctest)')
        self.assertTrue(xvfb_run_has_noreset(command))

    def test_daily_windows_trigger_security_permissions_and_concurrency(self):
        daily = (ROOT / ".github/workflows/windows-daily.yml").read_text(encoding="utf-8")
        reusable = self.workflows["windows-build.yml"]
        ci = jobs(self.workflows["ci.yml"])
        moved = {"windows-msvc", "windows-msvc-objects", "windows-msvc-hosted-build", "windows-msvc-hosted-tests",
                 "windows-msvc-python-contracts", "windows-ucrt64", "windows-msvc-result", "windows-ucrt64-result"}
        self.assertTrue(moved.isdisjoint(ci))
        for job in ci.values():
            self.assertTrue(moved.isdisjoint(re.findall(r"[\w-]+", value(job, "needs", 4) or "")))
        triggers = daily.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"^  ([\w_]+):", triggers, re.MULTILINE),
                         ["schedule", "workflow_dispatch", "pull_request"])
        self.assertEqual(re.findall(r"cron: '([^']+)'", triggers), ["17 10 * * *"])
        self.assertIn("types: [labeled, synchronize, reopened, ready_for_review]", triggers)
        self.assertNotIn("pull_request_target", daily + reusable)
        self.assertNotRegex(daily + reusable, r"secrets[.:]|registration.token|RUNNER_TOKEN")
        self.assertEqual(value(daily.split("\njobs:", 1)[0], "contents", 2), "read")
        self.assertNotIn("write", daily.split("\njobs:", 1)[0])
        self.assertNotIn("write", reusable.split("\njobs:", 1)[0])
        self.assertEqual(value(reusable.split("\njobs:", 1)[0], "CTEST_PARALLEL_LEVEL", 2), '"4"')
        build, report = jobs(daily)["build"], jobs(daily)["report"]
        self.assertEqual(value(build, "uses", 4), "./.github/workflows/windows-build.yml")
        self.assertEqual(value(build, "runner", 6), '\'["self-hosted", "windows", "x64", "lum-windows"]\'')
        self.assertEqual(value(report, "runs-on", 4), "[self-hosted, windows, x64, lum-windows]")
        self.assertEqual(value(report, "needs", 4), "[build, hosted-msvc]")
        self.assertEqual(value(report, "issues", 6), "write")
        self.assertEqual(value(report, "actions", 6), "read")
        self.assertEqual(value(report, "GH_TOKEN", 10), "${{ github.token }}")
        self.assertEqual(value(report, "BUILD_RESULT", 10), "${{ needs.build.result }}")
        self.assertIn("windows_daily_report.py", report)
        hosted_shard = jobs(reusable)["windows-msvc-hosted-build"]
        self.assertEqual(value(hosted_shard, "runs-on", 4), "windows-2025")
        # It must not wait for the self-hosted runner.
        self.assertEqual(value(hosted_shard, "needs", 4), "changes")
        self.assertEqual(value(hosted_shard, "name", 4), "Windows / Hosted MSVC compile shard ${{ matrix.shard }}/4")
        self.assertIn("name: hosted-msvc-shard-${{ matrix.shard }}-${{ needs.changes.outputs.head_sha }}"
                      "-${{ github.run_id }}-${{ github.run_attempt }}", hosted_shard)
        job_header = hosted_shard.split("\n    steps:\n", 1)[0]
        self.assertNotIn("runner.", job_header)
        # The routing job resolved the candidate once for every lane.
        self.assertEqual(value(steps(hosted_shard)[0], "ref", 10), "${{ needs.changes.outputs.head_sha }}")
        self.assertIn('cmake --preset release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl', hosted_shard)
        self.assertIn("cmake --build --preset release --parallel 4", hosted_shard)
        self.assertNotIn("ctest", hosted_shard.lower())
        self.assertIn("$env:VCToolsVersion", hosted_shard)
        self.assertIn("$($compiler.VersionInfo.FileVersion)", hosted_shard)
        self.assertIn(">> $env:GITHUB_STEP_SUMMARY", hosted_shard)
        hosted = jobs(daily)["hosted-msvc"]
        self.assertEqual(value(hosted, "runs-on", 4), "windows-2025")
        # Needing the whole build would delay release evidence behind self-hosted jobs.
        self.assertIsNone(value(hosted, "needs", 4))
        self.assertEqual(value(hosted, "actions", 6), "read")
        self.assertNotIn("write", hosted.split("\n    steps:\n", 1)[0])
        self.assertIn("tools/ci/windows_handoff.py identity", hosted)
        self.assertEqual(value(hosted, "name", 4), "Windows / Hosted MSVC compile")
        self.assertIn("github.event_name == 'schedule' && 'devel'", hosted)
        self.assertIn("github.event.pull_request.head.sha", hosted)
        self.assertNotIn("ctest", hosted.lower())
        self.assertIn("hosted-msvc-compile-${{ steps.compile.outputs.head_sha }}-${{ github.run_id }}-${{ github.run_attempt }}", hosted)
        publish = steps(hosted)[-1]
        self.assertIsNone(value(publish, "if", 8))  # Success only, never always().
        self.assertIsNone(value(publish, "continue-on-error", 8))
        self.assertIn("if-no-files-found: error", publish)
        # The token-bearing reporter comes from the workflow's own ref, never the tested candidate.
        self.assertEqual(value(report, "ref", 10), "${{ github.sha }}")
        self.assertEqual(value(report, "persist-credentials", 10), "false")
        source = jobs(reusable)["changes"]
        pr_checkout, other_checkout = steps(source)[:2]
        self.assertEqual(value(pr_checkout, "if", 8), "github.event_name == 'pull_request'")
        self.assertEqual(value(pr_checkout, "ref", 10), "${{ github.event.pull_request.head.sha }}")
        self.assertEqual(value(pr_checkout, "persist-credentials", 10), "false")
        self.assertEqual(value(other_checkout, "if", 8), "github.event_name != 'pull_request'")
        self.assertIn("ref: ${{ github.event_name == 'schedule' && 'devel' || github.sha }}", source)
        self.assertIn('"head_sha=$sha" >> $env:GITHUB_OUTPUT', source)
        self.assertIn("head_sha: ${{ steps.source.outputs.head_sha }}", source)
        self.assertIn("value: ${{ jobs.changes.outputs.head_sha }}", reusable)
        self.assertEqual(value(report, "WINDOWS_HEAD_SHA", 10), "${{ needs.build.outputs.head_sha || github.sha }}")
        # Issue-write access on the runner is limited to trusted refs; other-branch dispatches only build.
        report_if = value(report, "if", 4).removeprefix("${{ ").removesuffix(" }}")
        self.assertIn("(github.ref == 'refs/heads/devel' || github.ref == 'refs/heads/main')", report_if)
        for ref in ("refs/heads/devel", "refs/heads/main", "refs/heads/feature", "refs/remotes/origin/devel", "refs/tags/v1"):
            for event in ("schedule", "workflow_dispatch"):
                condition = report_if.replace("github.ref", repr(ref)).replace("github.event_name", repr(event))
                condition = condition.replace("always()", "True")
                condition = condition.replace("&&", " and ").replace("||", " or ")
                condition = re.sub(r"github\.event\.pull_request\.head\.repo\.full_name", "''", condition)
                condition = condition.replace("github.repository", "'x'").replace(
                    "contains(github.event.pull_request.labels.*.name, 'windows-proof')", "False")
                with self.subTest(ref=ref, event=event):
                    self.assertEqual(bool(eval(condition, {"__builtins__": {}}, {})),
                                     ref in ("refs/heads/devel", "refs/heads/main"))
        self.assertEqual(value(daily, "group", 2),
                         "windows-daily-${{ github.event_name == 'pull_request' && github.event.pull_request.head.repo.full_name == github.repository && "
                         "contains(github.event.pull_request.labels.*.name, 'windows-proof') && "
                         "(github.event.action != 'labeled' || github.event.label.name == 'windows-proof') && "
                         "format('pr-{0}', github.event.pull_request.number) || format('run-{0}', github.run_id) }}")
        self.assertEqual(value(daily, "cancel-in-progress", 2), "${{ github.event_name == 'pull_request' }}")
        for workflow in (daily, reusable):
            for job_id, job in jobs(workflow).items():
                condition = value(job, "if", 4)
                self.assertIn("(" + WINDOWS_GUARD + ")", condition, job_id)
                if workflow == reusable:
                    if job_id in ("windows-msvc-hosted-build", "windows-msvc-hosted-tests"):
                        self.assertEqual(value(job, "runs-on", 4), "windows-2025")
                    elif job_id in ("changes", "windows-msvc-python-contracts"):
                        self.assertEqual(
                            value(job, "runs-on", 4),
                            "${{ fromJSON(inputs.python_runner != '' && inputs.python_runner || inputs.runner) }}",
                        )
                    else:
                        self.assertEqual(value(job, "runs-on", 4), "${{ fromJSON(inputs.runner) }}")
                for event in ("pull_request", "schedule", "workflow_dispatch"):
                    for head_repo in ("owner/repo", "fork/repo", ""):
                        for labels, action, label in (([], "synchronize", ""), (["windows-proof"], "synchronize", ""),
                                                      (["unrelated"], "synchronize", ""),
                                                      (["windows-proof"], "labeled", "windows-proof"),
                                                      (["windows-proof", "unrelated"], "labeled", "unrelated")):
                            if event != "pull_request":
                                # Only pull_request payloads carry an action or label.
                                if action == "labeled":
                                    continue
                                action = ""
                            for classification, head_sha in (("success", "a" * 40), ("success", ""), ("failure", ""), ("cancelled", ""), ("skipped", "")):
                                expression = condition.removeprefix("${{ ").removesuffix(" }}")
                                for key, replacement in (
                                        ("github.event.action", action), ("github.event.label.name", label),
                                        ("contains(github.event.pull_request.labels.*.name, 'windows-proof')", "windows-proof" in labels),
                                        ("github.event.pull_request.head.repo.full_name", head_repo),
                                        ("github.event.pull_request.draft", False),
                                        ("github.repository", "owner/repo"), ("github.event_name", event),
                                        ("inputs.qualification_capture", True),
                                        ("github.ref", "refs/heads/devel"),
                                        ("needs.changes.outputs.head_sha", head_sha)):
                                    expression = expression.replace(key, repr(replacement))
                                expression = re.sub(r"needs\.[\w-]+\.outputs\.needs_(?:cpp|python)", repr("true"), expression)
                                expression = re.sub(r"needs\.[\w-]+\.result", repr(classification), expression)
                                expression = expression.replace("always()", "True").replace("cancelled()", "False")
                                expression = re.sub(r"!(?!=)", "not ", expression).replace("&&", " and ").replace("||", " or ").replace("== false", "== False")
                                expected = event != "pull_request" or (head_repo == "owner/repo" and "windows-proof" in labels)
                                if workflow == daily and event == "pull_request" and action == "labeled":
                                    # Only adding windows-proof itself admits a label event.
                                    expected = expected and label == "windows-proof"
                                if job_id in ("windows-msvc", "windows-msvc-objects", "windows-msvc-hosted-build",
                                              "windows-msvc-hosted-tests", "windows-ucrt64", "windows-msvc-python-contracts"):
                                    expected = expected and classification == "success" and bool(head_sha)
                                if job_id in ("windows-msvc-objects", "windows-msvc-hosted-tests"):
                                    # Qualification keeps the whole suite on the self-hosted lane.
                                    expected = expected and event != "workflow_dispatch"
                                if job_id == "report" and event == "pull_request":
                                    expected = False
                                with self.subTest(job=job_id, event=event, head=head_repo, labels=labels, action=action,
                                                  label=label, classification=classification, head_sha=head_sha):
                                    self.assertEqual(bool(eval(expression, {"__builtins__": {}}, {})), expected)

    def test_daily_windows_checkout_prerequisites_and_local_caches(self):
        reusable = self.workflows["windows-build.yml"]
        self.assertIn("  workflow_call:", reusable)
        self.assertNotIn("actions/cache", reusable)
        daily = (ROOT / ".github/workflows/windows-daily.yml").read_text(encoding="utf-8")
        old_refresh = ("git ls-files -z -- ':(attr:eol=lf)' ':(attr:-text)' | "
                       "git checkout-index --force -z --stdin")
        refresh_script = ("git ls-files -z -- ':(attr:eol=lf)' ':(attr:-text)' | "
                          "xargs -0 rm -f --\n" + old_refresh)
        for workflow in (reusable, daily):
            for job_id, job in jobs(workflow).items():
                blocks = steps(job)
                for index, checkout in enumerate(blocks):
                    if "uses: actions/checkout@" not in checkout:
                        continue
                    with self.subTest(job=job_id):
                        refresh_index = index + 1
                        if "uses: actions/checkout@" in blocks[refresh_index]:
                            # The two checkout steps are mutually exclusive;
                            # both paths must reach the same immediate refresh.
                            self.assertEqual(value(checkout, "if", 8), "github.event_name == 'pull_request'")
                            self.assertEqual(value(blocks[refresh_index], "if", 8), "github.event_name != 'pull_request'")
                            refresh_index += 1
                        refresh = blocks[refresh_index]
                        self.assertTrue(refresh.startswith("      - name: Refresh frozen preset bytes\n"))
                        self.assertEqual(value(refresh, "shell", 8), "bash")
                        self.assertEqual(value(refresh, "run", 8), refresh_script)
                        self.assertIsNone(value(refresh, "if", 8))
                        self.assertIsNone(value(refresh, "continue-on-error", 8))
        # Reproduce stat-clean CRLF from an earlier checkout attribute. --force
        # alone skips an entry whose cached stat still matches the working file.
        with tempfile.TemporaryDirectory(prefix="frozen preset bytes ") as temporary:
            directory = Path(temporary)
            env = dict(os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1")

            def git(*arguments):
                result = subprocess.run(["git", *arguments], cwd=directory, env=env,
                                        capture_output=True, timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                return result.stdout

            git("init", "-q")
            git("config", "core.autocrlf", "false")
            attributes = directory / ".gitattributes"
            attributes.write_bytes(b"*.json text eol=crlf\n")
            preset_dir = directory / "worlds/atlas/presets-rev6"
            preset_dir.mkdir(parents=True)
            data_file = directory / "data/common/items/items.json"
            data_file.parent.mkdir(parents=True)
            data_expected = b'{"items": []}\n'
            data_file.write_bytes(data_expected)
            expected = {path.name: path.read_bytes()
                        for path in sorted((ROOT / "worlds/atlas/presets-rev6").glob("*.json"))}
            expected["quoted space 'name'.json"] = b'{"value": 1}\n'
            for name, raw in expected.items():
                (preset_dir / name).write_bytes(raw)
            git("add", ".")
            git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "-qm", "Frozen presets")
            for path in (*preset_dir.iterdir(), data_file):
                path.unlink()
            git("checkout-index", "--all", "--force")
            for path in (*preset_dir.iterdir(), data_file):
                # Avoid Git's racy-clean fallback, which would compare bytes.
                os.utime(path, (1600000000, 1600000000))
            git("add", "--renormalize", "--", "worlds/atlas/presets-rev6", "data/common/items/items.json")
            git("diff", "--cached", "--exit-code")
            attributes.write_bytes(b"worlds/atlas/presets-rev6/*.json -text\ndata/common/**/*.json text eol=lf\n")
            sentinel = directory / "unrelated.txt"
            sentinel.write_bytes(b"keep\r\n")
            git("diff-files", "--quiet", "--", "worlds/atlas/presets-rev6/*.json", "data/common/items/items.json")
            result = run_bash_script(old_refresh, cwd=directory, env=env,
                                     capture_output=True, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, raw in expected.items():
                self.assertEqual((preset_dir / name).read_bytes(), raw.replace(b"\n", b"\r\n"))
            self.assertEqual(data_file.read_bytes(), data_expected.replace(b"\n", b"\r\n"))
            git("diff-files", "--quiet", "--", "worlds/atlas/presets-rev6/*.json", "data/common/items/items.json")
            result = run_bash_script(refresh_script, cwd=directory, env=env,
                                     capture_output=True, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, raw in expected.items():
                self.assertEqual((preset_dir / name).read_bytes(), raw, name)
            self.assertEqual(data_file.read_bytes(), data_expected)
            self.assertEqual(sentinel.read_bytes(), b"keep\r\n")
            for failed in ("ls-files", "checkout-index", "xargs"):
                refusal = ('git() { if [[ "$1" == "' + failed + '" ]]; then return 7; fi; '
                           'command git "$@"; }\n')
                if failed == "xargs":
                    refusal = 'xargs() { return 7; }\n'
                result = run_bash_script(refusal + refresh_script, cwd=directory, env=env,
                                         capture_output=True, timeout=HANG_GUARD_SECONDS)
                self.assertNotEqual(result.returncode, 0, failed)
            # Missing tracked files are restored, and an empty selection succeeds.
            result = run_bash_script(refresh_script, cwd=directory, env=env,
                                     capture_output=True, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, raw in expected.items():
                self.assertEqual((preset_dir / name).read_bytes(), raw, name)
            self.assertEqual(data_file.read_bytes(), data_expected)
            git("rm", "-q", "-r", "-f", "--", "worlds/atlas/presets-rev6", "data/common/items/items.json")
            result = run_bash_script(refresh_script, cwd=directory, env=env,
                                     capture_output=True, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(sentinel.read_bytes(), b"keep\r\n")
        for job_id, job in jobs(reusable).items():
            if job_id == "changes":
                for output in ("needs_cpp=true", "needs_python=true", "needs_heavy=true"):
                    self.assertIn(output, job)
                continue
            checkout = next(step for step in steps(job) if "uses: actions/checkout@" in step)
            self.assertEqual(value(checkout, "ref", 10), "${{ needs.changes.outputs.head_sha }}")
            if job_id in ("windows-msvc-hosted-build", "windows-msvc-hosted-tests"):
                # A fresh hosted machine has no reused workspace or local compiler cache.
                self.assertNotIn("$env:LOCALAPPDATA", job)
                self.assertNotIn("ccache", job.lower())
                continue
            self.assertEqual(value(checkout, "clean", 10), "true")
            preflight = next(step for step in steps(job) if "--lane host-" in step or "--lane aggregate" in step)
            self.assertIsNone(value(preflight, "continue-on-error", 8))
            self.assertIsNone(value(preflight, "if", 8))
            if job_id.endswith("-result"):
                self.assertEqual(value(job, "shell", 8), "bash")
            elif job_id == "windows-msvc-python-contracts":
                self.assertIn("--lane host-msvc", preflight)
                self.assertNotIn("CCACHE_", job)
                self.assertNotIn("Stage software OpenGL", job)
            else:
                self.assertIn("$env:LOCALAPPDATA", job)
                # A full MSVC build stores more than 4G once revisions differ; UCRT64 holds about 2G.
                self.assertEqual(value(job, "CCACHE_MAXSIZE", 6), "4G" if job_id == "windows-ucrt64" else "20G")
                if job_id == "windows-msvc-objects":
                    self.assertNotIn("Stage software OpenGL", job)
                    continue
                self.assertLess(job.index(preflight), job.index("      - name: Stage software OpenGL"))
                self.assertIn("try { Remove-Item -Recurse -Force $mesaRoot -ErrorAction Stop }", job)
        ucrt = jobs(reusable)["windows-ucrt64"]
        self.assertIn("--lane ucrt64", ucrt)
        self.assertIn("cache: false", ucrt)
        msvc = jobs(reusable)["windows-msvc"]
        self.assertIn("--lane msvc", msvc)
        self.assertIn("try { Remove-Item -Recurse -Force $ccacheRoot -ErrorAction Stop }", msvc)

    def test_windows_aggregates_expose_selected_python_to_bash_and_preserve_failures(self):
        for job_id in ("windows-msvc-result", "windows-ucrt64-result"):
            job = jobs(self.workflows["windows-build.yml"])[job_id]
            blocks = steps(job)
            shim = next(step for step in blocks if "name: Expose selected Python to Bash" in step)
            selector = next(step for step in blocks if "uses: actions/setup-python@" in step)
            preflight = next(step for step in blocks if "name: Verify runner prerequisites" in step)
            self.assertLess(blocks.index(selector), blocks.index(shim))
            self.assertLess(blocks.index(shim), blocks.index(preflight))
            self.assertEqual(value(shim, "CI_PYTHON_EXECUTABLE", 10), "${{ steps.python.outputs.python-path }}")
            self.assertEqual(value(shim, "shell", 8), "bash")
            self.assertIsNone(value(shim, "if", 8))
            self.assertIsNone(value(shim, "continue-on-error", 8))
            script = value(shim, "run", 8)
            with self.subTest(job=job_id), tempfile.TemporaryDirectory(prefix="selected runtime ") as directory:
                root = Path(directory)
                selected = root / "selected Python [literal]"
                selected.write_bytes(b'#!/usr/bin/env bash\nprintf "%s\\n" "$@"\nexit 7\n')
                selected.chmod(0o755)
                environment = dict(os.environ, RUNNER_TEMP=root.as_posix(),
                                   CI_PYTHON_EXECUTABLE=selected.as_posix(), GITHUB_PATH=(root / "path").as_posix())
                conversion = "" if sys.platform == "win32" else 'cygpath() { printf "%s\\n" "$2"; }\n'
                execute = ('\nshim_path="$(tail -n 1 "$GITHUB_PATH")"\n'
                           'export PATH="$(cygpath -u "$shim_path"):$PATH"\n'
                           'python3 "argument with spaces" \'literal $value;\'\n')
                result = run_bash_script(conversion + script + execute, env=environment, capture_output=True, timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 7, result.stderr)
                self.assertEqual(result.stdout.splitlines(), [b"argument with spaces", b"literal $value;"])
                for refusal in ('cygpath() { return 1; }\n', 'mktemp() { return 1; }\n'):
                    (root / "path").unlink()
                    refused = run_bash_script(conversion + refusal + script, env=environment,
                                              capture_output=True, timeout=HANG_GUARD_SECONDS)
                    self.assertNotEqual(refused.returncode, 0)
                    self.assertFalse((root / "path").exists())
                    # Keep the next failure independent without deleting an open file on Windows.
                    (root / "path").touch()

    def test_daily_report_reuses_one_issue_comments_failures_and_closes_on_recovery(self):
        spec = importlib.util.spec_from_file_location("daily_report", ROOT / "tools/ci/windows_daily_report.py")
        report = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(report)
        environment = {"GITHUB_REPOSITORY": "owner/repo", "GITHUB_RUN_ID": "17", "GITHUB_RUN_ATTEMPT": "2",
                       "GITHUB_SHA": "b" * 40, "WINDOWS_HEAD_SHA": "a" * 40, "GITHUB_SERVER_URL": "https://github.com", "BUILD_RESULT": "failure"}
        job_pages = [{"jobs": [{"name": "build / MSVC shard 1", "status": "completed", "conclusion": "failure"}]},
                     {"jobs": [{"name": "build / UCRT shard 2", "status": "completed", "conclusion": "cancelled"},
                               {"name": "report", "status": "in_progress", "conclusion": None}]}]
        issue = {"number": 3, "title": report.TITLE, "labels": [{"name": report.LABEL}]}
        for existing, labels in (([], []), ([], [{"name": report.LABEL}]), ([issue], []),
                                 ([issue, {**issue, "number": 4}], [])):
            distractions = [{"title": "Daily Windows run - other", "number": 1, "labels": []},
                            {"title": report.TITLE, "number": 2, "pull_request": {}, "labels": [{"name": report.LABEL}]},
                            {"title": report.TITLE, "number": 5, "labels": [{"name": "unrelated"}]}]
            needs_label = not existing
            responses = [job_pages, [distractions, existing]]
            if needs_label:
                responses.append([[], labels])
            with self.subTest(existing=existing, labels=labels), patch.object(report, "pages", side_effect=responses), patch.object(report, "gh", return_value="https://github.com/owner/repo/issues/3\n") as gh:
                report.report(environment)
                calls = [call.args for call in gh.call_args_list]
                comments = [args for args in calls if args[:2] == ("issue", "comment")]
                self.assertEqual(len(comments), 1)
                body = comments[0][-1]
                for expected in ("actions/runs/17/attempts/2", "a" * 40, "build / MSVC shard 1", "build / UCRT shard 2"):
                    self.assertIn(expected, body)
                self.assertEqual(sum(args[:2] == ("issue", "create") for args in calls), int(not existing))
                self.assertEqual(sum(args[:2] == ("label", "create") for args in calls), int(needs_label and not labels))
                self.assertEqual(sum(args[:2] == ("issue", "edit") for args in calls), 0)
                if existing:
                    self.assertEqual(comments[0][2], "3")
        for existing in ([], [issue]):
            with self.subTest(recovery=existing), patch.object(report, "pages", side_effect=[[{"jobs": []}], [existing]]), patch.object(report, "gh") as gh:
                report.report({**environment, "BUILD_RESULT": "success"})
                self.assertEqual(gh.call_count, int(bool(existing)))
                if existing:
                    self.assertEqual(gh.call_args.args[:3], ("issue", "close", "3"))
                    self.assertIn("--comment", gh.call_args.args)
        # Empty/skipped builds fail closed, and malformed/partial API reads cause no writes.
        with patch.object(report, "pages", side_effect=[[{"jobs": []}], [[issue]]]), patch.object(report, "gh") as gh:
            report.report({**environment, "BUILD_RESULT": "skipped"})
            self.assertIn("Windows build (skipped)", gh.call_args.args[-1])
        for failure in (ValueError("partial JSON"), subprocess.TimeoutExpired("gh", 120), OSError("unreadable response")):
            with self.subTest(failure=failure), patch.object(report, "pages", side_effect=failure), patch.object(report, "gh") as gh:
                with self.assertRaises(type(failure)):
                    report.report(environment)
                gh.assert_not_called()
        with patch.object(report, "gh", return_value='[[{"name":"first"}],[],[{"name":"last"}]]') as gh:
            self.assertEqual(report.pages("endpoint"), [[{"name": "first"}], [], [{"name": "last"}]])
            gh.assert_called_once_with("api", "--paginate", "--slurp", "endpoint")
        for response in ("{}", "partial JSON"):
            with self.subTest(response=response), patch.object(report, "gh", return_value=response), self.assertRaises(ValueError):
                report.pages("endpoint")

    def test_windows_preflight_names_missing_tools_and_preserves_literal_paths(self):
        spec = importlib.util.spec_from_file_location("runner_preflight", ROOT / "tools/ci/windows_runner_preflight.py")
        runner = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(runner)
        executable = str(ROOT / "tools with spaces/tool")
        with patch.object(runner.os, "get_exec_path", return_value=["", ".", "relative", str(ROOT)]), patch.object(runner.shutil, "which", return_value=executable) as which, patch.object(runner.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "tool 1\r\n", "")) as run:
            self.assertEqual(runner.probe("tool", "literal $value;"), "tool 1")
            which.assert_called_once_with("tool", path=str(ROOT))
            self.assertEqual(run.call_args.args[0], [executable, "literal $value;"])
            self.assertEqual(run.call_args.kwargs["timeout"], 30)
        for location in (None, "relative/tool"):
            with self.subTest(location=location), patch.object(runner.shutil, "which", return_value=location), self.assertRaisesRegex(ValueError, "Missing required tool: cmake"):
                runner.probe("cmake", "--version")
        for response in (subprocess.CompletedProcess([], 0, "", ""), subprocess.CompletedProcess([], 1, "partial", "")):
            with patch.object(runner.shutil, "which", return_value=executable), patch.object(runner.subprocess, "run", return_value=response), self.assertRaisesRegex(ValueError, "Required tool cmake failed"):
                runner.probe("cmake", "--version")
        for error in (OSError("denied"), subprocess.TimeoutExpired("cmake", 30)):
            with patch.object(runner.shutil, "which", return_value=executable), patch.object(runner.subprocess, "run", side_effect=error), self.assertRaisesRegex(ValueError, "cmake could not run"):
                runner.probe("cmake", "--version")
        import ntpath
        for windows_path in (r"C:\Tool runtime\tool.exe", r"C:\PROGRA~1\tool.exe"):
            with self.subTest(windows_path=windows_path), patch.object(runner.os, "path", ntpath), patch.object(runner.os, "pathsep", ";"), patch.object(runner.os, "get_exec_path", return_value=["", ".", "relative", r"C:\Tools"]), patch.object(runner.shutil, "which", return_value=windows_path), patch.object(runner.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "tool 1\r\n", "")) as run:
                self.assertEqual(runner.probe("tool", "--version"), "tool 1")
                self.assertEqual(run.call_args.args[0], [windows_path, "--version"])
        versions = {"cmake": "cmake version 3.21.0", "ctest": "ctest version 3.21.0", "ccache": "ccache version 4.14.1", "pwsh": "7.4.0"}
        def output(name, *_):
            self.assertNotEqual(name, "python3")
            return versions.get(name, "available")
        with patch.object(runner.sys, "platform", "win32"), patch.object(runner.sys, "version_info", (3, 14, 8)), patch.object(runner.struct, "calcsize", return_value=8), patch.object(runner, "probe", side_effect=output), patch.dict(os.environ, {"MSYSTEM": "UCRT64", "ProgramFiles(x86)": str(ROOT)}), patch.object(runner, "__import__", create=True) as imports, patch.object(sys, "stdout", new_callable=io.StringIO):
            for lane in ("host-msvc", "host-ucrt64", "msvc", "ucrt64", "aggregate", "native"):
                runner.verify(lane)
            self.assertEqual([call.args[0] for call in imports.call_args_list], ["numpy", "PIL"])
            for tool in ("cmake", "ctest", "ccache", "pwsh"):
                old = versions[tool]
                versions[tool] = "unknown version"
                with self.subTest(tool=tool), self.assertRaises(ValueError):
                    runner.verify("msvc" if tool == "ccache" else "host-ucrt64" if tool == "pwsh" else "aggregate")
                versions[tool] = old
            for tool, bad_version in (("cmake", "cmake version 3.20.9"), ("ctest", "ctest version 3.20.9"), ("pwsh", "7.3.9")):
                old = versions[tool]
                versions[tool] = bad_version
                with self.subTest(boundary=bad_version), self.assertRaises(ValueError):
                    runner.verify("host-ucrt64")
                versions[tool] = old
            with patch.object(runner.sys, "version_info", (3, 14, 7)), self.assertRaisesRegex(ValueError, "3.14.8"):
                runner.verify("aggregate")
            with patch.object(runner.struct, "calcsize", return_value=4), self.assertRaisesRegex(ValueError, "64-bit"):
                runner.verify("aggregate")
            with patch.dict(os.environ, {"MSYSTEM": "MINGW64"}), self.assertRaisesRegex(ValueError, "UCRT64"):
                runner.verify("ucrt64")
            for location in ("", "relative"):
                with self.subTest(location=location), patch.dict(os.environ, {"ProgramFiles(x86)": location}), self.assertRaisesRegex(ValueError, "Visual Studio Installer"):
                    runner.verify("host-msvc")
            for lane, missing, message in (("host-msvc", "vswhere.exe", "MSVC x64 C[+][+] tools"),
                                           ("native", "cl", "Missing required tool: cl")):
                def missing_tool(name, *arguments):
                    if name.endswith(missing):
                        raise ValueError("Missing required tool: " + name)
                    return output(name, *arguments)
                with self.subTest(lane=lane), patch.object(runner, "probe", side_effect=missing_tool), self.assertRaisesRegex(ValueError, message):
                    runner.verify(lane)
        with patch.object(runner.sys, "platform", "linux"), self.assertRaisesRegex(ValueError, "Windows x64"):
            runner.verify("aggregate")


    def test_profile_source_checker_requires_complete_ordered_configuration(self):
        spec = importlib.util.spec_from_file_location(
            "profile_contract", ROOT / "test/tools/check_profiler_contract.py")
        contract = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(contract)
        contract.check_enabled_compile()
        original_read = contract.read
        workflow = self.workflows["ci.yml"]
        init = "          python3 -I -B tools/ci/rmlui_source.py init --root build/gns-probe\n"
        binding = "\"-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')\""
        flags = "-DBUILD_TESTING=ON -DLUMINUMBRA_ENABLE_GNS=ON"
        mutations = [
            workflow.replace(init, ""),
            workflow.replace(init, "").replace(flags + "\n", flags + "\n" + init),
            workflow.replace(init, init.replace("gns-probe", "wrong-root")),
            workflow.replace(binding, ""),
            workflow.replace(binding, binding.replace("python3 -I -B -c", "python3 -c")),
            workflow.replace("-DBUILD_TESTING=ON", "-DBUILD_TESTING=OFF"),
            workflow.replace("-DBUILD_TESTING=ON", ""),
            workflow.replace("-DLUMINUMBRA_ENABLE_GNS=ON", ""),
        ]
        for index, mutated in enumerate(mutations):
            with self.subTest(mutation=index):
                self.assertNotEqual(mutated, workflow)
                with patch.object(contract, "read", side_effect=lambda path:
                                  mutated if path == ".github/workflows/ci.yml" else original_read(path)):
                    with self.assertRaisesRegex(AssertionError, "CI must configure the enabled profile preset"):
                        contract.check_enabled_compile()

    def test_performance_apt_install_steps_have_bounded_updates_and_retries(self):
        install_jobs = []
        for job_id, job in jobs(self.workflows["performance.yml"]).items():
            for step in steps(job):
                if not (value(step, "list", 10) or "").startswith("apt/"):
                    continue
                install_jobs.append(job_id)
                with self.subTest(job=job_id):
                    self.assertEqual(value(step, "timeout-minutes", 8), "25")
                    self.assertIsNone(value(step, "continue-on-error", 8))
                    self.assertEqual(value(step, "uses", 8),
                                     "./ci-tools/tools/ci/packages" if job_id == "server-smoke-comparison"
                                     else "./tools/ci/packages")
                    self.assertEqual(value(step, "list", 10),
                                     "apt/build.txt" if job_id == "preview-frame" else "apt/server.txt")
        self.assertCountEqual(install_jobs, [
            "preview-frame", "server-smoke-comparison", "qualification-capture",
        ])

    def test_server_smoke_takes_the_apt_helper_from_the_workflow_revision(self):
        job = jobs(self.workflows["performance.yml"])["server-smoke-comparison"]
        ordered = steps(job)
        names = [value(step, "- name", 6) for step in ordered]
        helper = ordered[names.index("Check out dependency helper")]
        self.assertLess(names.index("Check out dependency helper"),
                        names.index("Install build dependencies"))
        self.assertEqual(value(helper, "ref", 10), "${{ github.sha }}")
        self.assertEqual(value(helper, "path", 10), "ci-tools")
        self.assertEqual(value(helper, "sparse-checkout", 10), "tools/ci/")
        self.assertEqual(value(helper, "persist-credentials", 10), "false")

    def test_no_workflow_runs_the_apt_helper_from_a_compared_checkout(self):
        pattern = re.compile(r"(?:(?<=\./)|(?<![\w/.-]))(?:head|base)/tools/ci/(?:apt_install\.sh|packages\b)")
        violations = [f"{path.name}:{number}" for path in workflow_files(ROOT)
                      for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
                      if pattern.search(line)]
        self.assertEqual([], violations, "a compared checkout may predate the helper")

    def test_server_smoke_pull_requests_compare_against_the_merge_base(self):
        job = jobs(self.workflows["performance.yml"])["server-smoke-comparison"]
        by_name = {value(step, "- name", 6): step for step in steps(job)}
        resolve = by_name["Resolve comparison base"]
        self.assertEqual(value(resolve, "id", 8), "comparison-base")
        self.assertEqual(value(resolve, "EVENT_NAME", 10), "${{ github.event_name }}")
        self.assertEqual(value(resolve, "TIP_SHA", 10),
                         "${{ github.event.pull_request.base.sha || github.event.before }}")
        self.assertEqual(value(resolve, "HEAD_SHA", 10),
                         "${{ github.event.pull_request.head.sha || github.sha }}")
        script = value(resolve, "run", 8)
        self.assertIn('if [ "$EVENT_NAME" = pull_request ]; then', script)
        self.assertIn('sha=$(git -C head merge-base "$TIP_SHA" "$HEAD_SHA")', script)
        self.assertIn('sha="$TIP_SHA"', script)
        self.assertIn('echo "sha=$sha" >> "$GITHUB_OUTPUT"', script)
        # The merge base needs the candidate's history, and it must be known
        # before the base tree is checked out.
        names = list(by_name)
        self.assertLess(names.index("Check out candidate"), names.index("Resolve comparison base"))
        self.assertLess(names.index("Resolve comparison base"), names.index("Check out base"))
        self.assertEqual(value(by_name["Check out candidate"], "fetch-depth", 10), "0")
        self.assertEqual(value(by_name["Check out candidate"], "ref", 10),
                         "${{ github.event.pull_request.head.sha || github.sha }}")
        base = "${{ steps.comparison-base.outputs.sha }}"
        self.assertEqual(value(by_name["Check out base"], "ref", 10), base)
        # Every consumer of the base identity uses the resolved value: the
        # cache key and each base provenance argument. Only the resolver reads
        # the target-branch tip.
        self.assertEqual(job.count("github.event.pull_request.base.sha"), 1)
        self.assertEqual(job.count("github.event.before"), 2)
        self.assertEqual(job.count(f'--commit "{base}"'), 4)
        self.assertEqual(job.count("--commit \"${{ github.event.pull_request.head.sha || github.sha }}\""), 4)
        self.assertEqual(
            job.count("key: perf-paired-linux-x64-gcc-" + base
                      + "-${{ github.event.pull_request.head.sha || github.sha }}"), 2)

    def test_fast_lane_runs_drafts_on_a_standard_runner_with_its_own_bound(self):
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        self.assertEqual(value(fast, "name", 4), "Fast compile / GCC + clang-tidy")
        self.assertEqual(value(fast, "runs-on", 4), "ubuntu-24.04")
        self.assertEqual(value(fast, "timeout-minutes", 4), "35")
        self.assertEqual(value(fast, "if", 4), ci_event_condition())
        self.assertIsNone(value(fast, "needs", 4))
        self.assertNotIn("draft", fast)
        for step in steps(fast):
            if value(step, "- name", 6) != "Save fast dependency sources":
                self.assertIsNone(value(step, "continue-on-error", 8))
        self.assertIn("fetch-depth: 0", fast)
        named = {value(step, "- name", 6): step for step in steps(fast)}
        install = named["Install offline shader compiler"]
        compile_shaders = named["Validate shader compiler contracts and all shader permutations"]
        self.assertEqual(value(install, "if", 8), "env.CI_TOOLCHAIN_IMAGE == ''")
        self.assertIsNone(value(compile_shaders, "if", 8))
        for step in (install, compile_shaders):
            self.assertIsNone(value(step, "continue-on-error", 8))
        self.assertEqual(value(install, "list", 10), "apt/shader.txt")
        self.assertEqual((ROOT / "tools/ci/packages/apt/shader.txt").read_text(encoding="utf-8").split(),
                         ["glslang-tools"])
        self.assertEqual(value(named["Install fast validation dependencies"], "list", 10), "apt/fast.txt")
        self.assertLess(steps(fast).index(install), steps(fast).index(named["Install fast validation dependencies"]))
        self.assertEqual(value(compile_shaders, "run", 8).splitlines(), [
            "python3 -I -B tools/ci/test_compile_shaders.py --validator glslangValidator",
            "python3 -I -B tools/ci/compile_shaders.py",
        ])
        self.assertLess(steps(fast).index(install), steps(fast).index(compile_shaders))

    def test_fast_lane_explicit_route_dual_configure_glad_and_bounded_execution(self):
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        named = {value(step, "- name", 6): step for step in steps(fast)}
        # Pull-request diffs use the merge commit's first parent: GitHub can merge a
        # newer base than the payload records, which would select base-only changes.
        self.assertEqual(value(steps(fast)[2], "run", 8), "python3 -I -B tools/ci/image/runner.py select")
        compare = steps(fast)[3]
        self.assertEqual(value(compare, "- name", 6), "Resolve the merged comparison base")
        self.assertEqual(value(compare, "CI_PAYLOAD_BASE", 10),
                         "${{ github.event.merge_group.base_sha || github.event.pull_request.base.sha || github.event.before }}")
        self.assertIn("CI_PR_HEAD: ${{ github.event.pull_request.head.sha }}", compare)
        self.assertIn("""if [ "$(git rev-parse -q --verify 'HEAD^2' || true)" = "$CI_PR_HEAD" ]; then""", compare)
        self.assertIn('base="$(git rev-parse \'HEAD^1\')"', compare)
        self.assertIn('echo "sha=$base" >> "$GITHUB_OUTPUT"', compare)
        route = steps(fast)[4]
        self.assertIn("changed_tus.py route", route)
        for name in ("Route explicit non-native paths or conservative validation",
                     "Classify software shader scenes",
                     "Replay selected compiles and both tidy configurations"):
            self.assertIn("CI_BASE_SHA: ${{ steps.compare-base.outputs.sha }}", named[name])
        self.assertNotIn("CI_BASE_SHA: ${{ github.event.pull_request.base.sha", fast)
        self.assertIn('--output "$GITHUB_OUTPUT" --summary-file "$GITHUB_STEP_SUMMARY"', route)
        self.assertIn("CI_FULL_SELECTION: ${{ steps.route.outputs.full }}", fast)
        self.assertIn('if [ "$CI_FULL_SELECTION" != false ]', fast)
        native_steps = {value(step, "- name", 6): step for step in steps(fast)}
        scene_or_native = ("(steps.route.outputs.native != 'false' || "
                           "steps.shader-scenes.outputs.needs_shader_scenes == 'true')")
        self.assertEqual(value(native_steps["Install fast validation dependencies"], "if", 8),
                         "env.CI_TOOLCHAIN_IMAGE == '' && " + scene_or_native)
        self.assertEqual(value(native_steps["Configure GCC and Clang databases and generate headers"], "if", 8),
                         scene_or_native)
        replay = native_steps["Replay selected compiles and both tidy configurations"]
        self.assertEqual(value(replay, "if", 8), "steps.route.outputs.native != 'false'")
        evidence = native_steps["Upload fast selection and replay evidence"]
        self.assertEqual(value(evidence, "if", 8), "always() && steps.route.outputs.native != 'false'")
        self.assertIn("uses: actions/upload-artifact@", evidence)
        self.assertIn("path: ${{ runner.temp }}/fast-checks-evidence.json", evidence)
        self.assertIn("if-no-files-found: error", evidence)
        self.assertIn('--evidence-file "$RUNNER_TEMP/fast-checks-evidence.json"', replay)
        self.assertEqual(value(replay, "id", 8), "fast-checks")
        self.assertIn('--scan-file "$RUNNER_TEMP/fast-scans.json" --output "$GITHUB_OUTPUT"', replay)
        ratchet = native_steps["Ratchet strict diagnostics in the client libraries"]
        self.assertIn("CI_SCAN_SHA256: ${{ steps.fast-checks.outputs.scan_sha256 }}", ratchet)
        self.assertIn('--scan-file "$RUNNER_TEMP/fast-scans.json" --scan-sha256 "$CI_SCAN_SHA256"', ratchet)
        self.assertIn("--deferral-override tools/ci/strict_ratchet_deferrals", ratchet)
        self.assertIn("--jobs 2 --time-budget-seconds 600", ratchet)
        self.assertIn('--job-started-epoch "$CI_JOB_STARTED_EPOCH"', ratchet)
        # The replay budget derives from the job's elapsed time, so the start is recorded
        # before anything else runs and handed to the replay command.
        start = steps(fast)[0]
        self.assertEqual(value(start, "- name", 6), "Record the job start for the replay time budget")
        self.assertIn('echo "CI_JOB_STARTED_EPOCH=$(date +%s)" >> "$GITHUB_ENV"', start)
        self.assertIsNone(value(start, "if", 8))
        self.assertIn('--job-started-epoch "$CI_JOB_STARTED_EPOCH"',
                      native_steps["Replay selected compiles and both tidy configurations"])
        for compiler in ("gcc", "clang"):
            self.assertIn(f"cmake -C scratch/fast-{compiler}-init.cmake -S . -B build/fast-{compiler}", fast)
            self.assertIn(f"cmake --build build/fast-{compiler} --target glad --parallel 2", fast)
        self.assertEqual(fast.count("-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"), 2)
        for flag in ("-DLUMINUMBRA_WARNINGS_AS_ERRORS=ON", "-DBUILD_TESTING=ON",
                     "-DCMAKE_BUILD_TYPE=Release", "-DLUMINUMBRA_ENABLE_DILIGENT=OFF",
                     # Optional content tools (lumpack) are only compiled and tidied here.
                     "-DLUMINUMBRA_BUILD_TOOLS=ON"):
            self.assertEqual(fast.count(flag), 2)
        for flag in ("-DCMAKE_C_COMPILER=gcc", "-DCMAKE_CXX_COMPILER=g++",
                     "-DCMAKE_C_COMPILER=clang-18", "-DCMAKE_CXX_COMPILER=clang++-18"):
            self.assertIn(flag, fast)
        self.assertIn("--build-dir build/fast-gcc --clang-build-dir build/fast-clang", fast)
        self.assertIn('--jobs 2 --summary-file "$GITHUB_STEP_SUMMARY"', fast)
        self.assertNotIn("ctest", fast.lower())
        self.assertNotIn("--preset", fast)
        self.assertNotIn("-Wno", fast)

    def test_fast_lane_configures_every_option_that_compiles_first_party_sources(self):
        # The fast replay refuses a changed first-party TU without a compile database
        # entry. A tool directory that compiles src/ units behind an option (the
        # static preview builds StaticRenderer.cpp) therefore needs that option ON in
        # both fast configures, or any change to those units fails the lane.
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        tools = re.sub(r"#[^\n]*", "", (ROOT / "tools" / "CMakeLists.txt").read_text())
        gated = {}
        conditions = []
        for command in re.finditer(r"\b(if|elseif|else|endif|add_subdirectory)\s*\(", tools):
            depth, end = 1, command.end()
            while depth:
                depth += {"(": 1, ")": -1}.get(tools[end], 0)
                end += 1
            argument = " ".join(tools[command.end():end - 1].split())
            word = command[1]
            if word == "if":
                conditions.append(argument)
            elif word == "elseif":
                conditions[-1] = argument
            elif word == "else":
                # Options under NOT(previous) are not what enables the branch.
                conditions[-1] = ""
            elif word == "endif":
                conditions.pop()
            elif re.fullmatch(r"[A-Za-z0-9_]+", argument):
                gated[argument] = list(conditions)
        self.assertFalse(conditions, "unbalanced if/endif in tools/CMakeLists.txt")
        first_party = re.compile(r"src/luminumbra_[a-z_]+/\S*\.cpp")
        checked = []
        for directory, enclosing in sorted(gated.items()):
            listing = ROOT / "tools" / directory / "CMakeLists.txt"
            if not listing.is_file() or not first_party.search(listing.read_text()):
                continue
            for condition in enclosing:
                options = re.findall(r"\bLUMINUMBRA_[A-Z0-9_]+\b", condition)
                if not options:
                    continue
                with self.subTest(directory=directory, condition=condition):
                    self.assertTrue(any(fast.count(f"-D{option}=ON") == 2 for option in options),
                                    f"fast configures leave tools/{directory} disabled ({condition})")
                checked.append(directory)
        self.assertIn("static_preview", checked)

    def test_fast_lane_configures_every_test_option_that_gates_an_executable(self):
        # The same refusal applies to test sources. An option that test/CMakeLists.txt
        # declares to gate its own executables (the recovery lab guest, the shader
        # scenes) must reach both fast configures, or any change to those TUs fails.
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        tests = re.sub(r"#[^\n]*", "", (ROOT / "test" / "CMakeLists.txt").read_text())
        declared = set(re.findall(r"\boption\s*\(\s*(LUMINUMBRA_[A-Z0-9_]+)\b", tests))
        conditions = []
        gated = {}
        for command in re.finditer(r"\b(if|elseif|else|endif|add_executable)\s*\(", tests):
            depth, end = 1, command.end()
            while depth:
                depth += {"(": 1, ")": -1}.get(tests[end], 0)
                end += 1
            argument = " ".join(tests[command.end():end - 1].split())
            word = command[1]
            if word == "if":
                conditions.append(argument)
            elif word == "elseif":
                conditions[-1] = argument
            elif word == "else":
                conditions[-1] = ""
            elif word == "endif":
                conditions.pop()
            elif re.search(r"\.cpp\b", argument):
                for condition in conditions:
                    for option in set(re.findall(r"\bLUMINUMBRA_[A-Z0-9_]+\b", condition)) & declared:
                        gated.setdefault(option, argument.split()[0])
        self.assertFalse(conditions, "unbalanced if/endif in test/CMakeLists.txt")
        for option, target in sorted(gated.items()):
            with self.subTest(option=option, target=target):
                # A step output that turns the option on for its own changes also counts.
                enabled = max(fast.count(f"-D{option}=ON"), fast.count(f'-D{option}="${{{{ steps.'))
                self.assertEqual(enabled, 2, f"fast configures leave {target} disabled ({option})")
        self.assertIn("LUMINUMBRA_RECOVERY_LAB", gated)

    def test_wide_strict_selections_feed_a_bounded_matrix_on_pr_and_push(self):
        blocks = jobs(self.workflows["ci.yml"])
        fast = blocks["fast-compile"]
        plan = next(step for step in steps(fast) if "strict_ratchet.py" in step)
        self.assertIn('--shard-output "$GITHUB_OUTPUT"', plan)
        self.assertEqual(value(plan, "if", 8), "steps.route.outputs.native != 'false'")
        self.assertEqual(value(plan, "id", 8), "strict")
        self.assertIn("matrix: ${{ steps.strict.outputs.matrix }}", fast)
        self.assertIn("sharded: ${{ steps.strict.outputs.sharded }}", fast)
        worker = blocks["strict-shard"]
        self.assertEqual(value(worker, "needs", 4), "fast-compile")
        self.assertEqual(value(worker, "if", 4), "needs.fast-compile.outputs.sharded == 'true'")
        self.assertEqual(value(worker, "timeout-minutes", 4), "35")
        self.assertIn("fail-fast: false", worker)
        self.assertIn("matrix: ${{ fromJSON(needs.fast-compile.outputs.matrix) }}", worker)
        self.assertIn("SHARD: ${{ toJSON(matrix) }}", worker)
        self.assertIn('strict_ratchet.py --shard "$SHARD"', worker)
        self.assertIn("comparison_base: ${{ steps.compare-base.outputs.sha }}", fast)
        self.assertIn("CI_BASE_SHA: ${{ needs.fast-compile.outputs.comparison_base }}", worker)
        self.assertIn('--base-ref "$CI_BASE_SHA"', worker)
        self.assertIn("CI_STRICT_ISSUE: ${{ steps.tracker.outputs.number }}", worker)
        self.assertIn("labels=strict-sweep", worker)
        self.assertLess(worker.index("GH_TOKEN:"), worker.index("actions/checkout@"))
        self.assertIn("fetch-depth: 0", worker)
        self.assertIn("persist-credentials: false", worker)
        self.assertEqual(load_yaml(self.workflows["ci.yml"])["jobs"]["strict-shard"]["permissions"],
                         {"contents": "read", "issues": "read"})
        self.assertIn("--jobs 2 --time-budget-seconds 600", worker)
        self.assertNotIn("--max-pairs", worker + plan)
        self.assertNotIn("continue-on-error", worker)

    def test_asan_and_strict_sweep_action_pins_and_permission_boundaries(self):
        for name in ("asan.yml", "strict-sweep.yml"):
            doc = load_yaml((ROOT / ".github/workflows" / name).read_text(encoding="utf-8"))
            self.assertEqual(doc["permissions"], {"contents": "read"})
            for key, job in doc["jobs"].items():
                with self.subTest(workflow=name, job=key):
                    expected = {"contents": "read"}
                    if name == "strict-sweep.yml" and key == "report":
                        expected["issues"] = "write"
                    self.assertEqual(job.get("permissions", doc["permissions"]), expected)
                    self.assertNotIn("runner.", str(job.get("env", {})))
                    for step in job["steps"]:
                        action = step.get("uses")
                        if action and not action.startswith("./"):
                            self.assertRegex(action, r"^actions/[\w/-]+@[a-f0-9]{40}$")

    def test_nightly_sweep_pins_devel_and_runs_the_complete_matrix(self):
        doc = load_yaml((ROOT / ".github/workflows/strict-sweep.yml").read_text(encoding="utf-8"))
        self.assertEqual(doc["on"], {"schedule": [{"cron": "37 8 * * *"}]})
        self.assertEqual(doc["concurrency"], {"group": "strict-sweep", "cancel-in-progress": False})
        self.assertEqual(set(doc["jobs"]), {"plan", "sweep", "report"})
        plan, sweep, report = (doc["jobs"][key] for key in ("plan", "sweep", "report"))
        self.assertEqual(plan["outputs"], {"sha": "${{ steps.candidate.outputs.commit }}",
                                           "matrix": "${{ steps.plan.outputs.matrix }}"})
        for job, ref in ((plan, "refs/heads/devel"), (sweep, "${{ needs.plan.outputs.sha }}"),
                         (report, "${{ github.sha }}")):
            checkout, = [s for s in job["steps"] if s.get("uses", "").startswith("actions/checkout@")]
            self.assertEqual(checkout["with"]["ref"], ref)
            self.assertIs(checkout["with"]["persist-credentials"], False)
            self.assertNotIn("continue-on-error", str(job))
            self.assertEqual(job["runs-on"], "ubuntu-24.04")
            if job is not report:
                self.assertNotIn("github.token", str(job))
                self.assertNotIn("if", job)
                self.assertEqual(job["timeout-minutes"], "35")
                self.assertNotIn("if", job["steps"][-1])
        self.assertEqual(plan["steps"][0]["id"], "candidate")
        planner = plan["steps"][-1]
        self.assertEqual(planner["id"], "plan")
        self.assertIn('strict_ratchet.py --all --shard-output "$GITHUB_OUTPUT"', planner["run"])
        for compiler in ("gcc", "clang"):
            self.assertIn(f"configure_strict.sh {compiler} build/strict-{compiler} ON", str(plan))
            self.assertIn(f"--{compiler}-build-dir build/strict-{compiler}", planner["run"])
        configure = (ROOT / "tools/ci/configure_strict.sh").read_text(encoding="utf-8")
        self.assertIn("set -euo pipefail", configure)
        self.assertIn("-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", configure)
        self.assertIn("-DBUILD_TESTING=ON", configure)
        self.assertIn('-DLUMINUMBRA_SHADER_SCENES="$scenes"', configure)
        self.assertIn('cmake --build "$build" --target glad', configure)
        self.assertEqual(sweep["needs"], "plan")
        self.assertEqual(sweep["strategy"], {"fail-fast": False,
                                             "matrix": "${{ fromJSON(needs.plan.outputs.matrix) }}"})
        worker = sweep["steps"][-1]
        self.assertEqual(worker["env"], {"COMPILER": "${{ matrix.compiler }}",
                                         "SHARD": "${{ toJSON(matrix) }}"})
        self.assertIn('configure_strict.sh "$COMPILER" build/strict ON', worker["run"])
        self.assertIn('strict_ratchet.py --shard "$SHARD"', worker["run"])
        self.assertIn('"--$COMPILER-build-dir" build/strict --jobs 2 --time-budget-seconds 600',
                      worker["run"])
        self.assertIn('--job-started-epoch "$CI_JOB_STARTED_EPOCH"', worker["run"])
        self.assertNotIn("--max-pairs", worker["run"] + planner["run"])
        self.assertNotIn("||", worker["run"] + planner["run"])
        self.assertEqual(report["needs"], ["plan", "sweep"])
        self.assertIn("always()", report["if"])
        for ref, result, planned in product(("main", "devel", "topic"),
                                            ("success", "failure", "skipped", "cancelled"),
                                            ("success", "failure")):
            context = {"github.event_name": "schedule", "github.ref": f"refs/heads/{ref}",
                       "needs.plan.result": planned, "needs.sweep.result": result}
            self.assertEqual(actions_eval(report["if"], context), ref in ("main", "devel")
                             and planned == "success" and result in ("success", "failure"))
        checkout, update = report["steps"]
        self.assertTrue(checkout["uses"].startswith("actions/checkout@"))
        self.assertNotIn("if", update)
        self.assertEqual(update["env"], {"GH_TOKEN": "${{ github.token }}",
                                         "SWEEP_SHA": "${{ needs.plan.outputs.sha }}",
                                         "SWEEP_RESULT": "${{ needs.sweep.result }}"})
        self.assertEqual(update["run"], "python3 -I -B tools/ci/strict_sweep_report.py")
        self.assertEqual(str(doc).count("github.token"), 1)

    def test_nightly_report_creates_updates_closes_and_reopens_one_bot_issue(self):
        import strict_sweep_report as reporter

        worker = jobs(self.workflows["ci.yml"])["strict-shard"]
        self.assertIn(f"labels={reporter.LABEL}", worker)
        self.assertIn(f'.title == "{reporter.TITLE}"', worker)
        env = dict(GITHUB_REPOSITORY="owner/project", GITHUB_SERVER_URL="https://github.com",
                   GITHUB_RUN_ID="17", GITHUB_RUN_ATTEMPT="2", SWEEP_SHA="a" * 40,
                   SWEEP_RESULT="failure")
        issue = dict(title=reporter.TITLE, number=7, state="open",
                     user={"login": "github-actions[bot]"})
        others = [dict(issue, number=1, pull_request={}), dict(issue, number=2, title="Other"),
                  dict(issue, number=3, user={"login": "someone"})]
        with patch.object(reporter, "gh", side_effect=[json.dumps([others]), "[[]]", "", ""]) as gh:
            reporter.report(env)
            calls = [call.args for call in gh.call_args_list]
            self.assertIn("state=all&labels=strict-sweep", calls[0][-1])
            self.assertEqual(calls[2][:3], ("label", "create", reporter.LABEL))
            self.assertEqual(calls[3][:2], ("issue", "create"))
            self.assertIn(reporter.TITLE, calls[3])
            self.assertIn("actions/runs/17/attempts/2", calls[3][-1])
            self.assertIn(env["SWEEP_SHA"], calls[3][-1])
        for before, result, after in (("open", "failure", "open"), ("open", "success", "closed"),
                                      ("closed", "failure", "open")):
            pages = json.dumps([others, [dict(issue, state=before), dict(issue, number=8)]])
            with patch.object(reporter, "gh", side_effect=[pages, ""]) as gh:
                reporter.report(dict(env, SWEEP_RESULT=result))
                self.assertEqual(gh.call_count, 2)
                args = gh.call_args.args
                self.assertEqual(args[:4], ("api", "--method", "PATCH", "repos/owner/project/issues/7"))
                self.assertIn(f"state={after}", args)
        with patch.object(reporter, "gh", return_value="[[]]") as gh:
            reporter.report(dict(env, SWEEP_RESULT="success"))
            self.assertEqual(gh.call_count, 1)
        for bad in ({"SWEEP_SHA": "a" * 40 + "\n@everyone"}, {"SWEEP_RESULT": "skipped"}):
            with patch.object(reporter, "gh") as gh, self.assertRaises(ValueError):
                reporter.report({**env, **bad})
            gh.assert_not_called()
        with patch.object(reporter, "gh", return_value="{}") as gh, self.assertRaises(ValueError):
            reporter.report(env)
        self.assertEqual(gh.call_count, 1)

    def test_asan_ccache_launchers_and_reports_cover_every_shard(self):
        job = load_yaml(self.workflows["asan.yml"])["jobs"]["asan-shard"]
        named = {step["name"]: step for step in job["steps"]}
        self.assertEqual(job["env"]["CCACHE_COMPILERCHECK"], "content")
        directory = named["Use the restored compiler cache on the host and in the image"]
        self.assertEqual(directory["shell"], "bash")
        self.assertIn('echo "CCACHE_DIR=$HOME/.cache/ccache" >> "$GITHUB_ENV"', directory["run"])
        for language in ("C", "CXX"):
            self.assertIn(f"-DCMAKE_{language}_COMPILER_LAUNCHER=ccache", named["Configure"]["run"])
        restore = named["Restore compiler cache"]
        save = named["Save compiler cache"]
        for step, operation in ((restore, "restore"), (save, "save")):
            self.assertEqual(step["uses"],
                             f"actions/cache/{operation}@55cc8345863c7cc4c66a329aec7e433d2d1c52a9")
            self.assertIn("inputs.qualification_capture != true", step["if"])
        self.assertEqual(restore["with"]["key"], save["with"]["key"])
        self.assertIn("CCACHE_DISABLE=1", named["Disable compiler cache for qualification captures"]["run"])
        self.assertIn(job["name"], named["Report compiler cache statistics"]["run"])
        order = ["Restore compiler cache", "Configure", "Reset compiler cache statistics", "Build",
                 "Report compiler cache statistics", "Clean compiler cache before saving",
                 "Save compiler cache"]
        self.assertEqual([key for key in named if key in order], order)

    def test_fast_lane_has_bounded_caches_and_no_required_consumers(self):
        blocks = jobs(self.workflows["ci.yml"])
        fast = blocks["fast-compile"]
        self.assertIn("CCACHE_DIR: ${{ github.workspace }}/scratch/fast-ccache", fast)
        self.assertIn("CCACHE_MAXSIZE: 250M", fast)
        self.assertIn("CCACHE_COMPILERCHECK: content", fast)
        self.assertIn('CCACHE_REMOTE_STORAGE: ""', fast)
        self.assertIn("ccache --max-size 250M", fast)
        cache_steps = [step for step in steps(fast) if "uses: actions/cache" in step]
        self.assertEqual(len(cache_steps), 2)
        self.assertTrue(all("path: scratch/fast-deps\n" in step for step in cache_steps))
        self.assertIn("Advisory during warning and duration calibration; never a required gate.", fast)
        for name, job in blocks.items():
            if name not in ("fast-compile", "strict-shard"):
                self.assertNotIn("fast-compile", value(job, "needs", 4) or "")
        for workflow in ("asan.yml", "performance.yml"):
            self.assertNotIn("fast-compile", self.workflows[workflow])
        asan = jobs(self.workflows["asan.yml"])
        self.assertEqual(value(asan["asan-shard"], "needs", 4), "[changes, fast-lane]")
        self.assertIn("needs.fast-lane.result == 'success'", asan["asan-shard"])
        self.assertIn("test_offline_deps.py", asan["fast-lane"])
        for path in sorted((ROOT / ".github").rglob("*")):
            if path.is_file() and any(word in path.name for word in ("ruleset", "required")):
                self.assertNotIn("Fast compile / GCC + clang-tidy", path.read_text(encoding="utf-8"))
        inventory = blocks["public-tree"]
        contracts = steps(fast)[5]
        self.assertIn("python3 -I -B tools/ci/test_changed_tus.py", contracts)
        self.assertIsNone(value(contracts, "if", 8))
        for suite in ("test_tidy_shard.py", "test_workflow_policy.py"):
            self.assertIn("tools/ci/" + suite, inventory)

    def test_fast_source_cache_is_exact_verified_bounded_and_trusted_push_only(self):
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        named = {value(step, "- name", 6): step for step in steps(fast)}
        restore = named["Restore fast dependency sources"]
        self.assertIn("uses: actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9", restore)
        scene_or_native = ("(steps.route.outputs.native != 'false' || "
                           "steps.shader-scenes.outputs.needs_shader_scenes == 'true')")
        self.assertEqual(value(restore, "if", 8), "env.CI_TOOLCHAIN_IMAGE == '' && " + scene_or_native)
        seed = named["Read fast dependency sources from the image"]
        self.assertEqual(value(seed, "if", 8), "env.CI_TOOLCHAIN_IMAGE != '' && " + scene_or_native)
        self.assertIn("image/manifest.py seed", value(seed, "run", 8))
        self.assertNotIn("restore-keys:", restore)
        key = value(restore, "key", 10)
        self.assertTrue(key.startswith("sources-v1-${{ runner.os }}-core-${{ hashFiles("))
        for path in ("CMakeLists.txt", "vendor/CMakeLists.txt", "tools/ci/deps-lock.json",
                     "tools/ci/offline_deps.py", "tools/ci/path_safety.py", "tools/ci/jolt_startup.py",
                     "cmake/jolt_startup.cmake", "cmake/patches/jolt-startup.*"):
            self.assertIn("'" + path + "'", key)
        populate = named["Populate missing fast dependency sources"]
        self.assertIn("steps.fast-deps.outputs.cache-hit != 'true'", value(populate, "if", 8))
        self.assertIn("offline_deps.py snapshot", value(populate, "run", 8))
        stage = named["Verify and stage isolated fast dependency sources"]
        self.assertEqual(value(stage, "if", 8), scene_or_native)
        script = value(stage, "run", 8)
        self.assertIn("offline_deps.py stage --build-local", script)
        self.assertIn("for compiler in gcc clang", script)
        self.assertIn('--cache scratch/fast-deps/sources --lock scratch/fast-deps/lock.json', script)
        self.assertIn('if [ "$bytes" -le 500000000 ]; then', script)
        self.assertIn("du -sb scratch/fast-deps", script)
        save = named["Save fast dependency sources"]
        self.assertEqual(value(save, "continue-on-error", 8), "true")
        condition = value(save, "if", 8)
        for clause in ("success()", "github.event_name == 'push'", "github.ref == 'refs/heads/main'",
                       "github.ref == 'refs/heads/devel'", "steps.stage-deps.outputs.cacheable == 'true'",
                       "steps.fast-deps.outputs.cache-hit != 'true'"):
            self.assertIn(clause, condition)
        self.assertEqual(value(save, "key", 10), "${{ steps.fast-deps.outputs.cache-primary-key }}")
        self.assertLess(steps(fast).index(save), steps(fast).index(
            named["Configure GCC and Clang databases and generate headers"]))

    @unittest.skipUnless(BASH, "Bash is required")
    def test_fast_source_save_cap_and_staging_failures(self):
        fast = jobs(self.workflows["ci.yml"])["fast-compile"]
        stage, = [step for step in steps(fast)
                  if value(step, "- name", 6) == "Verify and stage isolated fast dependency sources"]
        script = value(stage, "run", 8)
        stubs = '''
        python3() {
          calls=$((calls + 1))
          [ "$calls" != "$FAIL_STAGE" ]
        }
        du() { printf '%s\\tscratch/fast-deps\\n' "$TEST_BYTES"; }
        calls=0
        '''
        with tempfile.TemporaryDirectory() as directory:
            output, summary = (Path(directory) / name for name in ("output", "summary"))
            for size, failure in ((499999999, "none"), (500000000, "none"),
                                  (500000001, "none"), (1, "1"), (1, "2")):
                with self.subTest(size=size, failure=failure):
                    output.write_text("", encoding="utf-8")
                    summary.write_text("", encoding="utf-8")
                    result = run_bash_script(textwrap.dedent(stubs) + script, env=dict(
                        os.environ, GITHUB_OUTPUT=str(output), GITHUB_STEP_SUMMARY=str(summary),
                        TEST_BYTES=str(size), FAIL_STAGE=failure), capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    if failure != "none":
                        self.assertNotEqual(result.returncode, 0)
                        self.assertEqual(output.read_text(encoding="utf-8"), "")
                        self.assertEqual(summary.read_text(encoding="utf-8"), "")
                    else:
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(output.read_text(encoding="utf-8"), "cacheable=true\n" if size <= 500000000 else "")
                        self.assertIn(str(size), summary.read_text(encoding="utf-8"))
                        if size > 500000000:
                            self.assertIn("::warning::", result.stdout)

    def test_ccache_jobs_keep_precompiled_headers_cacheable(self):
        # Check the effective environment at build time. A setting on the
        # configure step alone cannot reach Ninja's compiler invocations.
        checked = set()
        for path in workflow_files(ROOT):
            workflow = load_yaml(path.read_text(encoding="utf-8"))
            for name, job in workflow["jobs"].items():
                env = {**workflow.get("env", {}), **job.get("env", {})}
                if env.get("CCACHE_DISABLE") == "1":
                    continue
                # Windows disables PCH. Fast compile invokes ccache through
                # changed_tus.py instead of a CMake compiler launcher.
                commands = (uncommented(step.get("run", "")) for step in job.get("steps", []))
                cached_pch = any("COMPILER_LAUNCHER=ccache" in run and "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON" not in run
                                 for run in commands)
                if not cached_pch and (path.name, name) != ("ci.yml", "fast-compile"):
                    continue
                checked.add((path.name, name))
                with self.subTest(workflow=path.name, job=name):
                    setting = env.get("CCACHE_SLOPPINESS")
                    self.assertEqual(setting, "pch_defines,time_macros")
                    for step in job["steps"]:
                        self.assertEqual(step.get("env", {}).get("CCACHE_SLOPPINESS", setting),
                                         setting, step.get("name"))
        self.assertTrue({("ci.yml", "linux"), ("ci.yml", "diligent-rhi"),
                         ("asan.yml", "asan-shard")} <= checked)

    def test_msvc_configure_keeps_dependency_compiles_cacheable(self):
        # Keep dependency PCHs disabled on both cached Windows lanes without
        # relaxing ccache's input checks. MSVC embeds symbols through /Z7 and
        # disables Jolt's separate /Zi option.
        ci = jobs(self.workflows["ci.yml"])
        windows = jobs(self.workflows["windows-build.yml"])
        msvc, = [step for step in steps(windows["windows-msvc"])
                 if step.startswith("      - name: Configure, build, and test\n")]
        run = value(msvc, "run", 8)
        configure = run[run.index("cmake --preset release "):run.index("\nif (${{ matrix.shard }} -eq 0) {\n  cmake --build")]
        self.assertEqual(configure,
                         'cmake --preset release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl '
                         '"-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE" -C scratch/offline-init.cmake `\n'
                         '  -DCMAKE_C_FLAGS=/Z7 \'-DCMAKE_CXX_FLAGS=/Z7 /EHsc\' `\n'
                         '  -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON -DGENERATE_DEBUG_SYMBOLS=OFF `\n'
                         '  \'-DCMAKE_EXE_LINKER_FLAGS=/DEBUG /OPT:REF /OPT:ICF\' @compilerLaunchers')
        for lane in ("windows-msvc", "windows-ucrt64"):
            with self.subTest(lane=lane):
                configure_step, = [step for step in steps(windows[lane])
                                   if step.startswith("      - name: Configure, build, and test\n")
                                   or step.startswith("      - name: Configure\n")]
                self.assertIn("-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON", value(configure_step, "run", 8))
                self.assertNotRegex(windows[lane], r"(?i)CCACHE_SLOPPINESS|ccache\s+(?:--set-config|-o)\s+sloppiness")
        for name in ("linux", "tidy-shard", "fast-compile"):
            self.assertNotIn("DISABLE_PRECOMPILE_HEADERS", ci[name], name)

    def test_privileged_checkout_checker_uses_the_pull_request_base(self):
        job = jobs(self.workflows["ci.yml"])["public-tree"]
        named = {value(step, "- name", 6): step for step in steps(job)}
        self.assertIn("Check workflow trusted checkout", named)
        step = named["Check workflow trusted checkout"]
        self.assertEqual(value(step, "if", 8),
                         "github.event_name == 'pull_request' || github.event_name == 'merge_group' || "
                         "github.event_name == 'push' || github.event_name == 'workflow_dispatch'")
        self.assertEqual(value(step, "BASE", 10),
                         "${{ github.event.merge_group.base_sha || github.event.pull_request.base.sha }}")
        self.assertEqual(value(step, "EVENT_NAME", 10), "${{ github.event_name }}")
        self.assertEqual(value(named["Check out repository"], "fetch-depth", 10), "0")
        script = value(step, "run", 8)
        for fragment in ("""if [ "$EVENT_NAME" = 'pull_request' ] || [ "$EVENT_NAME" = 'merge_group' ]; then""",
                         'checker_entry=$(git ls-tree "$BASE" -- tools/ci/check_workflow_trusted_checkout.py)',
                         'if [ -n "$checker_entry" ]; then',
                         'git show "$BASE:tools/ci/check_workflow_trusted_checkout.py" > "$RUNNER_TEMP/check_workflow_trusted_checkout_base.py"',
                         'python3 -I -B "$RUNNER_TEMP/check_workflow_trusted_checkout_base.py" --root "$GITHUB_WORKSPACE"',
                         'python3 -I -B tools/ci/check_workflow_trusted_checkout.py --root "$GITHUB_WORKSPACE"'):
            self.assertIn(fragment, script)
        self.assertNotRegex(step, r"continue-on-error|\|\|\s*true")
        self.assertNotIn("check_workflow_trusted_checkout.py", value(named["Validate publishable tree"], "run", 8))
        self.assertLess(steps(job).index(step), steps(job).index(named["Validate publishable tree"]))

    def test_privileged_checkout_checker_selection_and_failures(self):
        job = jobs(self.workflows["ci.yml"])["public-tree"]
        named = {value(step, "- name", 6): step for step in steps(job)}
        self.assertIn("Check workflow trusted checkout", named)
        script = value(named["Check workflow trusted checkout"], "run", 8)
        # Shell functions execute inside the same child as the real workflow script.
        stub = textwrap.dedent("""\
            git() {
              case "$1" in
                ls-tree)
                  case "$GIT_MODE" in
                    missing) return 0 ;;
                    ls-error) return 17 ;;
                    *) printf '100644 blob checker\\n' ;;
                  esac ;;
                show)
                  case "$GIT_MODE" in
                    show-error) return 18 ;;
                    show-partial) printf partial; return 18 ;;
                    *) printf base-checker ;;
                  esac ;;
                *) return 19 ;;
              esac
            }
            python3() {
              printf 'checker:%s root:%s\\n' "$3" "$5"
              if [ "$3" = "$RUNNER_TEMP/check_workflow_trusted_checkout_base.py" ]; then
                [ "$(cat "$3")" = base-checker ] || return 19
              fi
              return "$CHECKER_STATUS"
            }
            """)
        # All selection branches, failed lookup/extraction (including partial output),
        # failed destination open and each selected checker's nonzero exit are covered.
        cases = (("pull_request", "present", 0, True, 0),
                 ("merge_group", "present", 0, True, 0),
                 ("merge_group", "show-error", 0, None, 18),
                 ("pull_request", "missing", 0, False, 0),
                 ("push", "ls-error", 0, False, 0),
                 ("workflow_dispatch", "ls-error", 0, False, 0),
                 ("pull_request", "ls-error", 0, None, 17),
                 ("pull_request", "show-error", 0, None, 18),
                 ("pull_request", "show-partial", 0, None, 18),
                 ("pull_request", "bad-destination", 0, None, 1),
                 ("pull_request", "present", 23, True, 23),
                 ("pull_request", "missing", 23, False, 23),
                 ("push", "ls-error", 23, False, 23),
                 ("workflow_dispatch", "ls-error", 23, False, 23))
        with tempfile.TemporaryDirectory(prefix="workflow checker ") as directory:
            root = Path(directory)
            for event, mode, status, base_copy, expected in cases:
                destination = root / "absent" if mode == "bad-destination" else root
                with self.subTest(event=event, mode=mode, status=status):
                    result = run_bash_script(stub + script, cwd=directory, capture_output=True, text=True, encoding="utf-8",
                        env={**os.environ, "BASE": "base-sha", "EVENT_NAME": event, "GIT_MODE": mode,
                             "CHECKER_STATUS": str(status), "RUNNER_TEMP": destination.as_posix(),
                             "GITHUB_WORKSPACE": root.as_posix()})
                    self.assertEqual(result.returncode, expected, result.stderr)
                    if base_copy is None:
                        self.assertNotIn("checker:", result.stdout)
                    else:
                        path = (root / "check_workflow_trusted_checkout_base.py").as_posix() if base_copy else "tools/ci/check_workflow_trusted_checkout.py"
                        self.assertEqual(result.stdout, f"checker:{path} root:{root.as_posix()}\n")

    def test_every_preexisting_ci_job_definition_is_unchanged(self):
        # Pin literal check names and existing limits and gates.
        expected = {
            "python-floor": "00f3775eecb1f7ec37fc7c700e072c2603060cbabdc142ca4676ba0a6d0d490e",
            # Adds the base-loaded native route and merge_group diff classification.
            "changes": "93a2957b182abcc9219c26cbf97d591ef9e261410e6bdc323c19f420f1140580",
            # Qualification target partitions and their required-name aggregate.
            "linux-gcc-build-1": "202328720fec33624cb1df7c270a73c5179c8d00e569df41389d7ad4754d2f3a",
            "linux-gcc-build-2": "29771dacf7c588431c3023b5e4d9e49daefbd90c9d9d6700544b0015603daf0f",
            "linux-gcc-build-3": "a6e79b3e08322a833c24b4aef92d05ebabef308fc5d174c743e2803e5d7c0c0f",
            "linux-gcc-build-4": "a26c04d89602aa989f405ad25882264780f16c120f79c2bce6d3aa83ceef2d50",
            "linux": "80521a0f89a1c466382c22fd4957f0aac869a6c5c53196bb1a1c299f48d793df",
            "anomaly-sweep": "775f8df9f9311f6108024ae43f8f2e0d51901dec6c6f8d4b6ef3a21d316652fe",
            # Runs in the pinned image and follows the base-loaded native route.
            # Both session models now run over impaired loopback alongside the clean pair.
            "gns-compile-probe": "d425ce9dd785c9df7a290ecac96f423c6ba3d03ff344c11eaa832c418fa46458",
            # Adds the headless Vulkan device and pass parity suites.
            "diligent-rhi": "37d7cd30b398bb65e5a1f3ebf739ec4ce46bce15391a0997dfbbb94d237a53ce",
            "linux-result": "54406ca920e7abcac46da370da16433f9ae942b2f14bacad5c906058871ed632",
            "lint": "1c3f16ca83af19751ae8361feefabf8d1dd33650744f4d16e70c7cbade291a29",
            # Runs in the pinned image and follows the base-loaded native route (11 shards).
            "tidy-shard": "dbd881fb8ffedff2a58b428337a1c74d7f0b541dac067cd337f7bcfbc1f36ebf",
            "tidy": "7dd58d7be29debd66dcc051f71544fed6155e3b97ac7b6d14653484997f9a19b",
            # Includes the sound event test, item contract admission with fallback Python dependencies,
            # and literal array and public API checks against the integration base.
            "public-tree": "d2ddbfe1098b20036751d4cd6e00a9f240e872f7bd0d371119a30b510cdc8b33",
        }
        actual = jobs(self.workflows["ci.yml"])
        self.assertTrue(all(not key.startswith("windows-") for key in actual))
        self.assertEqual(set(actual), set(expected) | {"fast-compile", "strict-shard", "python-contracts"})
        for name, digest in expected.items():
            self.assertEqual(hashlib.sha256(actual[name].encode()).hexdigest(), digest, name)
        builder = jobs((ROOT / ".github/workflows/linux-gcc-qualification-build.yml").read_text(encoding="utf-8"))["build"]
        self.assertEqual(hashlib.sha256(builder.encode()).hexdigest(), "898404c19987bb7ef75c32fb22c8a2d240b76396810680fd3c6637a55d219ae4")

    def test_relocated_windows_job_definitions_are_pinned(self):
        # Retain whole-job pins after moving the full Windows coverage out of CI.
        expected = {
            "changes": "7539f2dfee8a7b6603e712ed3df06a848fd0a69eb2b31c6e3d65d347ade81e91",
            # MSVC tests are split between hosted and self-hosted shards. The self-hosted jobs keep a 20G
            # compiler cache and report its use after the build.
            # The ccache report runs its setup-python call as its own single-command step, and the
            # standalone Python contracts always run in the required companion job; updated for #2419.
            "windows-msvc": "1aa0a373296c48fb819ea9d3501656924a578b6df1b83f876b1da5c24742f7f3",
            "windows-msvc-objects": "72baf0ae742ff3120986ee6b19e20304d9237b4cc185f4e97dee026fe12c735c",
            "windows-msvc-hosted-build": "1de24113f0d2c71ffe336d46a64131799081fddc2a23b859119631fa71aef558",
            "windows-msvc-hosted-tests": "216a5afc2367b49485651d9a34336a988965105f75ed72dd2b1fa0e4a278a016",
            "windows-msvc-python-contracts": "e4efb33eae204a9d047a9067107fbe27a0a43f9a19c70de2d4acdfe97b38ffde",
            "windows-ucrt64": "575c2cafa6fc952f00a7affee28b3cdab6bb2b73e62c5c192ccb3648e3e9074f",
            "windows-msvc-result": "00fc4ba40f0ce853556ba3052c26e7a9313095ae64c2ba60fe3b4d1cef1f3dc1",
            "windows-ucrt64-result": "32c46a2ac2c306ea76d9e94208b48fe24ca0df41f1ccd8e29987aac6102bc87e",
        }
        actual = jobs(self.workflows["windows-build.yml"])
        self.assertEqual(set(actual), set(expected))
        for name, digest in expected.items():
            self.assertEqual(hashlib.sha256(actual[name].encode()).hexdigest(), digest, name)

    def test_bash_uses_git_installation_and_falls_back_when_unavailable(self):
        with patch.object(shutil, "which", return_value=None):
            self.assertEqual(bash_executable(), "bash")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve(strict=True)
            with patch.object(shutil, "which", return_value=str(root / "cmd/git.exe")):
                self.assertEqual(bash_executable(), "bash")
                bash = root / "bin/bash.exe"
                bash.parent.mkdir()
                bash.touch()
                self.assertEqual(bash_executable(), str(bash.resolve()))

    def test_msvc_python_consumers_share_the_selected_runtime(self):
        def check(producer):
            blocks = steps(producer)
            selectors = [step for step in blocks if "uses: actions/setup-python@" in step]
            self.assertEqual(len(selectors), 1)
            selector = selectors[0]
            self.assertEqual(value(selector, "uses", 8),
                             "actions/setup-python@6d4fd22b20465ccc0f7354476588e8df7c9ca0e0 # v7.1.0")
            self.assertIsNone(value(selector, "if", 8))
            self.assertEqual(value(selector, "python-version", 10), "'3.14.8'")
            self.assertEqual(value(selector, "architecture", 10), "x64")
            self.assertEqual(value(selector, "check-latest", 10), "false")
            self.assertIsNone(value(selector, "cache", 10))
            runtime_id = value(selector, "id", 8)
            self.assertTrue(runtime_id)
            output = "${{ steps." + runtime_id + ".outputs.python-path }}"
            consumers = 0
            configures = 0
            for step in blocks:
                script = value(step, "run", 8) or ""
                if (value(step, "list", 10) or "").startswith("pip/"):
                    consumers += 1
                    self.assertLess(blocks.index(selector), blocks.index(step))
                    self.assertEqual(value(step, "python", 10), output)
                if "windows_runner_preflight.py" in script and "--lane native" not in script:
                    self.assertIn('& "${{ steps.python.outputs.python-path }}" -I -B', script)
                configure = re.findall(r"(?m)^cmake (?:-S |--preset )[^\n]*", script)
                commands = [line.strip() for line in script.splitlines()
                            if re.match(r'^(?:python(?:3)? |& "\$env:CI_PYTHON_EXECUTABLE" |"\$CI_PYTHON_BASH" )',
                                        line.strip())]
                if not configure and not commands:
                    continue
                consumers += 1
                configures += len(configure)
                self.assertLess(blocks.index(selector), blocks.index(step))
                self.assertEqual(value(step, "CI_PYTHON_EXECUTABLE", 10), output)
                if value(step, "shell", 8) == "bash":
                    executable = "$CI_PYTHON_EXECUTABLE"
                    prefix = '"$CI_PYTHON_BASH" '
                elif "Enter-VsDevShell " in script:
                    executable = "$env:CI_PYTHON_EXECUTABLE"
                    self.assertEqual(script.count("$pythonExecutable ="), 1)
                    self.assertTrue(script.startswith("$pythonExecutable = $env:CI_PYTHON_EXECUTABLE\n"))
                    if commands:
                        alias = "Set-Alias -Name python -Value $pythonExecutable"
                        self.assertEqual(script.count(alias), 1)
                        self.assertLess(script.rindex("Enter-VsDevShell "), script.index(alias))
                        self.assertLess(script.index(alias), script.index(commands[0]))
                    prefix = "python "
                else:
                    executable = "$env:CI_PYTHON_EXECUTABLE"
                    prefix = '& "$env:CI_PYTHON_EXECUTABLE" '
                for command in commands:
                    self.assertTrue(command.startswith(prefix), command)
                for command in configure:
                    self.assertIn('"-DPython3_EXECUTABLE=' + executable + '"', command)
                    self.assertEqual(command.count("-DPython3_EXECUTABLE="), 1)
            self.assertEqual(consumers, 8)
            self.assertEqual(configures, 4)

        producer = jobs(self.workflows["windows-build.yml"])["windows-msvc"]
        check(producer)
        # Exercise producer/configure disagreements, including the PATH reset
        # between dependency installation and native inventory generation.
        for old, new in (
                ("python-version: '3.14.8'", "python-version: '3.14'"),
                ("architecture: x64", "architecture: x86"),
                ("check-latest: false", "check-latest: true"),
                ("id: python", "if: false\n        id: python"),
                (".outputs.python-path", ".outputs.python-version"),
                (' "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', ""),
                (' "-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE"', ""),
                ("Set-Alias -Name python -Value $pythonExecutable", ""),
                ("python: ${{ steps.python.outputs.python-path }}", "python: python")):
            with self.subTest(mutation=old):
                self.assertIn(old, producer)
                with self.assertRaises(AssertionError):
                    check(producer.replace(old, new, 1))

    def test_ready_and_draft_transitions_trigger_existing_pr_routes(self):
        for filename, workflow in self.workflows.items():
            with self.subTest(workflow=filename):
                if filename == "windows-build.yml":
                    self.assertIn("  workflow_call:", workflow)
                    continue
                pr = re.split(r"\n  (?=\S)", workflow.split("  pull_request:\n", 1)[1], maxsplit=1)[0]
                self.assertEqual(
                    value(pr, "types", 4),
                    # ASan adds labeled for its ci:asan opt-in; no other PR route reads labels.
                    ("[opened, synchronize, reopened, ready_for_review, converted_to_draft, labeled]"
                     if filename == "asan.yml" else
                     "[opened, synchronize, reopened, ready_for_review, converted_to_draft]"),
                )
                self.assertEqual(value(pr, "branches", 4), "[main, devel]")

    def test_guard_runs_first_under_existing_check_name_without_draft_job_skip(self):
        for filename, job_id, check_name, job in guarded_jobs(self.workflows):
            with self.subTest(workflow=filename, job=job_id):
                self.assertEqual(value(job, "name", 4), check_name)
                self.assertEqual(value(job, "runs-on", 4), "ubuntu-24.04")
                self.assertEqual(value(job, "needs", 4),
                                 "[changes, fast-lane, asan-shard]" if job_id == "asan" else
                                 "[changes, fast-lane]" if job_id == "asan-shard" else
                                 "[changes, linux, python-contracts, anomaly-sweep]" if job_id == "linux-result" else
                                 "[changes, linux-gcc-build-4]" if job_id == "linux" else
                                 f"[changes, {job_id.removesuffix('-result')}]" if job_id.endswith("-result") else "changes")
                condition = ("!cancelled() || " + aggregate_invalid_expression(
                    "asan-shard" if job_id == "asan" else job_id.removesuffix("-result"))
                    if job_id == "asan" or job_id.endswith("-result") else "!cancelled()")
                if filename == "performance.yml" or job_id == "asan-shard":
                    condition += (
                        " && ((github.event_name == 'pull_request' && "
                        "toJSON(github.event.pull_request.draft) != 'false') || "
                        "needs.changes.outputs.needs_cpp != 'false')"
                    )
                if job_id == "asan-shard":
                    condition += (
                        " && (github.event_name != 'pull_request' || "
                        "toJSON(github.event.pull_request.draft) != 'false' || "
                        "needs.fast-lane.result == 'success')"
                    )
                if filename == "asan.yml":
                    # Pull requests run ASan only with the ci:asan label.
                    condition = "(" + ASAN_ADMISSION + ") && (" + condition + ")"
                self.assertEqual(value(job, "if", 4), ci_event_condition(condition) if filename == "ci.yml" else "${{ " + condition + " }}")
                self.assertIsNone(value(job, "continue-on-error", 4))
                guard = steps(job)[0]
                self.assertTrue(guard.startswith("      - name: Reject draft pull requests\n"))
                self.assertEqual(value(guard, "shell", 8), "bash")
                self.assertIsNone(value(guard, "if", 8))
                self.assertIsNone(value(guard, "continue-on-error", 8))
                self.assertEqual(value(guard, "CI_EVENT_NAME", 10), "${{ github.event_name }}")
                self.assertEqual(value(guard, "CI_PR_DRAFT", 10), "${{ github.event.pull_request.draft }}")
                self.assertIn("uses: actions/checkout@", steps(job)[1])

    def test_actual_guard_script_rejects_drafts_but_allows_ready_and_non_pr_events(self):
        cases = [
            ("pull_request", "true", 1),
            ("pull_request", "", 1),  # Fail closed if PR metadata is absent.
            ("pull_request", "false", 0),
            ("merge_group", "", 0),
            ("push", "", 0),
            ("schedule", "", 0),
            ("workflow_dispatch", "", 0),
        ]
        with tempfile.TemporaryDirectory() as directory:
            for filename, job_id, _, job in guarded_jobs(self.workflows):
                script = value(steps(job)[0], "run", 8)
                self.assertIsNotNone(script)
                for event, draft, expected in cases:
                    with self.subTest(workflow=filename, job=job_id, event=event, draft=draft):
                        result = run_bash_script(
                            script, flags=("-e",),
                            cwd=directory,
                            env=dict(os.environ, CI_EVENT_NAME=event, CI_PR_DRAFT=draft),
                            capture_output=True,
                            text=True, encoding="utf-8",
                            timeout=HANG_GUARD_SECONDS,
                        )
                        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                        if expected:
                            self.assertIn("::error::Draft pull requests cannot merge", result.stdout)

    def test_failed_guard_cannot_be_bypassed_by_build_or_evidence_steps(self):
        for filename, job_id, _, job in guarded_jobs(self.workflows):
            for step in steps(job)[1:]:
                with self.subTest(workflow=filename, job=job_id, step=step.splitlines()[0]):
                    condition = value(step, "if", 8) or ""
                    if (job_id == "asan" or job_id.endswith("-result")) and step.startswith("      - name: Reject invalid dependencies\n"):
                        self.assertEqual(condition, "${{ always() && (" + aggregate_invalid_expression(
                            "asan-shard" if job_id == "asan" else job_id.removesuffix("-result")) + ") }}")
                        self.assertIsNone(value(step, "continue-on-error", 8))
                        self.assertEqual(value(step, "run", 8).splitlines()[-1], "exit 1")
                        self.assertEqual(len(value(step, "run", 8).splitlines()), 2)
                        continue
                    # Ordinary steps implicitly require success(). Evidence steps
                    # using always() must explicitly exclude drafts or be manual-only.
                    if "always()" in condition:
                        self.assertTrue(
                            READY in condition or "github.event_name == 'workflow_dispatch'" in condition,
                            condition,
                        )
                    self.assertNotIn("failure()", condition)
                    self.assertNotIn("cancelled()", condition)
                    self.assertNotRegex(condition, r"!(?!=)")

    def test_unconditional_always_on_shard_build_fails_draft_policy(self):
        workflow = self.workflows["asan.yml"]
        original = jobs(workflow)["asan-shard"]
        mutated = original.replace("      - name: Build\n",
                                   "      - name: Build\n        if: always()\n", 1)
        self.assertNotEqual(mutated, original)
        case = WorkflowDraftPolicyTests("test_failed_guard_cannot_be_bypassed_by_build_or_evidence_steps")
        case.workflows = {**self.workflows, "asan.yml": workflow.replace(original, mutated, 1)}
        result = unittest.TestResult()
        case.run(result)
        self.assertEqual(len(result.errors), 0, result.errors)
        self.assertEqual(len(result.failures), 1, result.failures)
        self.assertIn("asan-shard", str(result.failures[0][0]))
        self.assertIn("Build", str(result.failures[0][0]))

    def test_other_heavy_jobs_still_skip_drafts_and_keep_routed_skips(self):
        ci = native_jobs(self.workflows)
        # Static analysis and the GNS probe follow the narrower native route.
        for job_id, route in (("gns-compile-probe", "needs_native"), ("diligent-rhi", "needs_cpp"), ("tidy-shard", "needs_native")):
            with self.subTest(job=job_id):
                self.assertEqual(value(ci[job_id], "needs", 4), "changes")
                self.assertEqual(value(ci[job_id], "if", 4),
                                 ci_event_condition(f"!cancelled() && needs.changes.outputs.{route} != 'false' && (" + READY + ")"))
        self.assertEqual(value(ci["windows-msvc"], "needs", 4), "[changes, windows-msvc-objects]")
        # The cache warm-up only saves time: the shards do not read its result.
        self.assertNotIn("needs.windows-msvc-objects.", self.workflows["windows-build.yml"])
        self.assertEqual(value(ci["windows-msvc"], "if", 4), "${{ (" + WINDOWS_GUARD + ") && (needs.changes.result == 'success' && needs.changes.outputs.head_sha != '' && !cancelled() && (needs.changes.outputs.needs_cpp != 'false' || needs.changes.outputs.needs_python != 'false') && (" + READY + ")) }}")
        self.assertEqual(value(ci["tidy"], "needs", 4), "[changes, tidy-shard]")
        self.assertEqual(value(ci["tidy"], "if", 4), ci_event_condition("(!cancelled() || " + aggregate_invalid_expression("tidy-shard") + ") && (" + READY + ")"))
        self.assertEqual(value(ci["windows-ucrt64"], "if", 4), "${{ (" + WINDOWS_GUARD + ") && (needs.changes.result == 'success' && needs.changes.outputs.head_sha != '' && !cancelled() && needs.changes.outputs.needs_cpp != 'false' && " + f"({READY}) && ({UCRT_ROUTE})" + ") }}")
        perf = jobs(self.workflows["performance.yml"])
        self.assertEqual(value(perf["server-smoke-comparison"], "if", 4), "!cancelled() && " + f"({READY}) && {SERVER_ROUTE}")
        self.assertEqual(
            value(perf["qualification-capture"], "if", 4),
            "${{ !cancelled() && needs.changes.outputs.needs_cpp != 'false' && "
            "github.event_name == 'workflow_dispatch' && inputs.qualification_capture }}",
        )
        for job in (ci["lint"], ci["public-tree"]):
            self.assertEqual(value(job, "if", 4), ci_event_condition())

    def test_asan_fast_lane_runs_exact_registered_stdlib_contracts(self):
        fast = jobs(self.workflows["asan.yml"])["fast-lane"]
        self.assertEqual(value(fast, "needs", 4), "changes")
        self.assertEqual(value(fast, "runs-on", 4), "ubuntu-24.04")
        self.assertEqual(value(fast, "timeout-minutes", 4), "5")
        self.assertIsNone(value(fast, "continue-on-error", 4))
        registered = (ROOT / "tools/ci/local_check_contracts.cmake").read_text(encoding="utf-8")
        # Both local suites are registered once per partition; the fast lane runs each complete script once.
        scripts = list(dict.fromkeys(re.findall(
            r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B "\$\{_local_check_source_dir\}/([^"\n]+)"', registered)))
        self.assertEqual(scripts, ["test_changed_tus.py", "test_offline_deps.py"])
        self.assertEqual(value(steps(fast)[1], "run", 8), "python3 -I -B tools/ci/image/runner.py select")
        commands = [value(step, "run", 8) for step in steps(fast)[2:]]
        self.assertEqual(commands, [f"python3 -I -B tools/ci/{script}" for script in scripts])
        checkout = steps(jobs(self.workflows["ci.yml"])["linux"])[1]
        self.assertEqual(value(steps(fast)[0], "uses", 8), value(checkout, "uses", 8))
        for step in steps(fast):
            self.assertIsNone(value(step, "if", 8))
            self.assertIsNone(value(step, "continue-on-error", 8))
        contracts = (ROOT / "tools/ci/contracts/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("project(LocalCheckContracts LANGUAGES NONE)", contracts)
        self.assertIn('include("${CMAKE_CURRENT_LIST_DIR}/../local_check_contracts.cmake")', contracts)

    @staticmethod
    def asan_route_condition(condition, event, draft, cpp, dependencies, cancelled=False):
        condition = asan_condition(condition)
        for key, item in (("toJSON(github.event.pull_request.draft)", draft),
                          ("github.event_name", event),
                          ("needs.changes.outputs.needs_cpp", cpp)):
            condition = condition.replace(key, repr(item))
        return evaluate_condition(condition, dependencies, cancelled=cancelled)

    def test_asan_fast_lane_gates_only_ready_native_pull_requests(self):
        blocks = jobs(self.workflows["asan.yml"])
        self.assertEqual(value(blocks["asan-shard"], "needs", 4), "[changes, fast-lane]")
        # All combinations are finite, in-memory evaluations of the actual YAML.
        for event in ("pull_request", "push", "workflow_dispatch"):
            for draft in ("false", "true", "null", "", "unknown"):
                for cpp in ("true", "false", "", "unknown"):
                    for result in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                        for cancelled in (False, True):
                            with self.subTest(event=event, draft=draft, cpp=cpp,
                                              result=result, cancelled=cancelled):
                                dependencies = {"changes": "success", "fast-lane": result}
                                ready_pr = event == "pull_request" and draft == "false"
                                routed = (event == "pull_request" and draft != "false") or cpp != "false"
                                fast_runs = self.asan_route_condition(
                                    value(blocks["fast-lane"], "if", 4), event, draft, cpp,
                                    {"changes": "success"}, cancelled)
                                self.assertEqual(fast_runs, not cancelled and ready_pr and cpp != "false")
                                shard_runs = self.asan_route_condition(
                                    value(blocks["asan-shard"], "if", 4), event, draft, cpp,
                                    dependencies, cancelled)
                                self.assertEqual(shard_runs, not cancelled and routed and
                                                 (not ready_pr or result == "success"))
        push = self.workflows["asan.yml"].split("  push:\n", 1)[1].split("  pull_request:", 1)[0]
        self.assertEqual(value(push, "branches", 4), "[main, devel]")
        self.assertIn("  workflow_dispatch:\n    inputs:\n      qualification_capture:", self.workflows["asan.yml"])

    def test_asan_aggregate_refuses_failed_fast_lane_even_with_skipped_shards(self):
        aggregate = jobs(self.workflows["asan.yml"])["asan"]
        self.assertEqual(value(aggregate, "needs", 4), "[changes, fast-lane, asan-shard]")
        refusal = next(step for step in steps(aggregate) if "name: Reject invalid dependencies\n" in step)
        route = next(step for step in steps(aggregate) if "name: Require all ASan shards to pass\n" in step)
        results = ("success", "failure", "cancelled", "skipped", "", "unknown")
        for fast in results:
            for classification in results:
                for shard in results:
                    for cancelled in (False, True):
                        with self.subTest(fast=fast, classification=classification,
                                          shard=shard, cancelled=cancelled):
                            dependencies = {"changes": classification, "fast-lane": fast, "asan-shard": shard}
                            invalid = classification != "success" or any(
                                result not in ("success", "skipped") for result in (fast, shard))
                            self.assertEqual(evaluate_condition(value(aggregate, "if", 4), dependencies,
                                                                cancelled=cancelled), not cancelled or invalid)
                            # always() must refuse even after checkout or the draft guard fails.
                            self.assertEqual(evaluate_condition(value(refusal, "if", 8), dependencies,
                                                                cancelled=cancelled, failed=True), invalid)
        with tempfile.TemporaryDirectory() as directory:
            for fast in results:
                for cpp in ("true", "false", ""):
                    with self.subTest(fast=fast, cpp=cpp):
                        dependencies = {"changes": "success", "fast-lane": fast, "asan-shard": "skipped"}
                        refuses = evaluate_condition(value(refusal, "if", 8), dependencies)
                        script = (value(refusal, "run", 8) + "\n" if refuses else "") + value(route, "run", 8)
                        process = run_bash_script(
                            script,
                            env=dict(os.environ, NEEDS_CPP=cpp, ASAN_SHARD_RESULT="skipped",
                                     CI_PATHS_RESULT="success", GITHUB_STEP_SUMMARY=(Path(directory) / "summary").as_posix()),
                            capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                        self.assertEqual(process.returncode == 0,
                                         cpp == "false" and fast in ("success", "skipped"), process.stderr)

    def test_required_check_names_stay_unchanged(self):
        for filename, names in REQUIRED_CONTEXT_JOBS.items():
            workflow = (ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
            for job_id, name in names.items():
                with self.subTest(workflow=filename, job=job_id):
                    self.assertEqual(value(jobs(workflow)[job_id], "name", 4),
                                     name)

    def test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence(self):
        workflow = self.workflows["asan.yml"]
        blocks = jobs(workflow)
        self.assertEqual(set(blocks), {"changes", "fast-lane", "asan-shard", "asan"})
        shard, aggregate = blocks["asan-shard"], blocks["asan"]
        self.assertEqual(value(shard, "name", 4), "Linux / GCC ASan shard ${{ matrix.shard }}/8")
        self.assertEqual(value(shard, "needs", 4), "[changes, fast-lane]")
        self.assertEqual(value(shard, "if", 4), "${{ (" + ASAN_ADMISSION + ") && (!cancelled() && ((github.event_name == 'pull_request' && toJSON(github.event.pull_request.draft) != 'false') || needs.changes.outputs.needs_cpp != 'false') && (github.event_name != 'pull_request' || toJSON(github.event.pull_request.draft) != 'false' || needs.fast-lane.result == 'success')) }}")
        self.assertEqual(value(shard, "runs-on", 4), "ubuntu-24.04")
        self.assertEqual(value(shard, "timeout-minutes", 4),
                         "${{ github.ref_name == 'main' && 150 || 90 }}")
        self.assertEqual(value(shard, "fail-fast", 6), "false")
        self.assertEqual(value(shard, "shard", 8), "[1, 2, 3, 4, 5, 6, 7, 8]")
        self.assertIsNone(value(shard, "continue-on-error", 4))
        self.assertEqual(steps(shard)[0], steps(aggregate)[0])
        self.assertEqual(value(aggregate, "timeout-minutes", 4), "5")
        shard_steps = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(shard)}
        aggregate_steps = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(aggregate)}
        self.assertEqual(value(shard_steps["Test"], "id", 8), "tests")
        self.assertEqual(value(shard_steps["Test"], "run", 8),
                         'ctest --preset debug-asan -LE manual --show-only=json-v1 > build/debug-asan/ctest.inventory.json\n'
                         'ctest --preset debug-asan --show-only=json-v1 > build/debug-asan/ctest.all.json\n'
                         '# Balance fixture and required-suite groups using recorded costs.\n'
                         'python3 tools/ci/ctest_shards.py plan --profile asan --shard ${{ matrix.shard }} --directory build/debug-asan --timings tools/ci/asan_timings.json --require-suite SimBudgetWorldParity. --require-suite AmbientDeterminismReceipt. --needs-heavy "$CI_NEEDS_HEAVY"\n'
                         '# Recheck the ordered roster in the same context immediately before CTest.\n'
                         'env -u WAYLAND_DISPLAY XDG_SESSION_TYPE=x11 LIBGL_ALWAYS_SOFTWARE=1 \\\n'
                         '  xvfb-run -a -s "-screen 0 1280x1024x24 -noreset" python3 tools/ci/ctest_shards.py run --profile asan --directory build/debug-asan')
        self.assertNotIn("check_ctest_junit.py", shard)
        self.assertNotIn("compare_ambient_receipts.py", shard)
        check = aggregate_steps["Merge shard JUnit and check inventory"]
        self.assertEqual(value(check, "id", 8), "tests")
        commands = value(check, "run", 8).splitlines()
        merge_command = ASAN_MERGE_COMMAND
        inventory_prefix = "python3 tools/ci/check_ctest_junit.py build/debug-asan/ctest.junit.xml --minimum-tests "
        inventory_commands = [command for command in commands if command.startswith(inventory_prefix)]
        self.assertIn(merge_command, commands)
        self.assertEqual(len(inventory_commands), 1, inventory_commands)
        inventory_command = inventory_commands[0]
        self.assertRegex(inventory_command,
                         rf'^{re.escape(inventory_prefix)}"\$minimum_tests"(?: --require-test [\w./-]+)*$')
        floor_commands = [command for command in commands if re.fullmatch(r"minimum_tests=[0-9]+", command)]
        self.assertEqual(len(floor_commands), 1, floor_commands)
        floor_command = floor_commands[0]
        self.assertGreaterEqual(int(floor_command.split("=", 1)[1]), ASAN_MINIMUM_TESTS)
        floor_index = commands.index(floor_command)
        self.assertEqual(commands[floor_index + 1:floor_index + 4], [
            'if [ "$CI_NEEDS_HEAVY" = false ]; then',
            '  minimum_tests=$((minimum_tests - 2))',
            'fi',
        ])
        self.assertLess(commands.index(merge_command), floor_index)
        self.assertLess(floor_index + 3, commands.index(inventory_command))
        self.assertEqual(sum("minimum_tests=" in command for command in commands), 2)
        required_tests = set(re.findall(r" --require-test ([\w./-]+)", inventory_command))
        self.assertLessEqual(set(ASAN_REQUIRED_TESTS), required_tests)
        self.assertLess(commands.index(merge_command), commands.index(inventory_command))
        coverage_command = "python3 tools/ci/compare_ambient_receipts.py asan=build/debug-asan/ctest.junit.xml \\"
        self.assertIn(coverage_command, commands)
        self.assertLess(commands.index(inventory_command), commands.index(coverage_command))
        coverage_index = commands.index(coverage_command)
        self.assertEqual(commands[coverage_index + 1:coverage_index + 2],
                         ["  --expect-labels asan --require-probe asan"])
        for name in ("Download shard JUnit", "Merge shard JUnit and check inventory"):
            self.assertEqual(value(aggregate_steps[name], "if", 8), "needs.asan-shard.result == 'success'")
            self.assertIsNone(value(aggregate_steps[name], "continue-on-error", 8))
        self.assertIn("actions/download-artifact@9000827ccba6bdab643e8b6fd33ac0654aef8333", aggregate)
        self.assertNotIn("merge-multiple: true", aggregate)
        upload = shard_steps["Upload shard JUnit"]
        self.assertIn("name: asan-junit-${{ github.sha }}-${{ github.run_id }}-shard-${{ matrix.shard }}", upload)
        self.assertEqual(value(upload, "overwrite", 10), "true")
        self.assertIn("build/debug-asan/ctest.inventory.json", upload)
        self.assertIn("build/debug-asan/ctest.junit.xml", upload)
        self.assertIn("build/debug-asan/qualification-shard.json", upload)
        self.assertIn("if-no-files-found: error", upload)
        diagnostics = shard_steps["Upload sanitizer evidence"]
        self.assertEqual(value(diagnostics, "name", 10),
                         "asan-test-evidence-${{ github.sha }}-${{ github.run_id }}-shard-${{ matrix.shard }}-attempt-${{ github.run_attempt }}")
        self.assertIsNone(value(diagnostics, "overwrite", 10))
        self.assertEqual(value(shard_steps["Bind manual qualification shard evidence"], "QUALIFICATION_PRODUCERS", 10),
                         "'{\"identity\":\"${{ steps.identity.outcome }}\",\"configure\":\"${{ steps.configure.outcome }}\",\"build\":\"${{ steps.build.outcome }}\",\"tests\":\"${{ steps.tests.outcome }}\"}'")
        for name in ("identity", "configure", "build", "tests"):
            self.assertIn(f"id: {name}\n", shard)
        self.assertIn('asan-shard --lane asan --expected-sha "$QUALIFICATION_EXPECTED_SHA" --shard ${{ matrix.shard }}', shard)
        self.assertIn('--asan-shards build/asan-shards', aggregate_steps["Bind manual qualification evidence"])
        self.assertEqual(value(aggregate_steps["Bind manual qualification evidence"], "QUALIFICATION_PRODUCERS", 10),
                         "'{\"tests\":\"${{ steps.tests.outcome }}\"}'")
        self.assertIn("name: qualification-asan-${{ github.sha }}-${{ github.run_id }}-${{ github.run_attempt }}", aggregate)
        self.assertIn("python3 tools/ci/test_asan_shards.py", jobs(self.workflows["ci.yml"])["public-tree"])

    def test_asan_matrix_name_and_planner_count_must_agree(self):
        spec = importlib.util.spec_from_file_location("ctest_shards", ROOT / "tools/ci/ctest_shards.py")
        planner = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(planner)
        block = jobs(self.workflows["asan.yml"])["asan-shard"]
        self.assertEqual(value(block, "shard", 8), str(list(planner.shard_ids("asan"))))
        for old, new in (("shard: [1, 2, 3, 4, 5, 6, 7, 8]", "shard: [1, 2, 3]"),
                         ("matrix.shard }}/8", "matrix.shard }}/3")):
            case = type(self)("test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence")
            case.workflows = {**self.workflows, "asan.yml": self.workflows["asan.yml"].replace(old, new)}
            result = unittest.TestResult()
            case.run(result)
            self.assertEqual(len(result.failures), 1)
            self.assertFalse(result.errors)

    def test_main_promotion_has_a_cold_cache_budget_without_changing_other_events(self):
        linux = jobs(self.workflows["ci.yml"])["linux"]
        timeout = value(linux, "timeout-minutes", 4)
        self.assertEqual(timeout,
                         "${{ (github.ref_name == 'main' || github.base_ref == 'main' || startsWith(github.head_ref, 'int/')) && 120 || 60 }}")
        # GitHub sets base_ref only for pull requests; ref_name is then the merge ref.
        runs = [("pull_request", base, "7/merge", head)
                for base in ("main", "devel", "release/v0.3.2-rc.3") for head in ("fix/int", "int/v040-batch")]
        runs += [(event, "", ref, "") for event in ("push", "workflow_dispatch", "schedule")
                 for ref in ("main", "devel", "release/v0.3.2-rc.3")]
        for (event, base, ref, head), shard in product(runs, (0, 1, 2)):
            with self.subTest(event=event, base=base, ref=ref, head=head, shard=shard):
                actual = WorkflowBaseEditPolicyTests.expression(timeout, {
                    "github.event_name": event, "github.base_ref": base, "github.ref_name": ref,
                    "github.head_ref": head, "matrix.shard": shard})
                long = "main" in (base, ref) or head.startswith("int/")
                self.assertEqual(actual, 120 if long else 60)

    def test_gcc_matrix_name_and_planner_count_must_agree(self):
        count = shards.SHARD_COUNTS["gcc"]
        block = jobs(self.workflows["ci.yml"])["linux"]
        self.assertEqual(value(block, "shard", 8), str(list(shards.shard_ids("gcc"))))
        self.assertEqual(value(block, "name", 4), f"${{{{ format('Linux / GCC shard {{0}}/{count}', matrix.shard) }}}}")
        # A matrix or job-name denominator that drifts from the planner must
        # fail the contract test that pins the Linux GCC producer.
        for old, new, test in (
                (f"shard: {list(range(1, count + 1))}", f"shard: {list(range(1, count))}",
                 "test_linux_gcc_qualification_uses_staged_build_targets_and_three_test_shards"),
                (f"GCC shard {{0}}/{count}", f"GCC shard {{0}}/{count - 1}",
                 "test_native_matrices_aggregates_limits_and_full_qualification_route")):
            self.assertIn(old, self.workflows["ci.yml"])
            case = type(self)(test)
            case.workflows = {**self.workflows, "ci.yml": self.workflows["ci.yml"].replace(old, new)}
            result = unittest.TestResult()
            case.run(result)
            self.assertEqual(len(result.failures), 1)
            self.assertFalse(result.errors)

    def test_world_anomaly_shards_compare_raw_reports_and_gate_every_seed(self):
        ci = jobs(self.workflows["ci.yml"])
        self.assertIn("anomaly-sweep", ci)
        sweep = ci["anomaly-sweep"]
        self.assertEqual(value(sweep, "needs", 4), "[changes, linux]")
        self.assertEqual(value(sweep, "fail-fast", 6), "false")
        self.assertEqual(value(sweep, "seed", 8), "[66, 145, 153]")
        self.assertIn('--seed "$SEED" --sampling-seed "$SEED" --samples-per-class 1', sweep)
        self.assertNotIn("continue-on-error", sweep)
        binary = "world-anomaly-tool-${{ github.sha }}-${{ github.run_id }}"
        self.assertIn("name: " + binary, ci["linux"])
        self.assertIn("name: " + binary, sweep)
        self.assertIn('cmp "$report" "$repeat"', sweep)
        self.assertIn("tools/world_anomaly_report.py", sweep)
        self.assertIn("--fail-on-findings", sweep)
        upload = steps(sweep)[-1]
        self.assertIn("always()", value(upload, "if", 8))
        self.assertIn("actions/upload-artifact@", upload)
        self.assertIn("${{ matrix.seed }}", value(upload, "name", 10))
        self.assertEqual(value(upload, "if-no-files-found", 10), "error")
        self.assertIn("anomaly-sweep", value(ci["linux-result"], "needs", 4))

    def test_linux_gcc_qualification_uses_staged_build_targets_and_three_test_shards(self):
        ci = jobs(self.workflows["ci.yml"])
        linux, aggregate = ci["linux"], ci["linux-result"]
        self.assertEqual(value(linux, "shard", 8), str(list(shards.shard_ids("gcc"))))
        self.assertEqual(value(linux, "needs", 4), "[changes, linux-gcc-build-4]")
        self.assertNotIn("full qualification", value(linux, "name", 4))
        self.assertEqual(value(aggregate, "name", 4), "Linux / GCC")
        for phase, previous in ((1, None), (2, 1), (3, 2), (4, 3)):
            job = ci[f"linux-gcc-build-{phase}"]
            self.assertEqual(value(job, "uses", 4), "./.github/workflows/linux-gcc-qualification-build.yml")
            self.assertEqual(value(job, "if", 4), "github.event_name == 'workflow_dispatch' && inputs.qualification_capture")
            self.assertEqual(value(job, "phase", 6), str(phase))
            self.assertEqual(value(job, "expected-sha", 6), "${{ inputs.expected_sha }}")
            self.assertEqual(value(job, "needs", 4), "changes" if phase == 1 else f"linux-gcc-build-{previous}")
            if phase > 1:
                self.assertEqual(value(job, "previous-artifact", 6),
                                 "${{ needs.linux-gcc-build-" + str(previous) + ".outputs.artifact }}")
        builder = jobs((ROOT / ".github/workflows/linux-gcc-qualification-build.yml").read_text(encoding="utf-8"))["build"]
        self.assertEqual(value(builder, "timeout-minutes", 4), "60")
        self.assertEqual(value(builder, "CCACHE_DISABLE", 6), '"1"')
        self.assertNotIn("ctest ", builder)
        self.assertNotIn("actions/cache", builder)
        for fragment in ("1) targets=(--target luminumbra_common)", "2) targets=(--target luminumbra_client)",
                         "3) targets=(--target common_tests)", "4) targets=()", "--parallel 4",
                         "tar --format=posix --null", 'git ls-files -z', 'tar -xf',
                         "--expected-sha", "-DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON"):
            self.assertIn(fragment, builder)
        named = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(linux)}
        build = value(named["Build"], "run", 8)
        qualification, routine = build.split('else\n', 1)
        self.assertNotIn("cmake --build", qualification)
        self.assertIn('test "$QUALIFICATION_BUILD_RESULT" = success', qualification)
        self.assertIn("cmake --build --preset release --parallel 4", routine)
        test = value(named["Test"], "run", 8)
        self.assertIn("ctest_shards.py plan --profile gcc --shard ${{ matrix.shard }}", test)
        self.assertNotIn("--shard 0", test)
        self.assertNotIn("--full", aggregate)
        self.assertIn('shard --lane linux-gcc', named["Bind manual qualification shard evidence"])
        self.assertIn("--shards build/gcc-shards", aggregate)
        self.assertIn("build/release/qualification-shard.json", named["Upload shard JUnit"])
        self.assertIn("qualification-linux-gcc-${{ github.sha }}-${{ github.run_id }}-${{ github.run_attempt }}", aggregate)
        self.assertIn("# The networking owner is shard 1 on routine and qualification runs.", aggregate)
        packaging = value(named["Validate dormant and enabled Linux packaging"], "run", 8)
        qualification, routine = packaging.split('else\n', 1)
        self.assertIn('cmake --build build/release --target package --parallel 4', qualification)
        self.assertIn('-DBUILD_TESTING=OFF -DENABLE_BINARY_RELEASES=ON -DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=OFF', qualification)
        self.assertNotIn('cmake --build build/package-linux', qualification)
        self.assertIn('cmake --build build/package-linux --target package --parallel 4', routine)

    def test_linux_gcc_job_headroom_is_final_and_cannot_mask_failure(self):
        linux = jobs(self.workflows["ci.yml"])["linux"]
        builder = jobs((ROOT / ".github/workflows/linux-gcc-qualification-build.yml").read_text(encoding="utf-8"))["build"]
        aggregate = jobs(self.workflows["ci.yml"])["linux-result"]
        for job in (linux, builder, aggregate):
            final = steps(job)[-1]
            self.assertEqual(final.splitlines()[0], "      - name: Check job time headroom")
            self.assertIn("always()", value(final, "if", 8))
            self.assertIsNone(value(final, "continue-on-error", 8))
            self.assertIsNone(value(job, "continue-on-error", 4))
            self.assertIn('job_headroom.py --start-file "$RUNNER_TEMP/job-start"', final)
            self.assertNotIn("|| true", final)
            self.assertIn('date +%s > "$RUNNER_TEMP/job-start"', value(steps(job)[0 if job == builder else 2], "run", 8))
        self.assertEqual(value(aggregate, "CI_JOB_TIMEOUT", 6), '"5"')
        self.assertEqual(value(aggregate, "timeout-minutes", 4), "5")
        self.assertIn('--timeout-minutes 60 --qualification true', steps(builder)[-1])
        self.assertIn('--timeout-minutes "$CI_JOB_TIMEOUT" --qualification "$CI_QUALIFICATION"', steps(linux)[-1])
        self.assertEqual(value(linux, "CI_JOB_TIMEOUT", 6), value(linux, "timeout-minutes", 4))
        self.assertEqual(value(linux, "CI_QUALIFICATION", 6),
                         "${{ github.event_name == 'workflow_dispatch' && inputs.qualification_capture }}")

    @unittest.skipIf(os.name == "nt", "Linux GNU tar and POSIX mode bits")
    def test_gcc_qualification_checkpoint_preserves_incremental_inputs(self):
        builder = jobs((ROOT / ".github/workflows/linux-gcc-qualification-build.yml").read_text(encoding="utf-8"))["build"]
        named = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(builder)}
        checkpoint = value(named["Checkpoint completed targets"], "run", 8)
        # Replace only Actions expressions; exercise the actual archive commands.
        checkpoint = re.sub(r"\$\{\{[^}]+\}\}", "test", checkpoint)
        restore = value(named["Restore build tree and source timestamps"], "run", 8)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "build/release/bin").mkdir(parents=True)
            source = root / "source.cpp"
            binary = root / "build/release/bin/common_tests"
            source.write_text("source", encoding="utf-8")
            binary.write_bytes(b"binary")
            binary.chmod(0o755)
            stamp = 1700000000123456789
            os.utime(source, ns=(stamp, stamp))
            os.utime(binary, ns=(stamp + 1234, stamp + 1234))
            stub = 'git() { printf "source.cpp\\0"; }\n'
            environment = dict(os.environ, RUNNER_TEMP=str(root), GITHUB_OUTPUT=str(root / "outputs"), PHASE="1")
            result = run_bash_script(stub + checkpoint, cwd=root, env=environment, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            (root / "gcc-checkpoint").mkdir()
            (root / "build.tar").rename(root / "gcc-checkpoint/build.tar")
            source.unlink()
            binary.unlink()
            result = run_bash_script(restore, cwd=root, env=environment, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(source.stat().st_mtime_ns, stamp)
            self.assertEqual(binary.stat().st_mtime_ns, stamp + 1234)
            self.assertEqual(binary.stat().st_mode & 0o777, 0o755)
            self.assertEqual(binary.read_bytes(), b"binary")

    def test_native_matrices_aggregates_limits_and_full_qualification_route(self):
        ci = native_jobs(self.workflows)
        matrix = "${{ github.event_name == 'workflow_dispatch' && inputs.qualification_capture && fromJSON('[0]') || fromJSON('[1,2]') }}"
        for job_id, profile, title, runner, limit, floor in (
                ("linux", "gcc", "Linux / GCC", "ubuntu-24.04",
                 "${{ (github.ref_name == 'main' || github.base_ref == 'main' || startsWith(github.head_ref, 'int/')) && 120 || 60 }}", "2340"),
                ("windows-msvc", "msvc", "Windows / MSVC", "${{ fromJSON(inputs.runner) }}", "90", "2320"),
                ("windows-ucrt64", "ucrt64", "Windows / MSYS2 UCRT64", "${{ fromJSON(inputs.runner) }}", "360", "2320")):
            with self.subTest(job=job_id):
                producer, aggregate = ci[job_id], ci[job_id + "-result"]
                self.assertEqual(value(producer, "shard", 8),
                                 str(list(shards.shard_ids("gcc"))) if profile == "gcc" else matrix)
                self.assertEqual(value(producer, "fail-fast", 6), "false")
                self.assertEqual(value(producer, "timeout-minutes", 4), limit)
                self.assertEqual(value(producer, "runs-on", 4), runner)
                if profile != "gcc":
                    self.assertIn(title + " full qualification", value(producer, "name", 4))
                self.assertIn(title + " shard {0}/" + str(shards.SHARD_COUNTS[profile]), value(producer, "name", 4))
                self.assertEqual(value(aggregate, "name", 4), title)
                self.assertEqual(windows_condition(value(aggregate, "if", 4)),
                                 "${{ (!cancelled() || " + aggregate_invalid_expression(job_id) + ") }}" if job_id.startswith("windows-") else
                                 ci_event_condition("!cancelled() || " + aggregate_invalid_expression(job_id)))
                self.assertEqual(value(aggregate, "needs", 4), "[changes, linux, python-contracts, anomaly-sweep]" if job_id == "linux" else
                                 "[changes, windows-msvc, windows-msvc-hosted-build, windows-msvc-hosted-tests, windows-msvc-python-contracts]" if job_id == "windows-msvc" else f"[changes, {job_id}]")
                self.assertEqual(value(aggregate, "timeout-minutes", 4), "5")
                self.assertEqual(self.workflows["windows-build.yml" if job_id.startswith("windows-") else "ci.yml"].count("    name: " + title + "\n"), 1)
                self.assertIsNone(value(producer, "continue-on-error", 4))
                self.assertIsNone(value(aggregate, "continue-on-error", 4))
                for command in ("plan", "run"):
                    self.assertIn(f"ctest_shards.py {command} --profile {profile}", producer)
                self.assertIn("ctest --preset release -LE manual --show-only=json-v1", producer)
                self.assertIn("ctest --preset release --show-only=json-v1", producer)
                self.assertIn("--require-suite SimBudgetWorldParity. --require-suite AmbientDeterminismReceipt.", producer)
                gate = next(step for step in steps(aggregate) if "name: Require expected producers and route\n" in step)
                self.assertEqual(value(gate, "SHARD_RESULT", 10), "${{ needs." + job_id + ".result }}")
                for key, expression in (("NEEDS_CPP", "needs.changes.outputs.needs_cpp"),
                                        ("CI_EVENT", "github.event_name"),
                                        ("CI_DRAFT", "github.event.pull_request.draft")):
                    self.assertEqual(value(gate, key, 10),
                                     "${{ " + expression + " }}")
                self.assertEqual(value(gate, "CI_PATHS_RESULT", 10), "${{ needs.changes.result }}")
                self.assertIn('--classification "$CI_PATHS_RESULT"', gate)
                self.assertEqual(value(gate, "CI_CANCELLED", 10), '"false"')
                self.assertIn('ctest_shards.py gate --result "$SHARD_RESULT" --cpp "$NEEDS_CPP"', gate)
                self.assertIn('--cancelled "$CI_CANCELLED" --event "$CI_EVENT" --draft "$CI_DRAFT"', gate)
                merge = next(step for step in steps(aggregate) if "name: Merge shard JUnit and check inventory\n" in step)
                self.assertIn(f"ctest_shards.py merge --profile {profile}", merge)
                self.assertIn('--needs-heavy "$CI_NEEDS_HEAVY" --reason "$CI_HEAVY_REASON"', merge)
                check = ("tools/ci/check_ctest_junit.py build/release/ctest.junit.xml"
                         " --minimum-tests " + floor)
                for name in ASAN_REQUIRED_TESTS:
                    check += " --require-test " + name
                commands = value(merge, "run", 8).splitlines()
                floor_index = commands.index("minimum_tests=" + floor)
                self.assertEqual(commands[floor_index + 1:floor_index + 4], [
                    'if [ "$CI_NEEDS_HEAVY" = false ]; then',
                    '  minimum_tests=$((minimum_tests - 2))',
                    'fi',
                ])
                self.assertEqual(sum("minimum_tests=" in command for command in commands), 2)
                selected_check = "python3 " + check.replace(floor, '"$minimum_tests"', 1)
                self.assertIn(selected_check, commands)
                merge_index = next(index for index, command in enumerate(commands)
                                   if "ctest_shards.py merge --profile " + profile in command)
                self.assertLess(merge_index, floor_index)
                self.assertLess(floor_index + 3, commands.index(selected_check))
                test_name = "Configure, build, and test" if profile == "msvc" else "Test"
                test = next(step for step in steps(producer) if "name: " + test_name + "\n" in step)
                full_check = ("if (${{ matrix.shard }} -eq 0) {\n  python " + check + "\n}"
                              if profile == "msvc" else
                              "if [ '${{ matrix.shard }}' = 0 ]; then\n  " +
                              ("python3 " if profile == "gcc" else "python ") + check + "\nfi")
                if profile == "gcc":
                    self.assertNotIn("check_ctest_junit.py", value(test, "run", 8))
                else:
                    self.assertIn(full_check, value(test, "run", 8))
                    self.assertEqual(value(test, "run", 8).count("check_ctest_junit.py"), 1)
                self.assertEqual(value(merge, "run", 8).count("check_ctest_junit.py"), 1)
                if profile == "gcc":
                    self.assertNotIn("--full", merge)
                elif profile == "msvc":
                    # Qualification merges its one full shard; every other run merges both lanes.
                    script = value(merge, "run", 8)
                    qualification, split = script.split("\nelse\n", 1)
                    split = split.split("\nfi\n", 1)[0]
                    self.assertIn('if [ "$CI_QUALIFICATION" = true ]; then\n', qualification)
                    self.assertRegex(qualification, r"ctest_shards\.py merge --profile msvc [^;]*--full")
                    self.assertNotIn("windows_split.py", qualification)
                    self.assertNotIn("ctest_shards.py", split)
                    self.assertIn("windows_split.py merge --self-hosted build/msvc-shards "
                                  "--hosted build/msvc-hosted-shards", split)
                else:
                    self.assertIn('if [ "$CI_QUALIFICATION" = true ]; then full=(--full); fi', merge)
                    self.assertIn('"${full[@]}"', merge)
                self.assertNotIn("merge-multiple: true", aggregate)
                self.assertNotIn("actions/cache", aggregate)


    def test_heavy_policy_inputs_reach_every_producer_and_required_aggregate(self):
        for filename, producers, aggregates in (
                ("ci.yml", ("linux",), ("linux-result",)),
                ("windows-build.yml", ("windows-msvc", "windows-ucrt64"),
                 ("windows-msvc-result", "windows-ucrt64-result")),
                ("asan.yml", ("asan-shard",), ("asan",))):
            blocks = jobs(self.workflows[filename])
            classifier = blocks["changes"]
            for key in ("needs_heavy", "heavy_reason"):
                self.assertIn(key + ": ${{ steps.paths.outputs." + key + " }}", classifier)
            for job_id in (*producers, *aggregates):
                with self.subTest(workflow=filename, job=job_id):
                    job = blocks[job_id]
                    self.assertEqual(value(job.split("    steps:\n", 1)[0], "CI_NEEDS_HEAVY", 6), "${{ needs.changes.outputs.needs_heavy }}")
                    self.assertEqual(value(job.split("    steps:\n", 1)[0], "CI_HEAVY_REASON", 6), "${{ needs.changes.outputs.heavy_reason }}")
                    variable = "$env:CI_NEEDS_HEAVY" if job_id == "windows-msvc" else "$CI_NEEDS_HEAVY"
                    self.assertIn('--needs-heavy "' + variable + '"', job)
                    self.assertNotIn("--selection light", job)
                    if job_id in aggregates:
                        self.assertIn("ctest_shards.py merge", job)
                        merge = next(step for step in steps(job) if "name: Merge shard JUnit and check inventory" in step)
                        self.assertIsNone(value(merge, "continue-on-error", 8))
                        upload = next(step for step in steps(job) if "name: Upload merged JUnit" in step)
                        self.assertIn("ctest.junit.selection.json", upload)
                        self.assertEqual(value(upload, "retention-days", 10), "30")

    def test_bootstrap_pins_full_events_main_prs_and_missing_or_invalid_outputs(self):
        fallback = {"needs_cpp": "true", "needs_python": "true", "needs_heavy": "true",
                    "heavy_reason": "classification_uncertain"}
        light = {"needs_cpp": "true", "needs_python": "false", "needs_heavy": "false",
                 "heavy_reason": "reviewed_presentation_or_docs"}
        # Even an exempt diff or a base classifier asking for light cannot
        # downgrade a merged tip, manual run, or a main-bound PR.
        cases = [
            ("push", "main", light, True), ("push", "devel", light, True),
            ("workflow_dispatch", "devel", light, True),
            ("pull_request", "main", light, True), ("pull_request", "", light, True),
            ("pull_request", "devel", light, False),
            ("pull_request", "devel", {"needs_cpp": "false", "needs_python": "false"}, True),
            ("pull_request", "devel", {**light, "needs_heavy": ""}, True),
            ("pull_request", "devel", {**light, "needs_heavy": "0"}, True),
            ("pull_request", "devel", {**light, "heavy_reason": "unreviewed"}, True),
            ("pull_request", "devel", {**light, "needs_cpp": "false", "needs_heavy": "true"}, True),
        ]
        cases = [(*case, "owner/repo", "owner/repo") for case in cases]
        cases.extend(("pull_request", "devel", light, True, repo, head_repo)
                     for repo, head_repo in (("", ""), ("owner/repo", ""),
                                             ("", "owner/repo"), ("owner/repo", "fork/repo")))
        for filename in ("ci.yml", "asan.yml", "performance.yml", "ucrt-attribution.yml"):
            classifier = jobs((ROOT / ".github/workflows" / filename).read_text(encoding="utf-8"))["changes"]
            step = next(step for step in steps(classifier) if value(step, "id", 8) == "paths")
            queue = filename in ("ci.yml", "performance.yml")
            self.assertEqual(value(step, "CI_BASE_REF", 10),
                             "${{ github.event.merge_group.base_ref == 'refs/heads/devel' && 'devel' || github.base_ref }}"
                             if queue else "${{ github.base_ref }}")
            script = value(step, "run", 8)
            self.assertIn('git show "$CI_BASE_SHA:tools/ci/ci_paths.py"', script)
            self.assertNotIn("git fetch", script)
            queue_cases = [("merge_group", base, light, full, "owner/repo", "owner/repo")
                           for base, full in (("devel", False), ("main", True), ("", True))]
            for event, base_ref, outputs, full, repo, head_repo in cases + (queue_cases if queue else []):
                with self.subTest(workflow=filename, event=event, base_ref=base_ref, outputs=outputs), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory).resolve(strict=True)
                    fixtures = (
                        'git() { case "$1" in\n'
                        'diff) return 0;;\nshow) cat "$FAKE_BASE_SCRIPT";;\n'
                        '*) return 1;;\nesac; }\n'
                        'python3() { "$FAKE_PYTHON" -I -B "$@"; }\n'
                    )
                    base = root / "base.py"
                    content = "".join(key + "=" + val + "\n" for key, val in outputs.items())
                    base.write_text("import os\nfrom pathlib import Path\n"
                                    "Path(os.environ['GITHUB_OUTPUT']).write_text(" + repr(content) + ", encoding='utf-8')\n", encoding="utf-8")
                    output = root / "output"
                    # Stale temporary evidence must not survive a base script
                    # which emits no value on this run.
                    (root / "classified-paths.txt").write_text(content, encoding="utf-8")
                    env = dict(os.environ,
                               CI_EVENT=event, CI_BASE_REF=base_ref, CI_BASE_SHA="base", CI_HEAD_SHA="head",
                               CI_REPOSITORY=repo, CI_HEAD_REPOSITORY=head_repo,
                               RUNNER_TEMP=root.as_posix(), GITHUB_WORKSPACE=root.as_posix(),
                               GITHUB_OUTPUT=output.as_posix(), FAKE_BASE_SCRIPT=base.as_posix(),
                               FAKE_PYTHON=Path(sys.executable).as_posix())
                    result = run_bash_script(fixtures + script,
                                            env=env, capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    actual = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
                    self.assertEqual(actual, fallback if full else light)

    def test_ucrt64_producer_and_aggregate_enable_main_push_and_manual_routes(self):
        blocks = jobs(self.workflows["windows-build.yml"])
        expression = UCRT_ROUTE.replace("||", "or").replace("&&", "and")
        for event in ("schedule", "workflow_dispatch", "pull_request", "push"):
            for ref in ("refs/heads/main", "refs/heads/devel", "refs/heads/feature", "refs/tags/v1"):
                actual = expression.replace("github.event_name", repr(event)).replace("github.ref", repr(ref))
                self.assertEqual(eval(actual, {"__builtins__": {}}), event != "push" or ref == "refs/heads/main")
        self.assertIn("(" + UCRT_ROUTE + ")", value(blocks["windows-ucrt64"], "if", 4))
        aggregate = next(step for step in steps(blocks["windows-ucrt64-result"])
                         if "name: Require expected producers and route" in step)
        self.assertIn("(" + UCRT_ROUTE + ")", value(aggregate, "CI_ENABLED", 10))
        self.assertEqual(value(blocks["windows-ucrt64"], "timeout-minutes", 4), "360")

    def test_windows_python_selection_is_exact_and_precedes_every_consumer(self):
        ci = native_jobs(self.workflows)
        for job_id in ("windows-msvc", "windows-ucrt64"):
            with self.subTest(job=job_id):
                producer = ci[job_id]
                selected = [step for step in steps(producer) if "uses: actions/setup-python@" in step]
                self.assertEqual(len(selected), 1)
                setup = selected[0]
                self.assertEqual(value(setup, "uses", 8),
                                 "actions/setup-python@6d4fd22b20465ccc0f7354476588e8df7c9ca0e0 # v7.1.0")
                self.assertEqual(value(setup, "id", 8), "python")
                self.assertEqual(dict(re.findall(r"^          ([\w-]+): (.*)$", setup, re.MULTILINE)), {
                    "python-version": "'3.14.8'", "architecture": "x64", "check-latest": "false",
                    "allow-prereleases": "false", "freethreaded": "false", "update-environment": "true",
                })
                # Default success propagation must cover both shards and shard 0;
                # an unavailable runtime cannot fall through to CMake discovery.
                self.assertIsNone(value(setup, "if", 8))
                self.assertIsNone(value(setup, "continue-on-error", 8))
                self.assertIsNone(value(setup, "env", 8))
                for step in steps(producer):
                    script = value(step, "run", 8) or ""
                    if re.search(r"\b(?:python|python3|cmake)\b", script):
                        self.assertLess(producer.index(setup), producer.index(step))
                self.assertEqual(value(producer, "shard", 8),
                                 "${{ github.event_name == 'workflow_dispatch' && inputs.qualification_capture "
                                 "&& fromJSON('[0]') || fromJSON('[1,2]') }}")

    def test_windows_test_temp_policy_matches_before_every_test_consumer(self):
        ci = native_jobs(self.workflows)
        policies = []
        for job_id in ("windows-msvc", "windows-ucrt64"):
            producer = ci[job_id]
            ordered = steps(producer)
            policy = next((step for step in ordered
                           if step.startswith("      - name: Select test temporary directory\n")), None)
            self.assertIsNotNone(policy, job_id)
            self.assertEqual(value(policy, "shell", 8), "pwsh")
            self.assertIsNone(value(policy, "if", 8))
            self.assertIsNone(value(policy, "continue-on-error", 8))
            script = value(policy, "run", 8)
            self.assertIn("$ErrorActionPreference = 'Stop'", script)
            self.assertIn("[Environment]::GetFolderPath('LocalApplicationData')", script)
            self.assertIn("Join-Path $localData 'Temp/Luminumbra-tests'", script)
            self.assertIn("New-Item -ItemType Directory -Force -Path $testTemp", script)
            self.assertIn("foreach ($variable in 'WINDOWS_TEST_TEMP', 'TMPDIR', 'TMP', 'TEMP')", script)
            self.assertIn('"$variable=$testTemp" >> $env:GITHUB_ENV', script)
            policies.append(script)
            # Set the policy before Bash/MSYS2 starts or any tests execute.
            consumers = [step for step in ordered if any(fragment in (value(step, "run", 8) or "")
                         for fragment in ("ctest ", "ci_paths.py python-tests"))
                         or "uses: msys2/setup-msys2@" in step]
            self.assertTrue(consumers)
            for consumer in consumers:
                self.assertLess(ordered.index(policy), ordered.index(consumer))
        self.assertEqual(*policies)
        ucrt_test = next(step for step in steps(ci["windows-ucrt64"])
                         if step.startswith("      - name: Test\n"))
        script = value(ucrt_test, "run", 8)
        rebind = 'export TMPDIR="$WINDOWS_TEST_TEMP" TMP="$WINDOWS_TEST_TEMP" TEMP="$WINDOWS_TEST_TEMP"'
        guard = ': "${WINDOWS_TEST_TEMP:?missing test temporary directory}"'
        self.assertIn(guard, script)
        self.assertIn(rebind, script)
        self.assertLess(script.index(guard), script.index(rebind))
        self.assertLess(script.index(rebind), script.index("ctest "))
        # Tests run MSYS2 git on a Git for Windows checkout; without one refresh
        # before CTest, the first test status re-hashes the tree inside its timeout.
        refresh = "git status --porcelain --untracked-files=no > /dev/null"
        self.assertIn(refresh, script)
        self.assertLess(script.index(refresh), script.index("ctest "))
        prefix = script.split("# Deploy the staged Mesa3D", 1)[0]
        for temporary in ("C:/Users/RUNNER~1/AppData/Local/Temp/Luminumbra-tests",
                          "C:/Users/Runner Account/AppData/Local/Temp/Luminumbra-tests", "", None):
            with self.subTest(temporary=temporary):
                environment = dict(os.environ, TMPDIR="D:/msys64/tmp", TMP="D:/msys64/tmp",
                                   TEMP="D:/msys64/tmp")
                environment.pop("WINDOWS_TEST_TEMP", None)
                if temporary is not None:
                    environment["WINDOWS_TEST_TEMP"] = temporary
                process = run_bash_script(prefix + 'printf "%s\\n" "$TMPDIR" "$TMP" "$TEMP"',
                                          env=environment, capture_output=True, text=True, encoding="utf-8",
                                          timeout=HANG_GUARD_SECONDS)
                if temporary:
                    self.assertEqual(process.returncode, 0, process.stderr)
                    self.assertEqual(process.stdout.splitlines(), [
                        "CTest temporary directory: " + temporary, temporary, temporary, temporary])
                else:
                    self.assertNotEqual(process.returncode, 0)
                    self.assertEqual(process.stdout, "")

    def test_windows_job_caps_cover_measured_shards_without_assuming_temp_speedup(self):
        ci = native_jobs(self.workflows)
        # Full MSVC shard: 4151 entries, including serial/slot-reserving tools.
        msvc_work = 4159.03
        msvc_elapsed = 1742.69
        # UCRT ended after 3019 entries. Match names, not compiler-specific indices.
        matched_msvc, matched_ucrt = 1446.93, 13891.88
        ratio = matched_ucrt / matched_msvc
        # Suite ratios for observed suites, aggregate ratio for unseen suites,
        # project the remaining MSVC entries to 26088.21 seconds of UCRT work.
        ucrt_work = matched_ucrt + 26088.21
        for profile, work, serial_reserve, setup in (
                ("msvc", msvc_work, msvc_elapsed - msvc_work / 4, 18 * 60),
                ("ucrt64", ucrt_work, (msvc_elapsed - msvc_work / 4) * ratio, 26 * 60)):
            with self.subTest(profile=profile):
                # These budgets cover the measured two-shard plan at four workers;
                # changing either requires new timing evidence and a new budget.
                self.assertEqual(shards.SHARD_COUNTS[profile], 2)
                self.assertEqual(shards.PROFILES[profile][1], 4)
                planned_minutes = (work / 4 + serial_reserve + setup) / 60
                limit = int(value(ci["windows-" + profile], "timeout-minutes", 4))
                self.assertGreaterEqual(limit, planned_minutes * 1.15)

    def test_windows_cmake_discovery_binds_the_selected_python_on_every_route(self):
        ci = native_jobs(self.workflows)
        expected = {
            ("windows-msvc", "Run registered local-check deadlines"): (1, "bash", None),
            ("windows-msvc", "Configure, build, and test"): (
                1, "pwsh", "${{ needs.changes.outputs.needs_cpp != 'false' }}"),
            ("windows-msvc", "Validate dormant and enabled Windows packaging"): (
                2, "pwsh", "${{ needs.changes.outputs.needs_cpp != 'false' && matrix.shard != 2 && "
                "(github.ref_name == 'main' || github.base_ref == 'main') }}"),
            ("windows-ucrt64", "Configure"): (1, "msys2 {0}", None),
        }
        actual = {}
        for job_id in ("windows-msvc", "windows-ucrt64"):
            for step in steps(ci[job_id]):
                commands = re.findall(r"^cmake (?:--preset|-S) .*$", value(step, "run", 8) or "", re.MULTILINE)
                if not commands:
                    continue
                name = step.splitlines()[0].removeprefix("      - name: ")
                with self.subTest(job=job_id, step=name):
                    actual[job_id, name] = (len(commands), value(step, "shell", 8), value(step, "if", 8))
                    self.assertEqual(value(step, "CI_PYTHON_EXECUTABLE", 10),
                                     "${{ steps.python.outputs.python-path }}")
                    self.assertEqual(step.count("        env:\n"), 1)
                    self.assertIsNone(value(step, "continue-on-error", 8))
                    variable = ("$env:CI_PYTHON_EXECUTABLE" if value(step, "shell", 8) == "pwsh"
                                else "$CI_PYTHON_EXECUTABLE")
                    for command in commands:
                        self.assertEqual(command.count("-DPython3_EXECUTABLE="), 1)
                        self.assertIn('"-DPython3_EXECUTABLE=' + variable + '"', command)
        self.assertEqual(actual, expected)

    def test_windows_bash_configure_preserves_python_path_as_one_literal_argument(self):
        ci = native_jobs(self.workflows)
        for job_id, name in (("windows-msvc", "Run registered local-check deadlines"),
                             ("windows-ucrt64", "Configure")):
            step = next(step for step in steps(ci[job_id]) if step.startswith("      - name: " + name + "\n"))
            command, = re.findall(r"^cmake (?:--preset|-S) .*$", value(step, "run", 8), re.MULTILINE)
            self.assertIn("-DPython3_EXECUTABLE=", command)
            # Execute only argument transport into a shell function. Neither
            # CMake nor a Windows interpreter is executed by this lexical check.
            script = 'cmake() { printf "%s\\0" "$@"; };\n' + command
            for path in ("C:/hostedtoolcache/windows/Python/3.14.8/x64/python.exe",
                         r"D:\Python runtime\3.14.8\python.exe",
                         "C:/PROGRA~1/Python/python.exe", "C:/Python $literal; value/python.exe"):
                with self.subTest(job=job_id, path=path), tempfile.TemporaryDirectory() as directory:
                    result = run_bash_script(script, flags=("-e",),
                                            cwd=directory, env=dict(os.environ, CI_PYTHON_EXECUTABLE=path),
                                            capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")
                    arguments = result.stdout.split("\0")[:-1]
                    self.assertEqual([arg for arg in arguments if arg.startswith("-DPython3_EXECUTABLE=")],
                                     ["-DPython3_EXECUTABLE=" + path])

    def test_native_cache_writers_and_attempt_specific_retained_evidence(self):
        ci = native_jobs(self.workflows)
        for job_id, profile in (("linux", "gcc"), ("windows-msvc", "msvc"), ("windows-ucrt64", "ucrt64")):
            producer, aggregate = ci[job_id], ci[job_id + "-result"]
            producer_steps = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(producer)}
            if profile == "gcc":
                for step in ("Clean compiler cache before saving", "Save compiler cache"):
                    condition = value(producer_steps[step], "if", 8)
                    self.assertTrue(condition.startswith("${{ matrix.shard == 1 && "))
                    # Only devel and main pushes save; pull requests restore the base
                    # branch's cache read-only, so the budget holds one copy per branch.
                    self.assertIn("(always() && (github.event_name != 'pull_request' || github.event.pull_request.draft == false) && "
                                  "github.event_name == 'push' && (github.ref == 'refs/heads/main' || "
                                  "github.ref == 'refs/heads/devel') && ", condition)
                    self.assertNotIn("github.event_name == 'pull_request'", condition)
                    self.assertIn("steps.compiler-cache.outputs.cache-hit != 'true'", condition)
                self.assertNotIn("matrix.shard", producer_steps["Restore compiler cache"])
            else:
                self.assertNotIn("actions/cache", producer)
                self.assertIn("$env:LOCALAPPDATA", producer_steps["Locate compiler cache"])
                self.assertIn("ccache --cleanup", producer_steps["Clean compiler cache on disk"])
            upload = producer_steps["Upload shard JUnit"]
            self.assertEqual(value(upload, "retention-days", 10), "30")
            self.assertEqual(value(upload, "if-no-files-found", 10), "error")
            self.assertEqual(value(upload, "path", 10).splitlines(), [
                "build/release/ctest.junit.xml", "build/release/ctest.inventory.json", "build/release/ctest.partition.json",
                *(["build/release/qualification-shard.json", "build/release/ctest-discovery.json", "build/release/netsoak.junit.xml"] if profile == "gcc" else [])])
            head = "github.sha" if profile == "gcc" else "needs.changes.outputs.head_sha"
            self.assertEqual(value(upload, "name", 10), profile + "-junit-${{ " + head + " }}-${{ github.run_id }}-shard-${{ matrix.shard }}-attempt-${{ github.run_attempt }}")
            self.assertIn("pattern: " + profile + "-junit-${{ " + head + " }}-${{ github.run_id }}-shard-*-attempt-*", aggregate)
            self.assertIn("--attempt ${{ github.run_attempt }}", aggregate)
        self.assertIn("cache: false", ci["windows-ucrt64"])

    def test_gcc_preserves_prefab_netsoak_packaging_and_diagnostics(self):
        linux = jobs(self.workflows["ci.yml"])["linux"]
        self.assertIn("-DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON", linux)
        self.assertIn("--require-suite PrefabRuntimeTest. --require-suite PrefabDigest.", linux)
        prefab = next(step for step in steps(linux) if "name: Qualify installed prefab runtime\n" in step)
        self.assertIn("steps.tests.outputs.prefab == 'true'", value(prefab, "if", 8))
        self.assertIn("--ctest-report build/release/ctest.junit.xml", prefab)
        netsoak = next(step for step in steps(linux) if "name: Test over-the-wire networking\n" in step)
        # NetSoak runs on the networking owner, shard 1, and nowhere else.
        self.assertIn("matrix.shard == 1", value(netsoak, "if", 8))
        self.assertNotIn("matrix.shard !=", value(netsoak, "if", 8))
        self.assertIn("-R '^NetSoak$'", netsoak)
        self.assertIn("--parallel 1 --output-junit netsoak.junit.xml", netsoak)
        for text in ("build/package-off", "build/package-linux", "build/release/Testing/Temporary",
                     "build/release/test-artifacts", "include-hidden-files: true"):
            self.assertIn(text, linux)
        self.assertIn("python3 -I -B tools/ci/test_ctest_shards.py", jobs(self.workflows["ci.yml"])["public-tree"])

    def test_acceptance_execution_uses_verified_union_and_retains_networking_evidence(self):
        # Hosted shards discover these unchanged labels from the engine CTest
        # inventory. Recovery belongs to the same disjoint partition roster.
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        registrations = re.findall(
            r'add_test\(\s*NAME (AcceptanceMatrixContract\d*)\s+COMMAND(.*?)\)', cmake, re.S)
        spec = importlib.util.spec_from_file_location("acceptance_roster", ROOT / "tools/ci/test_check_acceptance_matrix.py")
        acceptance = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(acceptance)
        self.assertEqual(len(registrations), acceptance._CONTRACT_PARTITIONS)
        self.assertEqual({int(re.search(r'--contract-partition ([0-9]+)', command)[1])
                          for _, command in registrations}, set(range(acceptance._CONTRACT_PARTITIONS)))
        self.assertNotIn("NAME AcceptanceRecoveryContract", cmake)
        for name, command in registrations:
            self.assertIn('ci/test_check_acceptance_matrix.py', command)
            self.assertRegex(cmake, rf'set_tests_properties\({name}\s+PROPERTIES LABELS "hygiene;tools" TIMEOUT 30\)')
        ci = native_jobs(self.workflows)
        producer, aggregate = ci["linux"], ci["linux-result"]
        self.assertNotIn("check_acceptance_matrix.py", producer)
        self.assertIn("ctest --preset release --show-only=json-v1 > build/release/ctest-discovery.json", producer)
        named = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(aggregate)}
        check = named["Check acceptance matrix CTest execution"]
        self.assertLess(aggregate.index("name: Merge shard JUnit and check inventory\n"),
                        aggregate.index("name: Check acceptance matrix CTest execution\n"))
        self.assertEqual(value(check, "if", 8),
                         "needs.linux.result == 'success' && needs.changes.outputs.needs_cpp != 'false'")
        self.assertIsNone(value(check, "continue-on-error", 8))
        self.assertEqual(value(check, "CI_QUALIFICATION", 10),
                         "${{ github.event_name == 'workflow_dispatch' && inputs.qualification_capture }}")
        script = value(check, "run", 8)
        prepare, command = script.split("python3 tools/ci/check_acceptance_matrix.py", 1)
        self.assertEqual(" ".join(command.replace("\\\n", "").split()),
                         "--junit build/release/ctest.junit.xml --junit build/release/netsoak.junit.xml "
                         "--discovery build/release/ctest-discovery.json --ci-context "
                         "--execution-receipt build/release/test-artifacts/acceptance-execution.json "
                         '--preparation-receipt-file "$RUNNER_TEMP/acceptance-preparation-custody.json"')
        upload = named["Upload merged JUnit"]
        self.assertEqual(value(upload, "if", 8),
                         "always() && needs.linux.result == 'success' && "
                         "needs.changes.outputs.needs_cpp != 'false' && (" + READY + ")")
        self.assertEqual(value(upload, "path", 10).splitlines(), [
            "build/release/ctest.junit.xml", "build/release/ctest.junit.selection.json",
            "build/release/ctest-discovery.json",
            "build/release/netsoak.junit.xml", "build/release/test-artifacts/acceptance-execution.json"])
        self.assertEqual(value(upload, "retention-days", 10), "30")
        public = ci["public-tree"]
        self.assertIn("python3 tools/ci/test_check_acceptance_matrix.py", public)
        self.assertIn("python3 tools/ci/check_acceptance_matrix.py --write-doc build/acceptance-matrix.md --check-doc build/acceptance-matrix.md", public)
        document_upload = {step.splitlines()[0].removeprefix("      - name: "): step
                           for step in steps(public)}["Upload acceptance matrix"]
        self.assertEqual(value(document_upload, "name", 10), "acceptance-matrix")
        self.assertEqual(value(document_upload, "path", 10), "build/acceptance-matrix.md")
        self.assertEqual(value(document_upload, "if-no-files-found", 10), "error")
        self.assertNotIn("--check-doc docs/acceptance-matrix.md", public)
        # Run the actual evidence-selection script for both execution routes.
        for full, owner in (("false", 1), ("true", 1)):
            for missing in (None, "ctest-discovery.json", "netsoak.junit.xml"):
                with self.subTest(full=full, missing=missing), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory).resolve(strict=True)
                    (root / "build/release").mkdir(parents=True)
                    source = root / f"build/gcc-shards/shard-{owner}"
                    source.mkdir(parents=True)
                    for filename in ("ctest-discovery.json", "netsoak.junit.xml"):
                        if filename != missing:
                            (source / filename).write_text(f"owner-{owner}-{filename}", encoding="utf-8")
                    result = run_bash_script(
                        prepare,
                        cwd=root, env=dict(os.environ, CI_QUALIFICATION=full),
                        capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode == 0, missing is None, result.stderr)
                    if missing is None:
                        for filename in ("ctest-discovery.json", "netsoak.junit.xml"):
                            self.assertEqual((root / "build/release" / filename).read_bytes(),
                                             (source / filename).read_bytes())

    def test_ci_and_asan_bash_scripts_parse_without_executing_native_commands(self):
        workflows = {**self.workflows, "linux-gcc-qualification-build.yml":
                     (ROOT / ".github/workflows/linux-gcc-qualification-build.yml").read_text(encoding="utf-8")}
        for filename in ("ci.yml", "asan.yml", "windows-build.yml", "linux-gcc-qualification-build.yml"):
            for job_id, job in jobs(workflows[filename]).items():
                windows = filename == "windows-build.yml" and not job_id.endswith("-result")
                for step in steps(job):
                    script = value(step, "run", 8)
                    shell = value(step, "shell", 8) or ("pwsh" if windows else "bash")
                    if script is None or not shell.startswith(("bash", "msys2")):
                        continue
                    script = re.sub(r"\$\{\{.*?\}\}", "1", script)
                    with self.subTest(workflow=filename, job=job_id, step=step.splitlines()[0]):
                        result = run_bash_script(script, flags=("-n",),
                                                capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                        self.assertEqual(result.returncode, 0, result.stderr)

    def test_inventory_floors_only_defer_the_reviewed_two_cases_in_every_profile(self):
        for filename, job, directory, floor in (
                ("asan.yml", "asan", "build/debug-asan", 2320),
                ("ci.yml", "linux-result", "build/release", 2340),
                ("windows-build.yml", "windows-msvc-result", "build/release", 2320),
                ("windows-build.yml", "windows-ucrt64-result", "build/release", 2320)):
            aggregate = jobs(self.workflows[filename])[job]
            step = next(step for step in steps(aggregate) if "name: Merge shard JUnit and check inventory\n" in step)
            commands = value(step, "run", 8).splitlines()
            start = next(index for index, command in enumerate(commands) if command.startswith("minimum_tests="))
            end = next(index for index, command in enumerate(commands) if command.startswith("python3 tools/ci/check_ctest_junit.py"))
            script = "\n".join(commands[start:end + 1])
            for needs_heavy in ("false", "true", "", "False", "0", "unknown"):
                with self.subTest(job=job, needs_heavy=needs_heavy):
                    result = run_bash_script(
                        'python3() { printf "%s\\n" "$@"; }\n' + script,
                        env=dict(os.environ, CI_NEEDS_HEAVY=needs_heavy), capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    arguments = result.stdout.splitlines()
                    expected = str(floor - 2 if needs_heavy == "false" else floor)
                    self.assertEqual(arguments[:4], ["tools/ci/check_ctest_junit.py", directory + "/ctest.junit.xml",
                                                     "--minimum-tests", expected])
                    for name in ASAN_REQUIRED_TESTS:
                        self.assertIn(name, arguments)

    def test_asan_aggregate_reports_timings_drift_warn_only_after_the_merged_upload(self):
        aggregate = jobs(self.workflows["asan.yml"])["asan"]
        named = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(aggregate)}
        drift = named["Report ASan timings drift (warn-only)"]
        self.assertEqual(value(drift, "if", 8), "needs.asan-shard.result == 'success'")
        self.assertEqual(value(drift, "continue-on-error", 8), "true")
        self.assertEqual(
            value(drift, "run", 8),
            "python3 tools/ci/ctest_shards.py drift --junit build/debug-asan/ctest.junit.xml "
            '--timings tools/ci/asan_timings.json --needs-heavy "$CI_NEEDS_HEAVY"')
        self.assertLess(aggregate.index("name: Merge shard JUnit and check inventory\n"),
                        aggregate.index("name: Report ASan timings drift (warn-only)\n"))
        self.assertLess(aggregate.index("name: Upload merged JUnit\n"),
                        aggregate.index("name: Report ASan timings drift (warn-only)\n"))

    def test_asan_aggregate_rejects_changed_selection_or_floor_setup(self):
        workflow = self.workflows["asan.yml"]
        setup = "          minimum_tests=2320\n"
        for original, replacement in (
            (setup, ""),
            (setup, setup.replace("minimum_tests=", "# minimum_tests=")),
            (setup, setup.replace("2320", "unknown")),
            ('if [ "$CI_NEEDS_HEAVY" = false ]; then', 'if [ "$CI_NEEDS_HEAVY" != true ]; then'),
            ("minimum_tests - 2", "minimum_tests - 3"),
            ("minimum_tests - 2", "minimum_tests - 1"),
            (' --needs-heavy "$CI_NEEDS_HEAVY" --reason "$CI_HEAVY_REASON"', ""),
        ):
            with self.subTest(original=original, replacement=replacement):
                mutated = workflow.replace(original, replacement, 1)
                self.assertNotEqual(mutated, workflow)
                case = WorkflowDraftPolicyTests("test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence")
                case.workflows = {**self.workflows, "asan.yml": mutated}
                result = unittest.TestResult()
                case.run(result)
                self.assertEqual(len(result.errors), 0, result.errors)
                self.assertEqual(len(result.failures), 1, result.failures)

    def test_asan_aggregate_requires_inventory_floor_after_merge(self):
        workflow = self.workflows["asan.yml"]
        merge = "          " + ASAN_MERGE_COMMAND + "\n"
        inventory = next(line for line in workflow.splitlines(keepends=True)
                         if line.startswith("          python3 tools/ci/check_ctest_junit.py "
                                            "build/debug-asan/ctest.junit.xml --minimum-tests "))
        for mutation in ("removed", "lowered", "commented", "before-merge"):
            with self.subTest(mutation=mutation):
                replacement = {
                    "removed": "",
                    "lowered": inventory,
                    "commented": inventory.replace("python3", "# python3", 1),
                    "before-merge": "",
                }[mutation]
                mutated = workflow.replace(inventory, replacement, 1)
                if mutation == "lowered":
                    mutated = re.sub(r"(?m)^          minimum_tests=[0-9]+$",
                                     f"          minimum_tests={ASAN_MINIMUM_TESTS - 1}", mutated, count=1)
                if mutation == "before-merge":
                    mutated = mutated.replace(merge, inventory + merge, 1)
                self.assertNotEqual(mutated, workflow)
                case = WorkflowDraftPolicyTests(
                    "test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence")
                case.workflows = {**self.workflows, "asan.yml": mutated}
                result = unittest.TestResult()
                case.run(result)
                self.assertEqual(len(result.errors), 0, result.errors)
                self.assertEqual(len(result.failures), 1, result.failures)

    def test_asan_aggregate_accepts_stronger_inventory_checks_after_merge(self):
        workflow = self.workflows["asan.yml"]
        for floor in (ASAN_MINIMUM_TESTS, ASAN_MINIMUM_TESTS + 1):
            with self.subTest(floor=floor):
                strengthened, count = re.subn(
                    r"(?m)^          minimum_tests=[0-9]+$",
                    f"          minimum_tests={floor}", workflow,
                )
                self.assertEqual(count, 1)
                strengthened, count = re.subn(
                    r'(?m)^(          python3 tools/ci/check_ctest_junit.py '
                    r'build/debug-asan/ctest.junit.xml --minimum-tests "\$minimum_tests"[^\n]*)$',
                    r"\g<1> --require-test AmbientDeterminismReceipt.EmitsConstructorAndEvolvedHashes"
                    " --require-test AmbientInputBounds.UnpaddedTwoElementInputFaultsAtActiveIsa",
                    strengthened,
                )
                self.assertEqual(count, 1)
                for method in (
                    "test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence",
                    "test_asan_aggregate_requires_inventory_floor_after_merge",
                ):
                    case = WorkflowDraftPolicyTests(method)
                    case.workflows = {**self.workflows, "asan.yml": strengthened}
                    result = unittest.TestResult()
                    case.run(result)
                    self.assertTrue(result.wasSuccessful(), result.errors + result.failures)

    def test_asan_aggregate_rejects_removed_or_replaced_required_tests(self):
        workflow = self.workflows["asan.yml"]
        mutations = []
        for index, name in enumerate(ASAN_REQUIRED_TESTS):
            argument = f" --require-test {name}"
            self.assertIn(argument, workflow)
            mutations.extend((
                (f"removed-{name}", workflow.replace(argument, "", 1)),
                (f"replaced-{name}", workflow.replace(
                    argument, " --require-test AmbientDeterminismReceipt.EmitsConstructorAndEvolvedHashes", 1)),
                (f"duplicated-instead-of-{name}", workflow.replace(
                    argument, f" --require-test {ASAN_REQUIRED_TESTS[(index + 1) % len(ASAN_REQUIRED_TESTS)]}", 1)),
            ))
        mutations.append(("removed-all", re.sub(r" --require-test [\w./-]+", "", workflow)))
        for mutation, mutated in mutations:
            with self.subTest(mutation=mutation):
                self.assertNotEqual(mutated, workflow)
                case = WorkflowDraftPolicyTests(
                    "test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence")
                case.workflows = {**self.workflows, "asan.yml": mutated}
                result = unittest.TestResult()
                case.run(result)
                self.assertEqual(len(result.errors), 0, result.errors)
                self.assertEqual(len(result.failures), 1, result.failures)
                self.assertIn("not less than or equal", result.failures[0][1])

    def test_asan_aggregate_rejects_invalid_inventory_and_coverage_commands(self):
        workflow = self.workflows["asan.yml"]
        inventory = next(line for line in workflow.splitlines(keepends=True)
                         if line.startswith("          python3 tools/ci/check_ctest_junit.py "
                                            "build/debug-asan/ctest.junit.xml --minimum-tests "))
        coverage = ('          python3 tools/ci/compare_ambient_receipts.py '
                    'asan=build/debug-asan/ctest.junit.xml \\\n'
                    '            --expect-labels asan --require-probe asan\n')
        for mutation, original, replacement in (
            ("missing-floor", inventory, inventory.replace(' --minimum-tests "$minimum_tests"', "")),
            ("invalid-floor", inventory, inventory.replace('--minimum-tests "$minimum_tests"', "--minimum-tests unknown")),
            ("ignored-failure", inventory, inventory.rstrip() + " || true\n"),
            ("partial-report", inventory, inventory.replace("build/debug-asan/", "build/asan-shards/shard-1/")),
            ("empty-required-test", inventory, inventory.rstrip() + " --require-test\n"),
            ("missing-coverage", coverage, ""),
            ("commented-coverage", coverage, coverage.replace("python3", "# python3", 1)),
            ("missing-probe", coverage, coverage.replace(" --require-probe asan", "")),
            ("missing-coverage-options", coverage,
             coverage.replace("            --expect-labels asan --require-probe asan\n", "")),
            ("coverage-before-floor", coverage, ""),
        ):
            with self.subTest(mutation=mutation):
                mutated = workflow.replace(original, replacement, 1)
                if mutation == "coverage-before-floor":
                    mutated = mutated.replace(inventory, coverage + inventory, 1)
                self.assertNotEqual(mutated, workflow)
                case = WorkflowDraftPolicyTests(
                    "test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence")
                case.workflows = {**self.workflows, "asan.yml": mutated}
                result = unittest.TestResult()
                case.run(result)
                self.assertEqual(len(result.errors), 0, result.errors)
                self.assertEqual(len(result.failures), 1, result.failures)

    def assert_asan_rerun_artifacts(self, rerun_shards):
        blocks = jobs(self.workflows["asan.yml"])
        upload = next(step for step in steps(blocks["asan-shard"])
                      if step.startswith("      - name: Upload shard JUnit\n"))
        download = next(step for step in steps(blocks["asan"])
                        if step.startswith("      - name: Download shard JUnit\n"))
        merge = next(step for step in steps(blocks["asan"])
                     if step.startswith("      - name: Merge shard JUnit and check inventory\n"))

        def render(text, attempt, shard=""):
            for key, item in (("github.sha", "a" * 40), ("github.run_id", "10"),
                              ("github.run_attempt", str(attempt)), ("matrix.shard", str(shard))):
                text = text.replace("${{ " + key + " }}", item)
            self.assertNotIn("${{", text)
            return text

        # Model the artifact store across attempts using the actual workflow names.
        artifacts = {}
        for attempt, producers in ((1, (1, 2, 3)), (2, rerun_shards)):
            for shard in producers:
                name = render(value(upload, "name", 10), attempt, shard)
                if name in artifacts:
                    self.assertEqual(value(upload, "overwrite", 10), "true")
                artifacts[name] = (attempt, shard)
        artifacts["asan-junit-foreign-10-shard-1"] = (1, 1)
        artifacts["asan-junit-" + "a" * 40 + "-9-shard-2"] = (1, 2)
        selected = {name: producer for name, producer in artifacts.items()
                    if fnmatch.fnmatchcase(name, render(value(download, "pattern", 10), 2))}
        self.assertEqual(len(selected), 3, selected)
        self.assertEqual(sorted(selected.values(), key=lambda item: item[1]),
                         [(2 if shard in rerun_shards else 1, shard) for shard in (1, 2, 3)])
        script = render(value(merge, "run", 8), 2)
        for name, (_, shard) in selected.items():
            self.assertIn(f'mv "{name}" "build/asan-shards/shard-{shard}"',
                          script.replace("$shard", str(shard)).replace("$source", name))
        prepare = script.split(ASAN_MERGE_COMMAND, 1)[0]
        self.assertNotIn("ctest_shards.py", prepare)
        for omitted in (None, 3):
            with self.subTest(omitted=omitted), tempfile.TemporaryDirectory() as directory:
                root = Path(directory).resolve(strict=True)
                for name, (attempt, shard) in selected.items():
                    if shard != omitted:
                        source = root / "build/asan-shards" / name
                        source.mkdir(parents=True)
                        (source / "producer").write_text(str(attempt), encoding="utf-8")
                result = run_bash_script(
                    prepare,
                    cwd=root, capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 0, result.stderr)
                for _, (attempt, shard) in selected.items():
                    producer = root / f"build/asan-shards/shard-{shard}/producer"
                    self.assertEqual(producer.exists(), shard != omitted)
                    if shard != omitted:
                        self.assertEqual(producer.read_text(encoding="utf-8"), str(attempt))
        self.assertEqual(value(download, "if", 8), "needs.asan-shard.result == 'success'")

    def test_asan_aggregate_only_rerun_downloads_all_original_shards(self):
        self.assert_asan_rerun_artifacts(())

    def test_asan_single_shard_rerun_downloads_latest_and_unchanged_shards(self):
        self.assert_asan_rerun_artifacts((3,))

    def test_asan_rerun_evidence_retained_for_full_30_day_window(self):
        shard = jobs(self.workflows["asan.yml"])["asan-shard"]
        upload = next(step for step in steps(shard)
                      if step.startswith("      - name: Upload shard JUnit\n"))
        self.assertEqual(value(upload, "retention-days", 10), "30")
        # Keep the recovery artifact limited to reports/receipts, excluding
        # binaries, compiler caches and the separate bulky diagnostic bundle.
        self.assertEqual(value(upload, "path", 10).splitlines(), [
            "build/debug-asan/ctest.junit.xml",
            "build/debug-asan/ctest.inventory.json",
            "build/debug-asan/ctest.partition.json",
            "build/debug-asan/qualification-shard.json",
        ])

    def test_aggregate_status_conditions_use_valid_contexts(self):
        # jobs.<id>.if and jobs.<id>.steps.if permit status functions and needs;
        # env/with/run do not permit status functions (checked separately).
        for filename, workflow in self.workflows.items():
            for job_id, job in jobs(workflow).items():
                if "name: Reject invalid dependencies" not in job:
                    continue
                declared = set(value(job, "needs", 4).strip("[]").split(", "))
                for block, indent in [(job, 4)] + [(step, 8) for step in steps(job)]:
                    condition = value(block, "if", indent)
                    if condition is None:
                        continue
                    with self.subTest(workflow=filename, job=job_id, condition=condition):
                        self.assertLessEqual(set(re.findall(r"needs\.([\w-]+)\.", condition)), declared)
                        functions = set(re.findall(r"\b(\w+)\(", asan_condition(windows_condition(condition))))
                        self.assertLessEqual(functions, {"always", "cancelled", "failure", "success"})
                        self.assertNotIn("steps.", value(job, "if", 4))

    def test_aggregates_cancel_at_each_phase_and_fail_invalid_dependencies(self):
        aggregates = [("asan-shard", jobs(self.workflows["asan.yml"])["asan"])]
        ci = native_jobs(self.workflows)
        aggregates += [(producer, ci[producer + "-result"])
                       for producer in ("linux", "windows-msvc", "windows-ucrt64")]
        aggregates.append(("tidy-shard", ci["tidy"]))
        for producer, aggregate in aggregates:
            condition = windows_condition(value(aggregate, "if", 4)).replace(READY, "True")
            refusal = next(step for step in steps(aggregate)
                           if step.startswith("      - name: Reject invalid dependencies\n"))
            self.assertIsNone(value(refusal, "continue-on-error", 8))
            for classification in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                for result in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                    dependencies = {"changes": classification, producer: result}
                    if producer == "linux":
                        dependencies["python-contracts"] = "success"
                        dependencies["anomaly-sweep"] = "success"
                    if producer == "windows-msvc":
                        dependencies.update(MSVC_COMPANIONS)
                    if producer == "asan-shard":
                        dependencies["fast-lane"] = "success"
                    invalid = classification != "success" or result not in ("success", "skipped")
                    for cancelled in (False, True):
                        with self.subTest(producer=producer, classification=classification,
                                          result=result, cancelled=cancelled):
                            admitted = evaluate_condition(condition, dependencies, cancelled=cancelled)
                            self.assertEqual(admitted, not cancelled or invalid)
                            # Kept-running jobs have not received job cancellation:
                            # cancelled() at step level is false, despite workflow cancellation.
                            for earlier_step_failed in (False, True):
                                refuses = evaluate_condition(value(refusal, "if", 8), dependencies,
                                                             failed=earlier_step_failed)
                                self.assertEqual(refuses, invalid)
                            if admitted and invalid:
                                process = run_bash_script(
                                    value(refusal, "run", 8), flags=("-e",),
                                    capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                                self.assertNotEqual(process.returncode, 0)
            # Re-evaluate admission after each actual step, including download,
            # validation and uploads. A completed early guard offers no protection.
            for result in ("success", "skipped"):
                dependencies = {"changes": "success", producer: result}
                if producer == "linux":
                    dependencies["python-contracts"] = "success"
                    dependencies["anomaly-sweep"] = "success"
                if producer == "windows-msvc":
                    dependencies.update(MSVC_COMPANIONS)
                if producer == "asan-shard":
                    dependencies["fast-lane"] = "success"
                self.assertTrue(evaluate_condition(condition, dependencies))
                for phase in steps(aggregate):
                    with self.subTest(producer=producer, phase=phase.splitlines()[0], result=result):
                        self.assertFalse(evaluate_condition(condition, dependencies, cancelled=True))

    def test_native_aggregates_preserve_route_checks(self):
        cases = [
            (result, cpp, "pull_request", "false", "false", "true", result == "success")
            for result in ("success", "failure", "cancelled", "skipped", "", "unknown")
            for cpp in ("true", "false", "")
        ]
        cases.extend([
            ("success", "true", "pull_request", "true", "false", "true", False),
            ("success", "true", "pull_request", "", "false", "true", False),
            ("success", "true", "pull_request", "unknown", "false", "true", False),
            ("success", "true", "push", "", "false", "true", True),
            ("success", "true", "workflow_dispatch", "", "true", "true", True),
            ("success", "false", "workflow_dispatch", "", "true", "true", False),
            ("skipped", "false", "push", "", "false", "false", True),
            ("success", "true", "push", "", "false", "false", False),
            ("", "false", "push", "", "false", "false", False),
            ("unknown", "false", "push", "", "false", "false", False),
        ])
        ci = native_jobs(self.workflows)
        with tempfile.TemporaryDirectory() as directory:
            for job in ("linux-result", "windows-msvc-result", "windows-ucrt64-result"):
                aggregate_steps = steps(ci[job])
                refusal = next(step for step in aggregate_steps if step.startswith("      - name: Reject invalid dependencies\n"))
                gate = aggregate_steps[aggregate_steps.index(refusal) + 1]
                self.assertTrue(refusal.startswith("      - name: Reject invalid dependencies\n"))
                self.assertEqual(value(refusal, "if", 8), "${{ always() && (" + aggregate_invalid_expression(job.removesuffix("-result")) + ") }}")
                self.assertIsNone(value(refusal, "continue-on-error", 8))
                self.assertTrue(gate.startswith("      - name: Require expected producers and route\n"))
                self.assertIsNone(value(gate, "if", 8))
                self.assertIsNone(value(gate, "continue-on-error", 8))
                refusal_script, gate_script = value(refusal, "run", 8), value(gate, "run", 8)
                self.assertIsNotNone(refusal_script)
                self.assertIsNotNone(gate_script)
                # Only this grid may overlap, using case-local launch inputs.
                environment = tuple(os.environ.items())

                def route_cases():
                    index = 0
                    for classification in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                        for result, cpp, event, draft, qualification, enabled, accepted in cases:
                            script = 'python3() { "$POLICY_PYTHON" -I -B "$@"; }\n'
                            script += (refusal_script + "\n" if classification != "success" or result not in ("success", "skipped") else "") + gate_script
                            path = write_bash_script(Path(directory) / f"route-{job}-{index}.sh", script)
                            yield PolicyRouteCase(
                                (classification, result, cpp, event, draft, qualification, enabled), accepted,
                                (BASH, "--noprofile", "--norc", "-e", "-o", "pipefail", path),
                                str(ROOT),
                                tuple(dict(environment, POLICY_PYTHON=Path(sys.executable).as_posix(),
                                           CI_PATHS_RESULT=classification, CI_CANCELLED="false", SHARD_RESULT=result, NEEDS_CPP=cpp, CI_EVENT=event, CI_DRAFT=draft,
                                           CI_QUALIFICATION=qualification, CI_ENABLED=enabled,
                                           GITHUB_STEP_SUMMARY=(Path(directory) / f"summary-{job}-{index}").as_posix()).items()),
                            )
                            index += 1

                with closing(policy_route_results(route_cases(), getattr(self, "route_case_workers", 1))) as results:
                    for case, future in results:
                        classification, result, cpp, event, draft, qualification, enabled = case.parameters
                        accepted = case.accepted
                        with self.subTest(job=job, classification=classification, result=result, cpp=cpp,
                                          event=event, draft=draft, qualification=qualification, enabled=enabled):
                            process = future.result()
                            self.assertEqual(process.returncode == 0, accepted and classification == "success",
                                             process.stdout + process.stderr)
                            if classification != "success" or result not in ("success", "skipped"):
                                self.assertIn("Aggregate dependencies did not pass", process.stderr)

    def test_asan_aggregate_accepts_only_success_or_the_original_path_skip(self):
        aggregate = jobs(self.workflows["asan.yml"])["asan"]
        step = next(step for step in steps(aggregate) if step.splitlines()[0].removeprefix("      - name: ") == "Require all ASan shards to pass")
        self.assertEqual(value(step, "ASAN_SHARD_RESULT", 10), "${{ needs.asan-shard.result }}")
        self.assertEqual(value(step, "CI_PATHS_RESULT", 10), "${{ needs.changes.result }}")
        self.assertEqual(value(step, "NEEDS_CPP", 10), "${{ needs.changes.outputs.needs_cpp }}")
        self.assertIsNone(value(step, "ASAN_CANCELLED", 10))
        self.assertEqual(value(step, "if", 8), "always() && (" + READY + ")")
        self.assertIsNone(value(step, "continue-on-error", 8))
        self.check_asan_aggregate_results(value(step, "run", 8))

    def check_asan_aggregate_results(self, script):
        aggregate = jobs(self.workflows["asan.yml"])["asan"]
        refusal = next(step for step in steps(aggregate)
                       if step.startswith("      - name: Reject invalid dependencies\n"))
        self.assertEqual(value(refusal, "if", 8), "${{ always() && (" + aggregate_invalid_expression("asan-shard") + ") }}")
        self.assertIsNone(value(refusal, "continue-on-error", 8))
        refusal_script = value(refusal, "run", 8)
        self.assertIsNotNone(refusal_script)
        with tempfile.TemporaryDirectory() as directory:
            for classification in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                for cancelled in (False, True):
                    for cpp in ("true", "false", ""):
                        for result in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                            with self.subTest(cancelled=cancelled, classification=classification,
                                              cpp=cpp, result=result):
                                dependencies = {"changes": classification, "asan-shard": result,
                                                "fast-lane": "success"}
                                admitted = evaluate_condition(value(aggregate, "if", 4), dependencies,
                                                              cancelled=cancelled)
                                if not admitted:
                                    self.assertTrue(cancelled)
                                    self.assertEqual(classification, "success")
                                    self.assertIn(result, ("success", "skipped"))
                                    continue
                                refuses = evaluate_condition(value(refusal, "if", 8), dependencies, failed=False)
                                process = run_bash_script(
                                    (refusal_script + "\n" if refuses else "") + script,
                                    env=dict(os.environ, NEEDS_CPP=cpp, ASAN_SHARD_RESULT=result,
                                             CI_PATHS_RESULT=classification,
                                             GITHUB_STEP_SUMMARY=(Path(directory) / "summary").as_posix()),
                                    capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS,
                                )
                                accepted = not cancelled and classification == "success" and (
                                    result == "success" or (classification == "success" and
                                                            cpp == "false" and result == "skipped"))
                                self.assertEqual(process.returncode == 0, accepted, process.stdout + process.stderr)
                                if cancelled:
                                    self.assertIn("Aggregate dependencies did not pass", process.stderr)

    def test_native_aggregates_refuse_invalid_dependencies_before_the_route_gate(self):
        ci = native_jobs(self.workflows)
        for job in ("linux-result", "windows-msvc-result", "windows-ucrt64-result"):
            with self.subTest(job=job):
                aggregate = ci[job]
                refusal = next(step for step in steps(aggregate)
                               if step.startswith("      - name: Reject invalid dependencies\n"))
                gate = next(step for step in steps(aggregate)
                            if step.startswith("      - name: Require expected producers and route\n"))
                self.assertEqual(value(refusal, "if", 8), "${{ always() && (" + aggregate_invalid_expression(job.removesuffix("-result")) + ") }}")
                self.assertIsNone(value(refusal, "continue-on-error", 8))
                self.assertIsNone(value(gate, "if", 8))
                self.assertIsNone(value(gate, "continue-on-error", 8))
                self.assertLess(aggregate.index(refusal), aggregate.index(gate))
                result = run_bash_script(
                    value(refusal, "run", 8), capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Aggregate dependencies did not pass", result.stderr)

    def test_ucrt64_configure_disables_pch_and_keeps_debug_information_level(self):
        job = native_jobs(self.workflows)["windows-ucrt64"]
        configure, = [step for step in steps(job) if step.startswith("      - name: Configure\n")]
        self.assertEqual(value(configure, "run", 8),
                         'cmake --preset release -DCMAKE_C_COMPILER_LAUNCHER=ccache '
                         '"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE" -C scratch/offline-init.cmake '
                         '-DCMAKE_CXX_COMPILER_LAUNCHER=ccache '
                         '-DCMAKE_C_FLAGS=-g1 -DCMAKE_CXX_FLAGS=-g1 '
                         '-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON')

    def test_ucrt_cache_guards_keep_saves_on_trusted_pushes_and_bypass_captures(self):
        job = jobs(self.workflows["windows-build.yml"])["windows-ucrt64"]
        named = {step.splitlines()[0].removeprefix("      - name: "): step for step in steps(job)}
        trusted_push = (
            "github.event_name == 'push' && "
            "(github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel')"
        )
        capture = "github.event_name == 'workflow_dispatch' && inputs.qualification_capture"
        self.assertEqual(value(named["Set up MSYS2 UCRT64"], "cache", 10), "false")
        disable = named["Disable compiler cache for qualification captures"]
        self.assertEqual(value(disable, "if", 8), capture)
        self.assertIn('CCACHE_DISABLE=1', value(disable, "run", 8))
        self.assertNotIn("actions/cache", job)
        self.assertIn("$env:LOCALAPPDATA", named["Locate compiler cache"])
        cleanup = named["Clean compiler cache on disk"]
        self.assertEqual(value(cleanup, "if", 8),
                         "${{ matrix.shard == 1 && always() && !(" + capture + ") }}")
        self.assertEqual(value(cleanup, "run", 8), "ccache --cleanup || true")

    def test_concurrency_keeps_pr_cancellation_and_batches_only_devel_pushes(self):
        group = (
            "${{ github.event_name == 'workflow_dispatch' && "
            "format('{0}-manual-{1}', github.workflow, github.run_id) || "
            "github.event_name == 'push' && github.ref == 'refs/heads/main' && "
            "format('{0}-{1}-{2}-{3}', github.workflow, github.ref, github.sha, github.run_id) || "
            "github.event_name == 'push' && github.ref == 'refs/heads/devel' && "
            "format('{0}-{1}-push', github.workflow, github.ref) || "
            "format('{0}-{1}', github.workflow, github.ref) }}"
        )
        cancellation = "${{ github.event_name != 'push' && github.event_name != 'workflow_dispatch' }}"
        workflows = {key: val for key, val in self.workflows.items() if key != "windows-build.yml"}
        workflows["ucrt-attribution.yml"] = (
            ROOT / ".github/workflows/ucrt-attribution.yml"
        ).read_text(encoding="utf-8")
        for filename, workflow in workflows.items():
            with self.subTest(workflow=filename):
                expected_group = group
                expected_cancellation = cancellation
                if filename == "ci.yml":
                    expected_group = group.replace("${{ ", "${{ (github.event_name == 'pull_request' && "
                                                   "github.event.action == 'edited' && !github.event.changes.base) && "
                                                   "format('{0}-metadata-{1}', github.workflow, github.run_id) || ", 1)
                    expected_cancellation = cancellation.replace(
                        "${{ ", "${{ !(github.event_name == 'pull_request' && github.event.action == 'edited' && "
                        "!github.event.changes.base) && ", 1)
                if filename == "asan.yml":
                    # Unrelated label events run alone and cannot cancel an admitted ci:asan run.
                    expected_group = group.replace("${{ ", "${{ github.event_name == 'pull_request' && "
                                                   "github.event.action == 'labeled' && github.event.label.name != 'ci:asan' && "
                                                   "format('{0}-label-{1}', github.workflow, github.run_id) || ", 1)
                if filename in ("ci.yml", "performance.yml", "docs.yml"):
                    expected_group = expected_group.replace(
                        "${{ ", "${{ github.event_name == 'merge_group' && "
                        "format('{0}-queue-{1}', github.workflow, github.sha) || ", 1)
                    expected_cancellation = expected_cancellation.replace(
                        "${{ ", "${{ github.event_name != 'merge_group' && ", 1)
                self.assertEqual(value(workflow, "group", 2), expected_group)
                self.assertEqual(value(workflow, "cancel-in-progress", 2), expected_cancellation)

    def test_policy_suite_is_part_of_cheap_inventory_check(self):
        inventory = jobs(self.workflows["ci.yml"])["public-tree"]
        self.assertIn("python3 tools/ci/test_workflow_policy.py", inventory)

    def test_public_tree_provisions_python_dependencies_for_item_admission(self):
        inventory = jobs(self.workflows["ci.yml"])["public-tree"]
        self.assertIn("python3 -I -B tools/assets/check_item_index.py --repository .", inventory)
        job_steps = steps(inventory)
        named = {value(step, "- name", 6): step for step in job_steps}
        self.assertIn("Install Python dependencies", named)
        install = named["Install Python dependencies"]
        self.assertEqual(value(install, "if", 8), "env.CI_TOOLCHAIN_IMAGE == ''")
        self.assertEqual(value(install, "uses", 8), "./tools/ci/packages")
        self.assertEqual(value(install, "list", 10), "apt/python.txt")
        self.assertLess(job_steps.index(named["Select pinned Linux toolchain"]),
                        job_steps.index(install))
        self.assertLess(job_steps.index(install),
                        job_steps.index(named["Validate publishable tree"]))
        packages = (ROOT / "tools/ci/packages/apt/python.txt").read_text(encoding="utf-8").split()
        self.assertIn("python3-numpy", packages)

    def test_docs_job_lints_client_command_lines_for_hidden_window(self):
        # Docs-only pull requests skip the Python lane; the required doxygen job runs on all of them.
        doxygen = jobs((ROOT / ".github/workflows/docs.yml").read_text(encoding="utf-8"))["doxygen"]
        self.assertIn("python3 -I -B tools/ci/check_client_hidden_window.py", doxygen)

    def test_freeze_audit_comment_is_identical_in_every_workflow(self):
        expected = {
            "ci.yml", "asan.yml", "performance.yml", "docs.yml",
            "game-assets.yml", "blender-authoring.yml", "ucrt-attribution.yml",
        }
        comments = {}
        for path in (ROOT / ".github/workflows").glob("*.yml"):
            workflow = path.read_text(encoding="utf-8")
            matches = re.findall(
                r"^  # The campaign freeze audit[^\n]*\n(?:  #[^\n]*\n)*?"
                r"(?=  # Main pushes)", workflow, re.MULTILINE,
            )
            with self.subTest(workflow=path.name):
                if path.name in expected:
                    self.assertEqual(len(matches), 1)
                if matches:
                    self.assertEqual(len(matches), 1)
                    comments[path.name] = matches[0]
        self.assertEqual(set(comments), expected)
        self.assertEqual(len(set(comments.values())), 1, comments)


class WorkflowRequiredAggregatePolicyTests(WorkflowPolicyFixture, unittest.TestCase):
    def test_required_aggregates_cancel_running_jobs_but_fail_cancelled_dependencies(self):
        # At job level cancelled() reads workflow cancellation. At step level
        # it reads the current job status, which can still be successful while
        # the server re-evaluates the job's condition during artifact download.
        # Read both conditions from the workflow and never treat a job skip as
        # an acceptable substitute for an explicit dependency refusal.
        aggregates = (("asan.yml", "asan", "asan-shard"),
                      ("ci.yml", "tidy", "tidy-shard"),
                      ("ci.yml", "linux-result", "linux"),
                      ("windows-build.yml", "windows-msvc-result", "windows-msvc"),
                      ("windows-build.yml", "windows-ucrt64-result", "windows-ucrt64"))
        self.check_required_aggregates(aggregates)

    def check_required_aggregates(self, aggregates):
        results = ("success", "failure", "cancelled", "skipped", "", "unknown")
        for filename, job_id, shard_id in aggregates:
            aggregate = jobs(self.workflows[filename])[job_id]
            self.assertEqual(value(aggregate, "needs", 4),
                             "[changes, fast-lane, asan-shard]" if shard_id == "asan-shard"
                             else "[changes, linux, python-contracts, anomaly-sweep]" if shard_id == "linux"
                             else "[changes, windows-msvc, windows-msvc-hosted-build, windows-msvc-hosted-tests, windows-msvc-python-contracts]" if shard_id == "windows-msvc"
                             else f"[changes, {shard_id}]")
            self.assertIsNone(value(aggregate, "continue-on-error", 4))
            refusal = next(step for step in steps(aggregate)
                           if step.startswith("      - name: Reject invalid dependencies\n"))
            self.assertIsNone(value(refusal, "continue-on-error", 8))
            # This must be an unconditional failure whenever the refusal runs.
            process = run_bash_script(
                value(refusal, "run", 8), capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS,
            )
            self.assertNotEqual(process.returncode, 0, process.stdout + process.stderr)
            for cancelled in (False, True):
                for changes in results:
                    for shard in results:
                        with self.subTest(job=job_id, cancelled=cancelled, changes=changes, shard=shard):
                            dependency_invalid = changes != "success" or shard not in ("success", "skipped")
                            # Ready PRs and pushes retain their existing routing.
                            for event in ("pull_request", "push", "workflow_dispatch"):
                                self.assertEqual(
                                    self.aggregate_condition(value(aggregate, "if", 4), shard_id,
                                                             cancelled, changes, shard, event),
                                    not cancelled or dependency_invalid,
                                )
                            # Even if the current job is still successful, any
                            # invalid dependency must run the failure step.
                            for job_cancelled in (False, True):
                                self.assertEqual(
                                    self.aggregate_condition(value(refusal, "if", 8), shard_id,
                                                             job_cancelled, changes, shard, step=True),
                                    dependency_invalid,
                                )

    @staticmethod
    def aggregate_condition(expression, shard_id, cancelled, changes, shard, event="pull_request", step=False):
        expression = asan_condition(windows_condition(expression)).removeprefix("${{ ").removesuffix(" }}")
        status = {"always": True, "cancelled": cancelled,
                  "success": not cancelled and (step or changes == shard == "success"),
                  "failure": not step and "failure" in (changes, shard)}
        rendered, count = re.subn(r"\b(always|cancelled|success|failure)\(\)",
                                 lambda match: str(status[match[1]]), expression)
        for key, item in (("needs.changes.result", changes), (f"needs.{shard_id}.result", shard),
                          ("needs.fast-lane.result", "success"),
                          ("needs.python-contracts.result", "success"),
                          ("needs.anomaly-sweep.result", "success"), ("needs.changes.outputs.needs_cpp", "true"),
                          ("needs.changes.outputs.needs_native", "true"),
                          ("needs.windows-msvc-python-contracts.result", "success"),
                          ("needs.windows-msvc-hosted-build.result", "success"),
                          ("needs.windows-msvc-hosted-tests.result", "success"),
                          ("github.event_name", event), ("github.event.pull_request.draft", False)):
            rendered = rendered.replace(key, repr(item))
        rendered = re.sub(r"!(?!=)", "not ", rendered.replace("false", "False"))
        rendered = rendered.replace("&&", " and ").replace("||", " or ")
        return bool((count > 0 or status["success"]) and eval(rendered, {"__builtins__": {}}, {}))

    def test_required_aggregate_graph_rejects_cancellation_regressions(self):
        method = "test_required_aggregates_cancel_running_jobs_but_fail_cancelled_dependencies"
        for filename, job_id, shard_id in (("asan.yml", "asan", "asan-shard"),
                                           ("ci.yml", "tidy", "tidy-shard"),
                                           ("ci.yml", "linux-result", "linux"),
                                           ("windows-build.yml", "windows-msvc-result", "windows-msvc"),
                                           ("windows-build.yml", "windows-ucrt64-result", "windows-ucrt64")):
            workflow = self.workflows[filename]
            aggregate = jobs(workflow)[job_id]
            job_if = value(aggregate, "if", 4)
            refusal = next(step for step in steps(aggregate)
                           if step.startswith("      - name: Reject invalid dependencies\n"))
            for mutation, original, replacement in (
                ("uncancellable-job", job_if, "${{ always() }}"),
                ("skipped-cancelled-dependencies", job_if, "${{ !cancelled() }}"),
                ("implicit-success", job_if, "${{ github.event_name == 'pull_request' }}"),
                ("missed-classifier-cancellation", job_if,
                 "${{ !cancelled() || needs." + shard_id + ".result == 'cancelled' }}"),
                ("missed-shard-cancellation", job_if,
                 "${{ !cancelled() || needs.changes.result == 'cancelled' }}"),
                ("job-status-refusal", value(refusal, "if", 8), "${{ cancelled() }}"),
                ("implicit-success-refusal", value(refusal, "if", 8),
                 "${{ needs.changes.result == 'cancelled' || needs." + shard_id + ".result == 'cancelled' }}"),
                ("successful-refusal", "          exit 1", "          exit 0"),
            ):
                with self.subTest(job=job_id, mutation=mutation):
                    # Apply only inside this job, not the classifier or shards.
                    mutated = aggregate.replace(original, replacement)
                    self.assertNotEqual(mutated, aggregate)
                    case = type(self)(method)
                    case.workflows = {**self.workflows, filename: workflow.replace(aggregate, mutated, 1)}
                    result = unittest.TestResult()
                    unittest.FunctionTestCase(
                        lambda: case.check_required_aggregates(((filename, job_id, shard_id),))
                    ).run(result)
                    self.assertEqual(result.errors, [], result.errors)
                    self.assertTrue(result.failures)

    def test_required_aggregate_verdicts_run_after_failure_and_cancellation(self):
        results = ("success", "failure", "cancelled", "skipped", "", "unknown")
        aggregates = []
        # Validate both jobs before running either grid. Mutation checks must
        # reject an invalid tidy condition without replaying the valid ASan grid.
        for filename, job_id, shard_id, label in (
            ("asan.yml", "asan", "asan-shard", "ASan"),
            ("ci.yml", "tidy", "tidy-shard", "clang-tidy"),
        ):
            aggregate = jobs(self.workflows[filename])[job_id]
            ordered_steps = steps(aggregate)
            self.assertIn("      - name: Reject invalid dependencies\n", aggregate)
            refusal = next(step for step in ordered_steps
                           if step.startswith("      - name: Reject invalid dependencies\n"))
            verdict = next(step for step in ordered_steps
                           if step.startswith(f"      - name: Require all {label} shards to pass\n"))
            # Explicit always() also runs after an earlier step fails or is
            # cancelled. The job condition stops workflow cancellation when
            # no dependency needs the explicit refusal.
            expected = "always() && (" + READY + ")" if job_id == "asan" else "always()"
            self.assertEqual(value(verdict, "if", 8), expected)
            self.assertIsNone(value(verdict, "continue-on-error", 8))
            self.assertLess(ordered_steps.index(refusal), ordered_steps.index(verdict))
            result_key = "ASAN_SHARD_RESULT" if job_id == "asan" else "TIDY_SHARD_RESULT"
            for key, expression in (
                (result_key, "${{ needs." + shard_id + ".result }}"),
                ("CI_PATHS_RESULT", "${{ needs.changes.result }}"),
                # clang-tidy reads the narrower native route.
                ("NEEDS_CPP", "${{ needs.changes.outputs.needs_" + ("cpp" if job_id == "asan" else "native") + " }}"),
            ):
                self.assertEqual(value(verdict, key, 10), expression)
            aggregates.append((job_id, shard_id, aggregate, result_key, (refusal, verdict)))

        with tempfile.TemporaryDirectory() as directory:
            for job_id, shard_id, aggregate, result_key, checked_steps in aggregates:
                condition = value(aggregate, "if", 4)
                conditions = [value(step, "if", 8) for step in checked_steps]
                scripts = [value(step, "run", 8) for step in checked_steps]
                # At most 144 input triples per job, each with two steps. Keep
                # exact scripts (including exit/errexit) in isolated subshells,
                # but pay for Bash interpreter startup only once per job.
                driver = ["set +e"]
                observations = {}
                cases = []
                for classification in results:
                    for shard in results:
                        for cpp in ("true", "false", "", "unknown"):
                            for cancelled in (False, True):
                                with self.subTest(job=job_id, classification=classification,
                                                  shard=shard, cpp=cpp, cancelled=cancelled):
                                    scheduled = self.aggregate_condition(condition, shard_id, cancelled,
                                                                         classification, shard)
                                    if not scheduled:
                                        self.assertTrue(cancelled)
                                        self.assertNotIn("cancelled", (classification, shard))
                                        continue
                                    selected = tuple(index for index, step_condition in enumerate(conditions)
                                                     if self.aggregate_condition(step_condition, shard_id, cancelled,
                                                                                 classification, shard, step=True))
                                    # Cancellation changes scheduling, not shell
                                    # inputs. Reuse only an identical scheduled
                                    # step sequence with identical environment.
                                    key = (classification, shard, cpp, selected)
                                    if key not in observations:
                                        summary = Path(directory) / f"summary-{job_id}-{len(observations)}"
                                        observations[key] = summary
                                        environment = {result_key: shard, "CI_PATHS_RESULT": classification,
                                                       "NEEDS_CPP": cpp, "GITHUB_STEP_SUMMARY": summary.as_posix()}
                                        driver.append("export " + " ".join(f"{name}={shlex.quote(item)}"
                                                                          for name, item in environment.items()))
                                        for index in selected:
                                            driver.append("(\nset -e -o pipefail\n" + scripts[index]
                                                          + "\n) >/dev/null 2>&1\nprintf '%s\\n' \"$?\"")
                                    cases.append((classification, shard, cpp, cancelled, key))
                # Use a file, rather than -c, to stay below Windows argv limits.
                path = Path(directory) / f"{job_id}.sh"
                write_bash_script(path, "\n".join(driver) + "\n")
                process = subprocess.run([BASH, "--noprofile", "--norc", path.as_posix()],
                                         cwd=directory, capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
                observed = process.stdout.splitlines()
                self.assertEqual(len(observed), sum(len(key[-1]) for key in observations))
                outcomes_by_key = {}
                offset = 0
                for key in observations:
                    count = len(key[-1])
                    outcomes_by_key[key] = [int(code) for code in observed[offset:offset + count]]
                    offset += count
                for classification, shard, cpp, cancelled, key in cases:
                    with self.subTest(job=job_id, classification=classification,
                                      shard=shard, cpp=cpp, cancelled=cancelled):
                        summary = observations[key]
                        outcomes = outcomes_by_key[key]
                        self.assertTrue(outcomes, "An aggregate cannot pass without validation")
                        routed = classification == "success" and cpp == "false" and shard == "skipped"
                        accepted = not cancelled and classification == "success" and (
                            shard == "success" or routed)
                        self.assertEqual(all(code == 0 for code in outcomes), accepted)
                        self.assertEqual(summary.exists(), routed)
                        if routed:
                            self.assertIn("route: skipped", summary.read_text(encoding="utf-8"))

    def test_required_aggregate_verdict_policy_rejects_weakened_conditions(self):
        method = "test_required_aggregate_verdicts_run_after_failure_and_cancellation"
        for filename, job_id in (("asan.yml", "asan"), ("ci.yml", "tidy")):
            condition = "        if: " + ("always() && (" + READY + ")" if job_id == "asan" else "always()") + "\n"
            workflow = self.workflows[filename]
            aggregate = jobs(workflow)[job_id]
            verdict = next(step for step in steps(aggregate)
                           if step.startswith("      - name: Require all "))
            for mutation, original, replacement in (
                ("implicit-success", condition, ""),
                ("success-only", condition, "        if: success()\n"),
                ("cancellation-skip", condition, "        if: ${{ !cancelled() }}\n"),
                ("always-false", condition, "        if: always() && false\n"),
                ("ignored-verdict", "        env:\n", "        continue-on-error: true\n        env:\n"),
            ):
                with self.subTest(job=job_id, mutation=mutation):
                    mutated = verdict.replace(original, replacement, 1)
                    self.assertNotEqual(mutated, verdict)
                    case = type(self)(method)
                    case.workflows = {
                        **self.workflows,
                        filename: workflow.replace(aggregate, aggregate.replace(verdict, mutated, 1), 1),
                    }
                    result = unittest.TestResult()
                    with patch.object(subprocess, "run", wraps=subprocess.run) as run:
                        case.run(result)
                    self.assertEqual(run.call_count, 0)
                    self.assertEqual(result.errors, [], result.errors)
                    self.assertTrue(result.failures)

    def test_required_aggregate_verdict_grid_keeps_bounded_launches_and_step_isolation(self):
        method = "test_required_aggregate_verdicts_run_after_failure_and_cancellation"
        case = type(self)(method)
        case.workflows = dict(self.workflows)
        for filename, job_id in (("asan.yml", "asan"), ("ci.yml", "tidy")):
            workflow = case.workflows[filename]
            aggregate = jobs(workflow)[job_id]
            mutated = aggregate
            for step in steps(aggregate):
                if not step.startswith(("      - name: Reject invalid dependencies\n",
                                        "      - name: Require all ")):
                    continue
                script = value(step, "run", 8)
                # Each real script must get a fresh shell scope, and exit must
                # stop that step without preventing the next step from running.
                isolated = ('if [[ -n "${POLICY_STEP_SCOPE-}" ]]; then exit 99; fi\n'
                            'export POLICY_STEP_SCOPE=occupied\n' + script + '\nexit 0')
                if step.startswith("      - name: Reject invalid dependencies\n"):
                    # Errexit still aborts, and return outside a function must
                    # remain an error just as in a standalone workflow script.
                    failure = "false" if job_id == "asan" else "return 0"
                    isolated = isolated.replace("exit 1", failure + "\nexit 0")
                mutated = mutated.replace(step, step.replace(
                    "          " + script.replace("\n", "\n          "),
                    "          " + isolated.replace("\n", "\n          "), 1), 1)
            self.assertNotEqual(mutated, aggregate)
            case.workflows[filename] = workflow.replace(aggregate, mutated, 1)
        result = unittest.TestResult()
        with patch.dict(os.environ), patch.object(subprocess, "run", wraps=subprocess.run) as run:
            os.environ.pop("POLICY_STEP_SCOPE", None)
            case.run(result)
        self.assertEqual(result.errors, [], result.errors)
        self.assertEqual(result.failures, [], result.failures)
        self.assertEqual(run.call_count, 2)

        for response in (
            subprocess.CompletedProcess([], 0, "", ""),
            subprocess.CompletedProcess([], 0, "0\n", ""),
            subprocess.CompletedProcess([], 1, "", "driver failed"),
            subprocess.TimeoutExpired([BASH], 10, output=b"0\n"),
        ):
            with self.subTest(response=response):
                case = type(self)(method)
                case.workflows = self.workflows
                result = unittest.TestResult()
                options = ({"side_effect": response} if isinstance(response, Exception)
                           else {"return_value": response})
                with patch.object(subprocess, "run", **options):
                    case.run(result)
                self.assertTrue(result.failures or result.errors)


class WorkflowUcrtClassifierPolicyTests(WorkflowPolicyFixture, unittest.TestCase):
    def test_ucrt_route_seeds_devel_and_preserves_other_event_and_path_guards(self):
        ci = native_jobs(self.workflows)
        job = ci["windows-ucrt64"]
        self.assertEqual(value(job, "needs", 4), "changes")
        gate = next(step for step in steps(ci["windows-ucrt64-result"])
                    if step.startswith("      - name: Require expected producers and route\n"))
        self.assertEqual(value(gate, "CI_ENABLED", 10),
                         "${{ needs.changes.outputs.needs_cpp != 'false' && (" + UCRT_ROUTE + ") }}")
        expression = windows_condition(value(job, "if", 4)).removeprefix("${{ ").removesuffix(" }}")
        for event in ("pull_request", "push", "workflow_dispatch", "schedule"):
            for branch in ("main", "devel", "feature"):
                for draft in (True, False, None):
                    for cpp in ("true", "false", ""):
                        for cancelled in (False, True):
                            for capture in (False, True):
                                expected = (
                                    not cancelled and cpp != "false"
                                    and (event != "pull_request" or draft is False)
                                    and (event in ("pull_request", "schedule", "workflow_dispatch")
                                         or (event == "push" and branch == "main"))
                                )
                                actual = expression.replace("!cancelled()", repr(not cancelled))
                                for key, replacement in (
                                    ("github.event_name", event), ("github.ref_name", branch),
                                    ("github.ref", f"refs/heads/{branch}"),
                                    ("github.event.pull_request.draft", draft),
                                    ("needs.changes.outputs.needs_cpp", cpp),
                                    ("needs.changes.result", "success"),
                                    ("needs.changes.outputs.head_sha", "a" * 40),
                                    ("inputs.qualification_capture", capture),
                                ):
                                    actual = actual.replace(key, repr(replacement))
                                actual = actual.replace("== false", "== False").replace(
                                    "&&", "and"
                                ).replace("||", "or")
                                with self.subTest(event=event, branch=branch, draft=draft,
                                                  cpp=cpp, cancelled=cancelled, capture=capture):
                                    self.assertEqual(eval(actual, {"__builtins__": {}}), expected)

    def test_windows_intentional_skip_gate_uses_real_workflow_inputs_and_refuses_uncertainty(self):
        ci = native_jobs(self.workflows)
        for job_id in ("windows-msvc", "windows-ucrt64"):
            gate = next(step for step in steps(ci[job_id + "-result"])
                        if "name: Require expected producers and route" in step)
            self.assertEqual(value(gate, "CI_PATHS_RESULT", 10), "${{ needs.changes.result }}")
            self.assertEqual(value(gate, "NEEDS_CPP", 10), "${{ needs.changes.outputs.needs_cpp }}")
            for classification, cpp, python, result in product(
                    ("success", "failure", "cancelled", "skipped", "", "unknown"),
                    ("true", "false", "", "unknown"), ("true", "false", ""),
                    ("success", "skipped", "failure", "cancelled", "", "unknown")):
                expression = value(gate, "CI_ENABLED", 10).replace(
                    "needs.changes.outputs.needs_cpp", repr(cpp)).replace(
                    "needs.changes.outputs.needs_python", repr(python))
                enabled = str(evaluate_condition(expression, {})).lower()
                expected_enabled = cpp != "false" or (job_id == "windows-msvc" and python != "false")
                self.assertEqual(enabled, str(expected_enabled).lower())
                args = (result, cpp, "false", "pull_request", "false", "false", enabled, classification)
                accepted = classification == "success" and result == ("success" if expected_enabled else "skipped")
                with self.subTest(job=job_id, inputs=args):
                    if accepted:
                        expected = "skipped" if not expected_enabled else "python-only" if cpp == "false" else "sharded"
                        self.assertEqual(shards.gate(*args), expected)
                    else:
                        with self.assertRaises(ValueError):
                            shards.gate(*args)

    def test_routine_msvc_contracts_use_required_companion_with_shared_gating(self):
        ci = native_jobs(self.workflows)
        native = ci["windows-msvc"]
        companion = ci["windows-msvc-python-contracts"]
        self.assertFalse("Run standalone Python contracts" in native, "Native MSVC still runs standalone Python contracts")
        self.assertNotIn("Fail when standalone Python contracts failed", native)
        self.assertNotIn("steps.python-contracts", native)
        native_paths = "needs.changes.outputs.needs_cpp != 'false' || needs.changes.outputs.needs_python != 'false'"
        python_paths = "needs.changes.outputs.needs_cpp == 'false' || needs.changes.outputs.needs_python != 'false'"
        self.assertIn(native_paths, value(native, "if", 4))
        self.assertEqual(value(companion, "if", 4), value(native, "if", 4).replace(native_paths, python_paths))
        self.assertEqual(value(companion, "name", 4),
                         "${{ inputs.qualification_capture && 'Windows / MSVC Python contracts qualification' || 'Windows / MSVC Python contracts' }}")
        step = next(step for step in steps(companion)
                    if "name: Run standalone Python contracts" in step)
        script = value(step, "run", 8)
        self.assertEqual(value(step, "shell", 8), "pwsh")
        self.assertIsNone(value(step, "if", 8))
        self.assertIsNone(value(step, "continue-on-error", 8))
        configure = next(item for item in steps(ci["windows-msvc"])
                         if "name: Configure, build, and test" in item)
        environment = value(configure, "run", 8).split("python -I -B tools/ci/windows_runner_preflight.py", 1)[0]
        self.assertTrue(script.startswith(environment))
        self.assertTrue(script.endswith('python -B tools/ci/ci_paths.py python-tests'))
        self.assertLess(script.index("Enter-VsDevShell "), script.index("Set-Alias -Name python"))
        self.assertLess(script.index("Set-Alias -Name python"), script.index("python -B tools/ci/ci_paths.py"))
        linux_step = next(step for step in steps(ci["python-contracts"]) if "name: Run standalone Python contracts" in step)
        self.assertEqual(value(linux_step, "run", 8), "python3 -B tools/ci/ci_paths.py python-tests --jobs 2")
        aggregate = ci["windows-msvc-result"]
        self.assertEqual(value(aggregate, "name", 4), "Windows / MSVC")
        self.assertEqual(value(aggregate, "needs", 4), "[changes, windows-msvc, windows-msvc-hosted-build, windows-msvc-hosted-tests, windows-msvc-python-contracts]")
        refusal = next(step for step in steps(aggregate) if "name: Reject invalid dependencies" in step)
        gate = next(step for step in steps(aggregate) if "name: Require expected Python contracts" in step)
        self.assertIsNone(value(gate, "if", 8))
        self.assertIsNone(value(gate, "continue-on-error", 8))
        self.assertEqual(value(gate, "SHARD_RESULT", 10), "${{ needs.windows-msvc-python-contracts.result }}")
        self.assertEqual(value(gate, "CI_ENABLED", 10), "${{ " + python_paths + " }}")
        native_gate = next(step for step in steps(aggregate) if "name: Require expected producers and route" in step)
        self.assertEqual(value(gate, "run", 8), value(native_gate, "run", 8))
        for key in ("CI_PATHS_RESULT", "NEEDS_CPP", "CI_CANCELLED", "CI_EVENT", "CI_DRAFT", "CI_QUALIFICATION"):
            self.assertEqual(value(gate, key, 10), value(native_gate, key, 10))
        for result, cpp, python, cancelled in product(
                ("success", "failure", "cancelled", "skipped", "", "unknown"),
                ("true", "false", "", "unknown"), ("true", "false", "", "unknown"), (False, True)):
            dependencies = {"changes": "success", "windows-msvc": "success", **MSVC_COMPANIONS,
                            "windows-msvc-python-contracts": result}
            invalid = result not in ("success", "skipped")
            with self.subTest(result=result, cpp=cpp, python=python, cancelled=cancelled):
                self.assertEqual(evaluate_condition(windows_condition(value(aggregate, "if", 4)), dependencies,
                                                    cancelled=cancelled), not cancelled or invalid)
                self.assertEqual(evaluate_condition(value(refusal, "if", 8), dependencies), invalid)
                enabled = cpp == "false" or python != "false"
                arguments = (result, cpp, "false", "push", "", "false", str(enabled).lower(), "success")
                if result == ("success" if enabled else "skipped"):
                    shards.gate(*arguments)
                else:
                    with self.assertRaises(ValueError):
                        shards.gate(*arguments)

    def test_msvc_qualification_splits_native_and_python_under_unchanged_deadlines(self):
        windows = jobs(self.workflows["windows-build.yml"])
        native = windows["windows-msvc"]
        companion = windows["windows-msvc-python-contracts"]
        self.assertIn("inputs.qualification_capture && 'Windows / MSVC Python contracts qualification'", value(companion, "name", 4))
        self.assertEqual(value(companion, "needs", 4), "changes")
        self.assertEqual(
            value(companion, "runs-on", 4),
            "${{ fromJSON(inputs.python_runner != '' && inputs.python_runner || inputs.runner) }}",
        )
        ci = jobs(self.workflows["ci.yml"])
        self.assertEqual(value(ci["strict-shard"], "max-parallel", 6), "6")
        self.assertEqual(value(ci["tidy-shard"], "max-parallel", 6), "4")
        self.assertEqual(value(jobs(self.workflows["asan.yml"])["asan-shard"], "max-parallel", 6), "4")
        for job in (native, companion):
            self.assertEqual(value(job, "timeout-minutes", 4), "90")
            self.assertIsNone(value(job, "continue-on-error", 4))
        for event, capture, result, head, cancelled in product(
                ("workflow_dispatch", "pull_request", "schedule", "push"), (False, True),
                ("success", "failure", "cancelled", "skipped", "", "unknown"), ("abc", ""), (False, True)):
            with self.subTest(event=event, capture=capture, result=result, head=head, cancelled=cancelled):
                context = {"github.event_name": event, "inputs.qualification_capture": capture,
                           "needs.changes.result": result, "needs.changes.outputs.head_sha": head,
                           "needs.changes.outputs.needs_cpp": "true", "needs.changes.outputs.needs_python": "true",
                           "github.event.pull_request.draft": False}
                condition = windows_condition(value(companion, "if", 4))
                for key, replacement in context.items():
                    condition = condition.replace(key, repr(replacement))
                self.assertEqual(evaluate_condition(condition, {}, cancelled=cancelled),
                                 result == "success" and bool(head) and not cancelled)
        native_steps = {step.splitlines()[0].split("name: ", 1)[1]: step for step in steps(native)}
        python_steps = {step.splitlines()[0].split("name: ", 1)[1]: step for step in steps(companion)}
        contracts = "Run standalone Python contracts (including CTest-registered suites)"
        self.assertNotIn(contracts, native_steps)
        self.assertIsNone(value(python_steps[contracts], "if", 8))
        self.assertIsNone(value(python_steps[contracts], "continue-on-error", 8))
        self.assertEqual(set(python_steps), {
            "Check out repository", "Refresh frozen preset bytes", "Select Python runtime",
            "Select test temporary directory", "Verify runner prerequisites",
            "Install standalone Python test dependencies", "Stage jq", contracts,
        })
        for name in set(python_steps) - {contracts, "Install standalone Python test dependencies"}:
            for key, indent in (("run", 8), ("shell", 8), ("uses", 8), ("with", 8),
                                ("python-version", 10), ("architecture", 10), ("ref", 10)):
                self.assertEqual(value(python_steps[name], key, indent), value(native_steps[name], key, indent))
        self.assertLess(companion.index("Stage jq"), companion.index(contracts))
        self.assertIn('list: pip/contracts.txt', python_steps["Install standalone Python test dependencies"])
        self.assertNotRegex(companion, r"cmake |ctest |qualification_capture\.py|actions/(?:upload|download)-artifact")
        self.assertEqual(value(python_steps["Check out repository"], "ref", 10), "${{ needs.changes.outputs.head_sha }}")
        full = value(native, "shard", 8)
        self.assertIn("inputs.qualification_capture && fromJSON('[0]')", full)
        self.assertIn("|| fromJSON('[1,2]')", full)
        build = native_steps["Configure, build, and test"]
        self.assertIn("ctest_shards.py plan --profile msvc --shard ${{ matrix.shard }}", build)
        self.assertIn("ctest_shards.py run --profile msvc --directory build/release", build)
        self.assertIn("ctest_headroom.py --profile msvc", native_steps["Check CTest timeout headroom"])
        self.assertIn("qualification_capture.py write --lane windows-msvc", native)
        self.assertEqual(self.workflows["windows-build.yml"].count("qualification_capture.py write --lane windows-msvc"), 1)

class WorkflowBaseEditPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        cls.blocks = jobs(cls.workflow)

    def setUp(self):
        # Every listing in this suite is offline; retries must never really wait.
        patcher = patch.object(time, "sleep")
        self.retry_sleep = patcher.start()
        self.addCleanup(patcher.stop)

    @staticmethod
    def context(*, event="pull_request", action="edited", changes=None, base="main",
                draft=False, labels=(), paths="false", cpp="true", result="success", run_id=1):
        # Fixed workflow contexts only; no filesystem, clock or external service.
        return {
            "github.event_name": event, "github.event.action": action,
            "github.event.changes.base": (True if isinstance(changes, dict)
                                          and isinstance(changes.get("base"), dict)
                                          else (changes or {}).get("base", "")),
            "github.base_ref": base, "github.event.pull_request.draft": draft,
            "github.event.pull_request.labels.*.name": labels,
            "github.ref": "refs/pull/example/merge" if event == "pull_request" else f"refs/heads/{base}",
            "github.workflow": "CI", "github.run_id": run_id, "github.sha": "same-sha",
            "matrix.shard": 1, "inputs.qualification_capture": False,
            "needs.changes.outputs.needs_cpp": cpp,
            # Static analysis and the GNS probe follow the native route on the same axis.
            "needs.changes.outputs.needs_native": cpp,
            "needs.changes.outputs.needs_python": "false",
            **{f"needs.{job}.result": result for job in (
                "changes", "linux", "python-contracts", "anomaly-sweep", "windows-msvc", "windows-ucrt64", "tidy-shard")},
        }

    @staticmethod
    def render(expression, context):
        # Match whole property paths, so github.ref cannot consume github.ref_name.
        return re.sub(r"\b(?:github|needs|matrix|inputs)\.[\w.*-]+",
                      lambda match: repr(context[match[0]]), expression)

    @classmethod
    def expression(cls, expression, context):
        expression = cls.render(expression.removeprefix("${{ ").removesuffix(" }}"), context)
        expression = re.sub(r"!(?!=)", "not ", expression)
        expression = expression.replace("== false", "== False")
        expression = expression.replace("&&", " and ").replace("||", " or ")
        return eval(expression, {"__builtins__": {}, "format": str.format,
                                 "startsWith": lambda text, prefix: text.lower().startswith(prefix.lower()),
                                 "contains": lambda items, item: item.lower() in
                                 [entry.lower() for entry in items]})

    @classmethod
    def admitted(cls, job, context, cancelled=False):
        rendered = cls.render(value(job, "if", 4) or "success()", context)
        return evaluate_condition(rendered, {}, cancelled=cancelled)

    def test_pull_request_types_exclude_edited(self):
        pr = self.workflow.split("  pull_request:\n", 1)[1].split("  workflow_dispatch:", 1)[0]
        self.assertNotIn("edited", value(pr, "types", 4).strip("[]").split(", "))
        for job_id, job in self.blocks.items():
            with self.subTest(job=job_id):
                self.assertNotIn("github.event.action", value(job, "if", 4) or "")
                self.assertNotIn(" (metadata edit)", value(job, "name", 4) or "")

    @staticmethod
    def retarget_workflow():
        return (ROOT / ".github/workflows/base-retarget.yml").read_text(encoding="utf-8")

    def test_base_retarget_workflow_reports_every_ci_event_and_edit(self):
        workflow = self.retarget_workflow()
        trigger = workflow.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        expected = ["opened", "synchronize", "reopened", "ready_for_review",
                    "converted_to_draft", "edited"]
        self.assertEqual(trigger.strip(), "merge_group:\n    types: [checks_requested]\n"
                         "  pull_request:\n    types: [" + ", ".join(expected) + "]")
        ci_trigger = self.workflow.split("  pull_request:\n", 1)[1].split("  workflow_dispatch:", 1)[0]
        self.assertEqual(set(value(ci_trigger, "types", 4).strip("[]").split(", ")),
                         set(expected) - {"edited"})
        self.assertEqual(base_match.CI_EVENTS, set(expected) - {"edited"})
        self.assertNotIn("pull_request_target", workflow)
        self.assertEqual(set(jobs(workflow)), {"base-retarget"})

    def test_base_retarget_check_always_computes_with_static_context(self):
        workflow = self.retarget_workflow()
        job = jobs(workflow)["base-retarget"]
        self.assertEqual(value(job, "name", 4), "Base retarget / fresh CI required")
        for key in ("if", "needs", "strategy", "permissions", "continue-on-error"):
            self.assertIsNone(value(job, key, 4))
        self.assertEqual(value(job, "runs-on", 4), "ubuntu-24.04")
        permissions = workflow.split("\npermissions:\n", 1)[1].split("\nconcurrency:", 1)[0]
        self.assertEqual(permissions.strip(), "actions: read\n  contents: read\n  pull-requests: read")
        queue, checkout, check = steps(job)
        self.assertEqual(value(queue, "if", 8), "github.event_name == 'merge_group'")
        self.assertEqual(value(queue, "HEAD_SHA", 10), "${{ github.event.merge_group.head_sha }}")
        self.assertIn('"$HEAD_SHA" == "$GITHUB_SHA"', value(queue, "run", 8))
        self.assertNotIn("pull_request", queue)
        self.assertNotIn("github.token", queue)
        for step in (checkout, check):
            self.assertEqual(value(step, "if", 8), "github.event_name == 'pull_request'")
            self.assertIsNone(value(step, "continue-on-error", 8))
        self.assertEqual(value(checkout, "uses", 8),
                         "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1")
        self.assertEqual(value(checkout, "ref", 10), "${{ github.event.pull_request.base.sha }}")
        self.assertEqual(value(checkout, "sparse-checkout", 10), "tools/ci/base_match.py")
        self.assertEqual(value(checkout, "sparse-checkout-cone-mode", 10), "false")
        self.assertEqual(value(checkout, "persist-credentials", 10), "false")
        self.assertEqual(value(check, "GH_TOKEN", 10), "${{ github.token }}")
        self.assertEqual(value(check, "run", 8), "python3 -I -B tools/ci/base_match.py")
        self.assertNotIn("${{", value(check, "run", 8))

    @staticmethod
    def base_event(action="edited", base="main", **extra):
        return {"action": action, "pull_request": {"number": 17, "head": {"sha": "a" * 40},
                "base": {"ref": base}, **extra}}

    @staticmethod
    def base_run(base="devel", run_id=2, number=17):
        return {"id": run_id, "created_at": "2026-01-01T00:00:00Z", "event": "pull_request",
                "head_sha": "a" * 40, "pull_requests": [{"number": number, "base": {"ref": base}}]}

    def base_live_cli(self, event, payload, error=None):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            path.write_text(json.dumps(event), encoding="utf-8")
            with patch.dict(os.environ, GITHUB_REPOSITORY="owner/repo", GH_TOKEN="token"), \
                    patch.object(base_match, "urlopen", side_effect=error,
                                 return_value=io.BytesIO(payload)) as request, \
                    patch.object(base_match, "fetch_runs", return_value={"total_count": 1,
                                 "workflow_runs": [self.base_run(event["pull_request"]["base"]["ref"])]}), \
                    patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                result = base_match.main(["--event", str(path)])
                return result, output.getvalue(), request.call_args_list

    def base_injected_cli(self, event, api, run_attempt=None, live=None):
        with tempfile.TemporaryDirectory() as directory:
            event_path, api_path, pr_path = (Path(directory) / name for name in
                                             ("event.json", "api.json", "pr.json"))
            event_path.write_text(json.dumps(event), encoding="utf-8")
            if api is not None:
                api_path.write_text(api if isinstance(api, str) else json.dumps(api), encoding="utf-8")
            pr_path.write_text(json.dumps(event["pull_request"] if live is None else live), encoding="utf-8")
            argv = ["--event", str(event_path), "--api-json", str(api_path), "--pr-json", str(pr_path)]
            if run_attempt is not None:
                argv.extend(("--run-attempt", run_attempt))
            with patch.object(base_match, "fetch_runs", side_effect=AssertionError("unexpected runs request")), \
                    patch.object(base_match, "fetch_pull", side_effect=AssertionError("unexpected live request")), \
                    patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                result = base_match.main(argv)
            return result, output.getvalue()

    def base_retry_cli(self, event, listings, *, attempt="1", live=None, clock=None, environment=None, sleeper=None):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            path.write_text(json.dumps(event), encoding="utf-8")
            calls = MagicMock()
            with patch.dict(os.environ, {"BASE_MATCH_RETRY_ATTEMPTS": "6", "BASE_MATCH_RETRY_SECONDS": "20",
                                        **(environment or {})}), \
                    patch.object(base_match, "fetch_runs", side_effect=listings) as runs, \
                    patch.object(base_match, "fetch_pull", return_value=event["pull_request"] if live is None else live) as pull, \
                    patch.object(base_match, "require_live", wraps=base_match.require_live) as require, \
                    patch.object(time, "monotonic", side_effect=clock, return_value=0), \
                    patch.object(time, "sleep") as sleep, \
                    patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                for name, mock in (("runs", runs), ("pull", pull), ("require", require), ("sleep", sleep)):
                    calls.attach_mock(mock, name)
                argv = ["--event", str(path), "--run-attempt", attempt]
                result = base_match.main(argv) if sleeper is None else base_match.main(argv, sleep=sleeper)
            return result, output.getvalue(), runs, sleep, [call[0] for call in calls.mock_calls]

    @classmethod
    def fork_evidence(cls, action="opened", base="devel"):
        event = cls.base_event(action, base)
        event["pull_request"]["head"].update(repo={"full_name": "contributor/repo"}, ref="topic")
        run = {**cls.base_run(base), "pull_requests": [],
               "head_repository": {"full_name": "contributor/repo"}, "head_branch": "topic"}
        return event, run

    def test_base_match_unassociated_fork_fails_closed_on_every_event(self):
        for action, base, attempt in product((*sorted(base_match.CI_EVENTS), "edited"),
                                             ("main", "devel"), ("1", "2")):
            event, run = self.fork_evidence(action, base)
            count = 6 if action in base_match.CI_EVENTS and attempt == "1" else 1
            with self.subTest(action=action, base=base, attempt=attempt):
                result, output, runs, sleep, calls = self.base_retry_cli(
                    event, [{"total_count": 1, "workflow_runs": [run]}] * count, attempt=attempt)
                self.assertEqual(result, 1, output)
                self.assertNotIn("BASEMATCH", output)
                self.assertIn(base_match.RECOVERY + " Fork/unassociated runs carry no base evidence; "
                              "a maintainer lands such PRs.", output)
                self.assertEqual(runs.call_count, count)
                self.assertEqual(sleep.call_count, count - 1)
                self.assertEqual(calls, ["runs", "sleep"] * (count - 1) + ["runs"])

    def test_base_match_unassociated_fork_round_trip_fails(self):
        # The head and live identity return unchanged after devel -> main -> devel.
        # An unassociated run cannot reveal which base its CI actually used.
        for action in sorted(base_match.CI_EVENTS):
            original, run = self.fork_evidence(action, "devel")
            for base in ("devel", "main", "devel"):
                event = {**original, "pull_request": {**original["pull_request"], "base": {"ref": base}}}
                with self.subTest(action=action, base=base):
                    result, output = self.base_injected_cli(event, {"total_count": 1, "workflow_runs": [run]}, "1")
                    self.assertEqual(result, 1, output)
                    self.assertIn("a maintainer lands such PRs", output)

    def test_base_match_unassociated_fork_does_not_mask_associated_evidence(self):
        for action, attempt, base in product((*sorted(base_match.CI_EVENTS), "edited"),
                                             ("1", "2"), ("main", "devel")):
            event, fork = self.fork_evidence(action)
            fork["id"] = 3
            associated = self.base_run(base)
            for listing in ([fork, associated], [associated, fork]):
                with self.subTest(action=action, attempt=attempt, base=base, listing=listing):
                    result, output = self.base_injected_cli(event, {"total_count": 2, "workflow_runs": listing}, attempt)
                    self.assertEqual(result, 0 if base == "devel" else 1, output)
                    self.assertIn("ci.yml run 2", output)
                    self.assertNotIn("a maintainer lands such PRs", output)

    def test_base_match_unassociated_fork_refuses_unknown_or_stale_identity_and_base(self):
        event, run = self.fork_evidence()
        mutations = ({"head_sha": "b" * 40}, {"head_repository": {"full_name": "other/repo"}},
                     {"head_branch": "other"}, {"head_repository": None}, {"head_repository": {}},
                     {"head_repository": {"full_name": 42}}, {"head_repository": {"full_name": "../repo"}},
                     {"head_branch": None}, {"head_branch": ""}, {"head_branch": 42},
                     {"pull_requests": None}, {"pull_requests": [{}]},
                     {"pull_requests": self.base_run("main")["pull_requests"]})
        for mutation in mutations:
            with self.subTest(mutation=mutation):
                result, output = self.base_injected_cli(event, {"total_count": 1,
                    "workflow_runs": [{**run, **mutation}]}, "1")
                self.assertEqual(result, 1, output)
                self.assertIn("failed closed", output)
                self.assertNotIn("a maintainer lands such PRs", output)
        for head in ({}, {"repo": None, "ref": "topic"}, {"repo": {}, "ref": "topic"},
                     {"repo": {"full_name": "contributor/repo"}, "ref": None}):
            invalid = {**event, "pull_request": {**event["pull_request"], "head": {"sha": "a" * 40, **head}}}
            with self.subTest(head=head):
                result, output = self.base_injected_cli(invalid, {"total_count": 1, "workflow_runs": [run]}, "1")
                self.assertEqual(result, 1, output)
        # Different complete head identities remain irrelevant to associated CI.
        for mutation in ({"head_branch": "other"}, {"head_repository": {"full_name": "other/repo"}}):
            unrelated = {**run, "id": 3, **mutation}
            with self.subTest(unrelated=unrelated):
                result, output = self.base_injected_cli(event, {"total_count": 2,
                    "workflow_runs": [unrelated, self.base_run("devel")]}, "1")
                self.assertEqual(result, 0, output)
                self.assertIn("run 2", output)

    def test_base_match_first_attempt_retries_no_evidence_until_associated_run(self):
        event, fork = self.fork_evidence()
        other = self.base_run("devel", 3, 18)
        unrelated = {**fork, "head_branch": "other"}
        for action, initial, recover_at in product(sorted(base_match.CI_EVENTS),
                                                   ([other], [fork], [unrelated]), (2, 6)):
            match = self.base_run("devel", 4)
            missing = {"total_count": len(initial), "workflow_runs": initial}
            later = {"total_count": len(initial) + 1, "workflow_runs": [*initial, match]}
            with self.subTest(action=action, initial=initial, recover_at=recover_at):
                result, output, runs, sleep, calls = self.base_retry_cli(
                    {**event, "action": action}, [missing] * (recover_at - 1) + [later])
                self.assertEqual(result, 0, output)
                self.assertIn("BASEMATCH ci.yml run 4", output)
                self.assertEqual(runs.call_count, recover_at)
                self.assertEqual(sleep.call_count, recover_at - 1)
                self.assertTrue(all(call.args == (20,) for call in sleep.call_args_list))
                self.assertEqual(calls, ["runs", "sleep"] * (recover_at - 1) + ["runs", "pull", "require"])

    def test_base_match_no_evidence_exhaustion_and_disappearance_fail_closed(self):
        event, fork = self.fork_evidence()
        other = {"total_count": 1, "workflow_runs": [self.base_run("devel", 3, 18)]}
        empty = {"total_count": 0, "workflow_runs": []}
        for action, initial, later in product(sorted(base_match.CI_EVENTS),
                                              (other, {"total_count": 1, "workflow_runs": [fork]}), (other, empty)):
            with self.subTest(action=action, initial=initial, later=later):
                result, output, runs, sleep, calls = self.base_retry_cli(
                    {**event, "action": action}, [initial] + [later] * 5)
                self.assertEqual(result, 1, output)
                self.assertIn("no ci.yml pull_request run records a base", output)
                self.assertNotIn("BASEMATCH", output)
                self.assertNotIn("a maintainer lands such PRs", output)
                self.assertEqual(runs.call_count, 6)
                self.assertEqual(sleep.call_count, 5)
                self.assertTrue(all(call.args == (20,) for call in sleep.call_args_list))
                self.assertEqual(calls, ["runs", "sleep"] * 5 + ["runs"])
        for action, attempt in (("edited", "1"), ("opened", "2")):
            result, output, runs, sleep, calls = self.base_retry_cli({**event, "action": action}, [other], attempt=attempt)
            self.assertEqual(result, 1, output)
            runs.assert_called_once()
            sleep.assert_not_called()
            self.assertEqual(calls, ["runs"])

    def test_base_match_no_evidence_keeps_stale_ordering_and_final_live_check(self):
        event = self.base_event("opened", "devel")
        other = {"total_count": 1, "workflow_runs": [self.base_run("devel", 3, 18)]}
        stale = {"total_count": 1, "workflow_runs": [self.base_run("main", 4)]}
        older = {"total_count": 1, "workflow_runs": [self.base_run("devel", 2)]}
        newer = {"total_count": 1, "workflow_runs": [self.base_run("devel", 5)]}
        result, output, runs, sleep, calls = self.base_retry_cli(event, [stale, other] + [older] * 4)
        self.assertEqual(result, 1, output)
        self.assertEqual(runs.call_count, 6)
        self.assertEqual(sleep.call_count, 5)
        self.assertNotIn("pull", calls)
        result, output, runs, sleep, calls = self.base_retry_cli(event, [other, stale, other, newer])
        self.assertEqual(result, 0, output)
        self.assertEqual(runs.call_count, 4)
        self.assertEqual(sleep.call_count, 3)
        self.assertEqual(calls[-2:], ["pull", "require"])
        result, output, runs, sleep, calls = self.base_retry_cli(event, [other, newer],
            live=self.base_event(base="main")["pull_request"])
        self.assertEqual(result, 1, output)
        self.assertIn("stale event", output)
        self.assertEqual(runs.call_count, 2)
        sleep.assert_called_once_with(20)
        self.assertEqual(calls[-2:], ["pull", "require"])

    def test_base_match_no_evidence_failures_and_deadline_do_not_retry(self):
        event, fork = self.fork_evidence()
        missing = {"total_count": 1, "workflow_runs": [self.base_run("devel", 3, 18)]}
        malformed = ({"total_count": 1, "workflow_runs": []}, None,
                     {"total_count": 1, "workflow_runs": [{**fork, "head_repository": None}]},
                     {"total_count": 1, "workflow_runs": [{**fork, "pull_requests": None}]},
                     {"total_count": 1, "workflow_runs": [{**self.base_run(), "pull_requests": [{"number": 17}]}]})
        failures = (*malformed, OSError("denied"), TimeoutError("deadline"),
                    base_match.URLError("unavailable"), IncompleteRead(b"{", 10))
        for failure, prefix in product(failures, ([], [missing])):
            with self.subTest(failure=failure, prefix=prefix):
                result, output, runs, sleep, calls = self.base_retry_cli(event, [*prefix, failure])
                self.assertEqual(result, 1, output)
                self.assertIn("failed closed", output)
                self.assertEqual(runs.call_count, len(prefix) + 1)
                self.assertEqual(sleep.call_count, len(prefix))
                self.assertNotIn("pull", calls)
        for initial in (missing, {"total_count": 1, "workflow_runs": [fork]}):
            for clock, waits in (([0, 130], 0), ([0, 0, 150], 1)):
                with self.subTest(initial=initial, clock=clock):
                    result, output, runs, sleep, calls = self.base_retry_cli(event, [initial], clock=clock)
                    self.assertEqual(result, 1, output)
                    self.assertIn("deadline expired", output)
                    runs.assert_called_once()
                    self.assertEqual(sleep.call_count, waits)
                    self.assertNotIn("pull", calls)
            sleeper = MagicMock(side_effect=OSError("wait interrupted"))
            result, output, runs, sleep, calls = self.base_retry_cli(event, [initial], sleeper=sleeper)
            self.assertEqual(result, 1, output)
            self.assertIn("wait interrupted", output)
            sleeper.assert_called_once_with(20)
            runs.assert_called_once()
            sleep.assert_not_called()
            self.assertNotIn("pull", calls)

    def test_base_match_first_attempt_retries_stale_runs_until_newer_match(self):
        old, new = self.base_run("main"), self.base_run("devel", 3)
        stale = {"total_count": 1, "workflow_runs": [old]}
        for action, recover_at in product(sorted(base_match.CI_EVENTS), (2, 6)):
            with self.subTest(action=action, recover_at=recover_at):
                result, output, runs, sleep, calls = self.base_retry_cli(self.base_event(action, "devel"),
                    [stale] * (recover_at - 1) + [{"total_count": 2, "workflow_runs": [new, old]}])
                self.assertEqual(result, 0, output)
                self.assertIn("BASEMATCH ci.yml run 3", output)
                self.assertEqual(runs.call_count, recover_at)
                self.assertEqual(sleep.call_count, recover_at - 1)
                self.assertTrue(all(call.args == (20,) for call in sleep.call_args_list))
                self.assertEqual(calls, ["runs", "sleep"] * (recover_at - 1) + ["runs", "pull", "require"])

    def test_base_match_first_attempt_retry_exhaustion_and_live_retarget_fail(self):
        stale = {"total_count": 1, "workflow_runs": [self.base_run("main")]}
        for action in sorted(base_match.CI_EVENTS):
            with self.subTest(action=action):
                result, output, runs, sleep, calls = self.base_retry_cli(self.base_event(action, "devel"), [stale] * 6)
                self.assertEqual(result, 1, output)
                self.assertIn("BASEMISMATCH", output)
                self.assertEqual(runs.call_count, 6)
                self.assertEqual(sleep.call_count, 5)
                self.assertEqual(calls, ["runs", "sleep"] * 5 + ["runs"])
        match = {"total_count": 1, "workflow_runs": [self.base_run("devel", 3)]}
        result, output, _, _, calls = self.base_retry_cli(self.base_event("opened", "devel"), [stale, match],
                                                        live=self.base_event(base="main")["pull_request"])
        self.assertEqual(result, 1, output)
        self.assertIn("stale event", output)
        self.assertEqual(calls[-2:], ["pull", "require"])

    def test_base_match_retry_never_accepts_disappeared_or_older_evidence(self):
        stale = {"total_count": 1, "workflow_runs": [self.base_run("main", 4)]}
        event, fork = self.fork_evidence()
        fork["id"] = 5
        for later in ({"total_count": 0, "workflow_runs": []},
                      {"total_count": 1, "workflow_runs": [self.base_run("devel", 3)]},
                      {"total_count": 1, "workflow_runs": [self.base_run("devel", 4)]},
                      {"total_count": 1, "workflow_runs": [fork]}):
            with self.subTest(later=later):
                result, output, _, sleep, calls = self.base_retry_cli(event, [stale] + [later] * 5)
                self.assertEqual(result, 1, output)
                self.assertNotIn("BASEMATCH", output)
                self.assertGreaterEqual(sleep.call_count, 1)
                self.assertNotIn("pull", calls)
        # Timestamp is primary; an increased id alone cannot supersede a run.
        older = {**self.base_run("devel", 5), "created_at": "2025-12-31T23:59:59Z"}
        result, output, _, _, _ = self.base_retry_cli(event, [stale] + [{"total_count": 1, "workflow_runs": [older]}] * 5)
        self.assertEqual(result, 1, output)
        # Seeing another stale run advances the floor, even if it disappears.
        newer_stale = {"total_count": 1, "workflow_runs": [self.base_run("main", 6)]}
        middle = {"total_count": 1, "workflow_runs": [self.base_run("devel", 5)]}
        result, output, runs, sleep, _ = self.base_retry_cli(event, [stale, newer_stale] + [middle] * 4)
        self.assertEqual(result, 1, output)
        self.assertEqual(runs.call_count, 6)
        self.assertEqual(sleep.call_count, 5)

    def test_base_match_retry_parameters_deadline_and_failures_are_bounded(self):
        event = self.base_event("opened", "devel")
        stale = {"total_count": 1, "workflow_runs": [self.base_run("main")]}
        result, output, runs, sleep, _ = self.base_retry_cli(event, [stale] * 2,
            environment={"BASE_MATCH_RETRY_ATTEMPTS": "2", "BASE_MATCH_RETRY_SECONDS": "1"})
        self.assertEqual(result, 1, output)
        self.assertEqual(runs.call_count, 2)
        sleep.assert_called_once_with(1)
        result, output, runs, sleep, _ = self.base_retry_cli(event, [stale],
            environment={"BASE_MATCH_RETRY_ATTEMPTS": "1"})
        self.assertEqual(result, 1, output)
        runs.assert_called_once()
        sleep.assert_not_called()
        for name in ("BASE_MATCH_RETRY_ATTEMPTS", "BASE_MATCH_RETRY_SECONDS"):
            for value in ("", "0", "-1", "1.5", "nan", "inf", "9" * 5000,
                          "7" if name.endswith("ATTEMPTS") else "21"):
                with self.subTest(name=name, value=value[:30]):
                    result, output, runs, sleep, _ = self.base_retry_cli(event, [], environment={name: value})
                    self.assertEqual(result, 1, output)
                    self.assertIn("invalid " + name, output)
                    runs.assert_not_called()
                    sleep.assert_not_called()
        for clock, count in (([0, 130], 0), ([0, 0, 150], 1)):
            with self.subTest(clock=clock):
                result, output, runs, sleep, _ = self.base_retry_cli(event, [stale], clock=clock)
                self.assertEqual(result, 1, output)
                self.assertIn("deadline expired", output)
                self.assertEqual(runs.call_count, 1)
                self.assertEqual(sleep.call_count, count)
        matching = {"total_count": 1, "workflow_runs": [self.base_run("devel", 3)]}
        result, output, _, sleep, calls = self.base_retry_cli(event, [matching], clock=[0, 150])
        self.assertEqual(result, 1, output)
        self.assertIn("deadline expired", output)
        sleep.assert_not_called()
        self.assertNotIn("pull", calls)
        for failure in (OSError("denied"), TimeoutError("deadline"), base_match.URLError("unavailable"),
                        IncompleteRead(b"{", 10), {"total_count": 1, "workflow_runs": []}, None):
            with self.subTest(failure=failure):
                result, output, runs, sleep, calls = self.base_retry_cli(event, [stale, failure])
                self.assertEqual(result, 1, output)
                self.assertIn("failed closed", output)
                self.assertEqual(runs.call_count, 2)
                sleep.assert_called_once_with(20)
                self.assertNotIn("pull", calls)
        # Exercise the explicit sleep seam, including a failed wait.
        sleeper = MagicMock(side_effect=OSError("wait interrupted"))
        result, output, runs, sleep, calls = self.base_retry_cli(event, [stale], sleeper=sleeper)
        self.assertEqual(result, 1, output)
        self.assertIn("wait interrupted", output)
        sleeper.assert_called_once_with(20)
        runs.assert_called_once()
        sleep.assert_not_called()
        self.assertNotIn("pull", calls)
        # Edits and reruns keep their single lookup even with invalid retry env.
        for action, attempt in (("edited", "1"), ("opened", "2")):
            result, output, runs, sleep, _ = self.base_retry_cli({**event, "action": action}, [stale], attempt=attempt,
                environment={"BASE_MATCH_RETRY_ATTEMPTS": "invalid"})
            self.assertEqual(result, 1, output)
            runs.assert_called_once()
            sleep.assert_not_called()

    def test_base_match_paginated_retry_deadline_bounds_requests(self):
        for clock, requested in (([150], 0), ([0, 150], 1), ([0, 0, 150], 1)):
            opener = MagicMock(return_value=io.BytesIO(json.dumps({"total_count": 101,
                "workflow_runs": [self.base_run()] * 100}).encode()))
            with self.subTest(clock=clock), patch.object(time, "monotonic", side_effect=clock), \
                    self.assertRaisesRegex(TimeoutError, "deadline expired"):
                base_match.fetch_runs("owner/repo", "a" * 40, "token", opener, deadline=150)
            self.assertEqual(opener.call_count, requested)
        opener = MagicMock(return_value=io.BytesIO(b'{"total_count": 0, "workflow_runs": []}'))
        with patch.object(time, "monotonic", return_value=145):
            self.assertEqual(base_match.fetch_runs("owner/repo", "a" * 40, "token", opener, deadline=150)["total_count"], 0)
        self.assertEqual(opener.call_args.kwargs["timeout"], 5)

    @patch.dict(os.environ, GITHUB_RUN_ATTEMPT="1")
    def test_base_match_first_attempt_and_rerun_after_round_trip_require_newest_ci(self):
        devel = self.base_run("devel", 2)
        main = self.base_run("main", 3)
        initial = {"total_count": 1, "workflow_runs": [devel]}
        empty = {"total_count": 0, "workflow_runs": []}
        for action in sorted(base_match.CI_EVENTS):
            opened = self.base_event(action, "devel")
            with self.subTest(action=action):
                result, output = self.base_injected_cli(opened, empty)
                self.assertEqual(result, 0, output)
                result, output = self.base_injected_cli(self.base_event(base="main"), initial)
                self.assertEqual(result, 1, output)
                self.assertIn("BASEMISMATCH", output)
                result, output = self.base_injected_cli(self.base_event(action, "main"),
                                                       {"total_count": 1, "workflow_runs": [main]})
                self.assertEqual(result, 0, output)
                for runs in ([devel, main], [main, devel]):
                    latest = {"total_count": 2, "workflow_runs": runs}
                    result, output = self.base_injected_cli(self.base_event(base="devel"), latest)
                    self.assertEqual(result, 1, output)
                    self.assertIn("BASEMISMATCH", output)
                    for attempt in ("1", "2"):
                        with self.subTest(attempt=attempt), patch.dict(os.environ, GITHUB_RUN_ATTEMPT=attempt):
                            result, output = self.base_injected_cli(opened, latest)
                            self.assertEqual(result, 1, output)
                            self.assertIn("BASEMISMATCH ci.yml run 3 base='main'", output)
                            self.assertNotIn("BASEMATCH", output)

    def test_base_match_first_attempt_and_rerun_accept_newest_matching_ci(self):
        for action, base, draft, attempt in product((*sorted(base_match.CI_EVENTS), "edited"),
                                                    ("main", "devel"), (True, False), ("1", "2")):
            event = self.base_event(action, base, draft=draft)
            old_base = "main" if base == "devel" else "devel"
            runs = [self.base_run(old_base, 2), self.base_run(base, 3), self.base_run(old_base, 4, 18)]
            # Re-running the older CI cannot make its recorded base newer.
            runs[0]["run_attempt"] = 99
            with self.subTest(action=action, base=base, draft=draft, attempt=attempt):
                result, output = self.base_injected_cli(event, {"total_count": 3, "workflow_runs": runs}, attempt)
                self.assertEqual(result, 0, output)
                self.assertIn(f"BASEMATCH ci.yml run 3 base={base!r}", output)

    def test_base_match_first_attempt_empty_listing_and_attempt_override_wins(self):
        empty = {"total_count": 0, "workflow_runs": []}
        for action, base, draft in product(sorted(base_match.CI_EVENTS), ("main", "devel"), (True, False)):
            event = self.base_event(action, base, draft=draft)
            for attempt in ("1", "01", "0001"):
                with self.subTest(action=action, base=base, draft=draft, attempt=attempt), \
                        patch.dict(os.environ, GITHUB_RUN_ATTEMPT="x"):
                    result, output = self.base_injected_cli(event, empty, attempt)
                    self.assertEqual(result, 0, output)
                    self.assertIn(f"{action} starts CI", output)
        with patch.dict(os.environ, {}, clear=True):
            result, output = self.base_injected_cli(self.base_event("opened", "devel"), empty)
        self.assertEqual(result, 0, output)
        with patch.dict(os.environ, GITHUB_RUN_ATTEMPT="1"):
            result, output = self.base_injected_cli(self.base_event("opened", "devel"), empty, "2")
        self.assertEqual(result, 1, output)
        self.assertIn("failed closed", output)

    def test_base_match_invalid_run_attempt_fails_closed(self):
        invalid = ("0", "-1", "x", "", "00", "+1", "1.0", "1e2", " 1", "1 ", "1\n", "\u0661")
        for action, attempt, source in product((*sorted(base_match.CI_EVENTS), "edited"), invalid, ("cli", "env")):
            event = self.base_event(action)
            api = {"total_count": 1, "workflow_runs": [self.base_run("main")]}
            with self.subTest(action=action, attempt=attempt, source=source), \
                    patch.dict(os.environ, GITHUB_RUN_ATTEMPT=attempt):
                result, output = self.base_injected_cli(event, api, attempt if source == "cli" else None)
                self.assertEqual(result, 1, output)
                self.assertIn("invalid run attempt: expected a positive decimal integer", output)
                self.assertNotIn("BASEMATCH", output)
        for attempt in (*invalid, None, 0, 1, True):
            with self.subTest(attempt=attempt), self.assertRaisesRegex(ValueError, "invalid run attempt"):
                base_match.evaluate(self.base_event("opened"), None, attempt)
        for attempt in ("2", "02", "9" * 5000):
            with self.subTest(attempt=attempt[:20]):
                self.assertIn("ci.yml run 2", base_match.evaluate(self.base_event("opened"),
                              {"total_count": 1, "workflow_runs": [self.base_run("main")]}, attempt))

    def test_base_match_first_attempt_and_rerun_invalid_listing_fail_closed(self):
        valid = self.base_run("main")
        invalid = (None, "{", "null", "{}",
                   {"workflow_runs": []}, {"total_count": 0},
                   {"total_count": False, "workflow_runs": []},
                   {"total_count": -1, "workflow_runs": []},
                   {"total_count": 0, "workflow_runs": {}},
                   {"total_count": 0, "workflow_runs": None},
                   {"total_count": 1, "workflow_runs": []},
                   {"total_count": 1, "workflow_runs": [{**valid, "pull_requests": []}]},
                   {"total_count": 1, "workflow_runs": [{**valid, "pull_requests": [{"number": 17}]}]},
                   {"total_count": 1, "workflow_runs": [self.base_run("main", 2, 18)]},
                   {"total_count": 1, "workflow_runs": [{**valid, "head_sha": "b" * 40}]})
        for action, api, attempt in product(sorted(base_match.CI_EVENTS), invalid, ("1", "2")):
            with self.subTest(action=action, api=api, attempt=attempt):
                result, output = self.base_injected_cli(self.base_event(action), api, attempt)
                self.assertEqual(result, 1, output)
                self.assertIn("failed closed", output)
                self.assertNotIn("BASEMATCH", output)
        for action in (*sorted(base_match.CI_EVENTS), "edited"):
            with self.subTest(action=action, empty=True):
                result, output = self.base_injected_cli(self.base_event(action),
                                                       {"total_count": 0, "workflow_runs": []}, "2")
                self.assertEqual(result, 1, output)
                self.assertIn("no ci.yml pull_request run", output)
                self.assertNotIn("BASEMATCH", output)

    def test_base_match_first_attempt_and_rerun_fetch_evidence_before_final_live_check(self):
        event = self.base_event("opened", "devel")
        matching = {"total_count": 1, "workflow_runs": [self.base_run("devel")]}
        cases = list(product((*sorted(base_match.CI_EVENTS), "edited"), (("1", matching), ("2", matching))))
        cases.extend((action, ("1", {"total_count": 0, "workflow_runs": []}))
                     for action in sorted(base_match.CI_EVENTS))
        for action, (attempt, api) in cases:
            event["action"] = action
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "event.json"
                path.write_text(json.dumps(event), encoding="utf-8")
                for error in (OSError("denied"), TimeoutError("deadline"), base_match.URLError("unavailable"),
                              IncompleteRead(b"{", 10)):
                    with self.subTest(action=action, attempt=attempt, api=api, error=error), \
                            patch.object(base_match, "fetch_runs", side_effect=error) as runs, \
                            patch.object(base_match, "fetch_pull") as pull, \
                            patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                        self.assertEqual(base_match.main(["--event", str(path), "--run-attempt", attempt]), 1)
                        runs.assert_called_once()
                        pull.assert_not_called()
                        self.assertIn("failed closed", output.getvalue())
                        self.assertNotIn("BASEMATCH", output.getvalue())
                for live in (event["pull_request"], self.base_event(base="main")["pull_request"],
                             {**event["pull_request"], "head": {"sha": "b" * 40}}, {}):
                    calls = MagicMock()
                    with self.subTest(action=action, attempt=attempt, api=api, live=live), \
                            patch.object(base_match, "fetch_runs", return_value=api) as runs, \
                            patch.object(base_match, "fetch_pull", return_value=live) as pull, \
                            patch.object(base_match, "require_live", wraps=base_match.require_live) as require, \
                            patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                        calls.attach_mock(runs, "runs")
                        calls.attach_mock(pull, "pull")
                        calls.attach_mock(require, "require")
                        result = base_match.main(["--event", str(path), "--run-attempt", attempt])
                    self.assertEqual([call[0] for call in calls.mock_calls], ["runs", "pull", "require"])
                    self.assertEqual(result, 0 if live == event["pull_request"] else 1, output.getvalue())
                    if result:
                        self.assertIn("failed closed", output.getvalue())
                        self.assertNotIn("BASEMATCH", output.getvalue())

    def test_base_match_stale_rerun_after_retarget_fails(self):
        live = self.base_event(base="devel")["pull_request"]
        for action in (*sorted(base_match.CI_EVENTS), "edited"):
            with self.subTest(action=action):
                result, output, _ = self.base_live_cli(self.base_event(action), json.dumps(live).encode())
                self.assertEqual(result, 1, output)
                self.assertIn("stale event", output)
                self.assertIn("re-trigger CI", output)
                self.assertNotIn("BASEMATCH", output)

    def test_base_match_stale_rerun_after_push_fails(self):
        live = self.base_event()["pull_request"]
        live["head"]["sha"] = "b" * 40
        for action in (*sorted(base_match.CI_EVENTS), "edited"):
            with self.subTest(action=action):
                result, output, _ = self.base_live_cli(self.base_event(action), json.dumps(live).encode())
                self.assertEqual(result, 1, output)
                self.assertIn("stale event", output)
                self.assertIn("re-trigger CI", output)
                self.assertNotIn("BASEMATCH", output)

    def test_base_match_outside_ci_branch_filter_fails_closed(self):
        for action, base in product((*sorted(base_match.CI_EVENTS), "edited"), ("release", "", "Main")):
            event = self.base_event(action, base)
            with self.subTest(action=action, base=base):
                result, output, calls = self.base_live_cli(event, json.dumps(event["pull_request"]).encode())
                self.assertEqual(result, 1, output)
                self.assertIn("failed closed", output)
                if base:
                    self.assertIn("CI does not run for base", output)
                self.assertNotIn("BASEMATCH", output)
                self.assertEqual(calls, [])

    def test_base_match_live_api_failure_and_malformed_response_fail_closed(self):
        valid = self.base_event()["pull_request"]
        invalid = [None, [], {}, {**valid, "number": True}, {**valid, "number": 0},
                   {**valid, "number": "17"}, {**valid, "number": 18},
                   {**valid, "head": None}, {**valid, "head": {}},
                   {**valid, "base": []}, {**valid, "base": {}}]
        invalid.extend({**valid, "head": {"sha": head}} for head in (None, "", "a" * 39, 42))
        invalid.extend({**valid, "base": {"ref": base}} for base in (None, "", 42))
        payloads = [json.dumps(data).encode() for data in invalid]
        payloads.extend((b"", b"{", b"\xff", b"[" * 1100 + b"]" * 1100,
                         b"x" * (base_match.MAX_PAGE_BYTES + 1)))
        errors = (OSError("denied"), TimeoutError("deadline"), base_match.URLError("unavailable"),
                  IncompleteRead(b"{", 10))
        for action in (*sorted(base_match.CI_EVENTS), "edited"):
            for payload, error in [*((payload, None) for payload in payloads),
                                   *((b"", error) for error in errors)]:
                with self.subTest(action=action, payload=payload[:80], error=error):
                    result, output, _ = self.base_live_cli(self.base_event(action), payload, error)
                    self.assertEqual(result, 1, output)
                    self.assertIn("failed closed", output)
                    self.assertNotIn("BASEMATCH", output)
            result, output, calls = self.base_live_cli(self.base_event(action), json.dumps(valid).encode())
            self.assertEqual(result, 0, output)
            self.assertEqual(len(calls), 1)
            args, kwargs = calls[0]
            self.assertEqual(args[0].full_url, "https://api.github.com/repos/owner/repo/pulls/17")
            self.assertEqual(args[0].get_method(), "GET")
            self.assertEqual(args[0].get_header("Authorization"), "Bearer token")
            self.assertEqual(args[0].get_header("Accept"), "application/vnd.github+json")
            self.assertEqual(args[0].get_header("X-github-api-version"), "2022-11-28")
            self.assertEqual(kwargs, {"timeout": 20})
        for repository, number, token in (("../repo", 17, "token"), ("owner/..", 17, "token"),
                                          ("owner/repo", 17, ""), ("owner/repo", True, "token"),
                                          ("owner/repo", 0, "token"), ("owner/repo", "17", "token")):
            with self.subTest(repository=repository, number=number, token=token), self.assertRaises(ValueError):
                base_match.fetch_pull(repository, number, token,
                                      MagicMock(side_effect=AssertionError("unexpected request")))
        response = MagicMock(wraps=io.BytesIO(json.dumps(valid).encode()))
        with patch.object(base_match, "urlopen", return_value=closing(response)):
            self.assertEqual(base_match.fetch_pull("owner/repo", 17, "token"), valid)
        self.assertEqual(response.read1.call_args_list[0].args, (base_match.READ_CHUNK_BYTES,))
        response.read.assert_not_called()

    def test_base_match_slow_response_body_stops_at_the_retry_deadline(self):
        clock = [0.0]

        class Drip:
            reads = 0

            def read1(self, size):
                Drip.reads += 1
                clock[0] += 10.0
                return b" "

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

        with patch.object(base_match.time, "monotonic", side_effect=lambda: clock[0]):
            with self.assertRaises(TimeoutError):
                base_match.fetch_json("https://api.github.com/x", "token",
                                      lambda *args, **kwargs: Drip(), deadline=150.0)
        self.assertEqual(Drip.reads, 15)
        self.assertLessEqual(clock[0], 150.0)

        def opener(*args, **kwargs):
            return io.BytesIO(b"[" + b" " * (3 * base_match.READ_CHUNK_BYTES) + b"]")

        self.assertEqual(base_match.fetch_json("https://api.github.com/x", "token", opener), [])

    def test_base_match_ci_branch_filter_matches_workflow(self):
        trigger = self.workflow.split("  pull_request:\n", 1)[1].split("  workflow_dispatch:", 1)[0]
        branches = value(trigger, "branches", 4)
        self.assertRegex(branches, r"^\[[A-Za-z0-9_-]+(?:, [A-Za-z0-9_-]+)*\]$")
        self.assertEqual(base_match.CI_BASES, frozenset(branches[1:-1].split(", ")))
        self.assertIsNone(value(trigger, "branches-ignore", 4))

    def test_base_retarget_concurrency_never_cancels_running_guard(self):
        workflow = self.retarget_workflow()
        context = {"github.workflow": "Base retarget", "github.event_name": "pull_request",
                   "github.event.pull_request.number": 17}
        self.assertEqual(actions_eval(value(workflow, "group", 2), context), "Base retarget-17")
        self.assertEqual(value(workflow, "cancel-in-progress", 2), "false")

    def test_base_match_retarget_and_title_edit_require_new_ci(self):
        old = self.base_run()
        api = {"total_count": 1, "workflow_runs": [old]}
        for changes in ({"base": {"ref": {"from": "devel"}}}, {"title": {"from": "old"}},
                        {"body": {"from": "old"}}, {}, None):
            event = {**self.base_event(), "changes": changes}
            with self.subTest(changes=changes), self.assertRaisesRegex(ValueError, "BASEMISMATCH"):
                base_match.evaluate(event, api)
        new = self.base_run("main", 3)
        for runs in ([old, new], [new, old]):
            self.assertIn("run 3 base='main'", base_match.evaluate(
                self.base_event(), {"total_count": 2, "workflow_runs": runs}))
        # A later attempt of an older run does not create newer base evidence.
        old["run_attempt"] = 99
        self.assertIn("run 3", base_match.evaluate(self.base_event(),
                      {"total_count": 2, "workflow_runs": [old, new]}))
        new["created_at"] = "2025-12-31T23:59:59Z"
        with self.assertRaisesRegex(ValueError, "BASEMISMATCH"):
            base_match.evaluate(self.base_event(), {"total_count": 2, "workflow_runs": [old, new]})

    def test_base_match_never_retargeted_on_every_event_including_drafts(self):
        for action, draft, base in product((*sorted(base_match.CI_EVENTS), "edited"), (True, False), ("main", "devel")):
            event = self.base_event(action, base, draft=draft)
            api = {"total_count": 1, "workflow_runs": [self.base_run(base)]}
            with self.subTest(action=action, draft=draft, base=base):
                self.assertIn("BASEMATCH", base_match.evaluate(event, api))
                self.assertIn(f"base={base!r}", base_match.evaluate(event, api))

    def test_base_match_missing_invalid_and_unrelated_evidence_fails_closed(self):
        mutations = ({"pull_requests": []}, {"pull_requests": None}, {"pull_requests": [{}]},
                     {"pull_requests": [{"number": 17}]},
                     {"pull_requests": [{"number": 17, "base": {}}]},
                     {"pull_requests": [{"number": 17, "base": None}]},
                     {"pull_requests": [{"number": 17, "base": {"ref": ""}}]},
                     {"pull_requests": [{"number": 17, "base": {"ref": None}}]},
                     {"pull_requests": [{"number": 17, "base": {"ref": 42}}]},
                     {"pull_requests": [{"number": 18, "base": {"ref": "main"}}]},
                     {"pull_requests": [*self.base_run()["pull_requests"]] * 2},
                     {"event": "push"}, {"head_sha": "b" * 40}, {"id": True},
                     {"created_at": "unknown"})
        for action, mutation in product((*sorted(base_match.CI_EVENTS), "edited"), mutations):
            with self.subTest(action=action, mutation=mutation), self.assertRaises((ValueError, KeyError, TypeError)):
                base_match.evaluate(self.base_event(action), {"total_count": 1,
                                    "workflow_runs": [{**self.base_run("main"), **mutation}]})
        for api in ({"total_count": 0, "workflow_runs": []}, {"total_count": 1, "workflow_runs": []},
                    {"total_count": True, "workflow_runs": []}, {"total_count": 0, "workflow_runs": {}},
                    {"total_count": 2, "workflow_runs": [self.base_run()] * 2}):
            with self.subTest(api=api), self.assertRaises(ValueError):
                base_match.evaluate(self.base_event(), api)
        unknown = {**self.base_run("main", 4), "pull_requests": []}
        with self.assertRaisesRegex(ValueError, "no usable"):
            base_match.evaluate(self.base_event(), {"total_count": 2,
                                "workflow_runs": [self.base_run("main"), unknown]})
        # Runs for another PR sharing the head must not mask this PR's newest run.
        self.assertIn("run 2", base_match.evaluate(self.base_event(), {"total_count": 2,
                      "workflow_runs": [self.base_run("devel", 3, 18), self.base_run("main")]}))
        for mutation in ({"action": "closed"}, {"pull_request": {}},
                         {"pull_request": {**self.base_event()["pull_request"], "number": True}}):
            with self.subTest(mutation=mutation), self.assertRaises((ValueError, KeyError)):
                base_match.evaluate({**self.base_event(), **mutation}, None)

    def test_base_match_api_reads_all_pages_and_refuses_partial_data(self):
        requests = []
        def opener(request, timeout):
            requests.append(request)
            self.assertEqual(timeout, 20)
            self.assertIn("head_sha=" + "a" * 40, request.full_url)
            self.assertIn("event=pull_request", request.full_url)
            self.assertIn("/actions/workflows/ci.yml/runs?", request.full_url)
            self.assertEqual(request.get_header("Authorization"), "Bearer token")
            runs = [self.base_run("devel", i + 1) for i in range(100)] if len(requests) == 1 else [self.base_run("main", 101)]
            return io.BytesIO(json.dumps({"total_count": 101, "workflow_runs": runs}).encode())
        api = base_match.fetch_runs("owner/repo", "a" * 40, "token", opener)
        self.assertEqual(len(requests), 2)
        self.assertTrue(requests[1].full_url.endswith("page=2"))
        self.assertIn("run 101", base_match.evaluate(self.base_event(), api))
        for data in ({"total_count": 1001, "workflow_runs": []},
                     {"total_count": 1, "workflow_runs": []},
                     {"total_count": 0, "workflow_runs": [self.base_run()]},
                     {"total_count": True, "workflow_runs": []},
                     {"total_count": 0, "workflow_runs": None},
                     {"total_count": 101, "workflow_runs": [self.base_run()] * 101}):
            with self.subTest(data=data), self.assertRaises(ValueError):
                base_match.fetch_runs("owner/repo", "a" * 40, "token",
                                      lambda *args, **kwargs: io.BytesIO(json.dumps(data).encode()))
        pages = [{"total_count": 101, "workflow_runs": [self.base_run()] * 100},
                 {"total_count": 102, "workflow_runs": [self.base_run()]}]
        with self.assertRaisesRegex(ValueError, "changed during pagination"):
            base_match.fetch_runs("owner/repo", "a" * 40, "token",
                                  lambda *args, **kwargs: io.BytesIO(json.dumps(pages.pop(0)).encode()))
        for count, batch_size, expected in ((0, 0, 0), (1000, 100, 1000), (1000, 1, None)):
            calls = []
            def bounded_opener(*args, **kwargs):
                calls.append(1)
                runs = [self.base_run("main", (len(calls) - 1) * batch_size + index + 1)
                        for index in range(batch_size)]
                return io.BytesIO(json.dumps({"total_count": count, "workflow_runs": runs}).encode())
            with self.subTest(count=count, batch_size=batch_size):
                if expected is None:
                    with self.assertRaisesRegex(ValueError, "pagination limit"):
                        base_match.fetch_runs("owner/repo", "a" * 40, "token", bounded_opener)
                else:
                    complete = base_match.fetch_runs("owner/repo", "a" * 40, "token", bounded_opener)
                    self.assertEqual(len(complete["workflow_runs"]), expected)
                self.assertEqual(len(calls), 1 if count == 0 else 10)
        for repository, head, token in (("../repo", "a" * 40, "token"),
                                        ("owner/repo", "bad", "token"), ("owner/repo", "a" * 40, "")):
            with self.subTest(repository=repository, head=head, token=token), self.assertRaises(ValueError):
                base_match.fetch_runs(repository, head, token, MagicMock(side_effect=AssertionError("unexpected request")))
        for payload in (b"{", b"x" * (base_match.MAX_PAGE_BYTES + 1)):
            with self.subTest(size=len(payload)), self.assertRaises(ValueError):
                base_match.fetch_runs("owner/repo", "a" * 40, "token",
                                      lambda *args, **kwargs: io.BytesIO(payload))
        with self.assertRaises(TimeoutError):
            base_match.fetch_runs("owner/repo", "a" * 40, "token", MagicMock(side_effect=TimeoutError("deadline")))

    def test_base_match_cli_injected_json_and_error_messages(self):
        with tempfile.TemporaryDirectory() as directory:
            event_path, api_path = Path(directory) / "event.json", Path(directory) / "api.json"
            pr_path = Path(directory) / "pr.json"
            pr_path.write_text(json.dumps(self.base_event()["pull_request"]), encoding="utf-8")
            event_path.write_text(json.dumps(self.base_event()), encoding="utf-8")
            api_path.write_text(json.dumps({"total_count": 1, "workflow_runs": [self.base_run()]}), encoding="utf-8")
            argv = ["--event", str(event_path), "--api-json", str(api_path), "--pr-json", str(pr_path)]
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(base_match.main(argv), 1)
                self.assertIn("BASEMISMATCH", output.getvalue())
                for action in base_match.CI_EVENTS:
                    self.assertIn(action, output.getvalue())
            api_path.write_text(json.dumps({"total_count": 1, "workflow_runs": [self.base_run("main")]}), encoding="utf-8")
            process = subprocess.run([sys.executable, "-I", "-B", str(ROOT / "tools/ci/base_match.py"), *argv],
                                     capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
            self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            for payload in ("{", "null", "{}", json.dumps(self.base_event(base="devel")["pull_request"])):
                pr_path.write_text(payload, encoding="utf-8")
                with self.subTest(live=payload), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(base_match.main(argv), 1)
                    self.assertIn("failed closed", output.getvalue())
                    self.assertNotIn("BASEMATCH", output.getvalue())
            pr_path.unlink()
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(base_match.main(argv), 1)
                self.assertIn("failed closed", output.getvalue())
            pr_path.write_text(json.dumps(self.base_event()["pull_request"]), encoding="utf-8")
            for action in sorted(base_match.CI_EVENTS):
                event_path.write_text(json.dumps(self.base_event(action)), encoding="utf-8")
                with self.subTest(action=action), patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(event_path),
                                                     "GITHUB_RUN_ATTEMPT": "1"}), \
                        patch.object(base_match, "fetch_runs", return_value={"total_count": 0,
                                     "workflow_runs": []}) as runs, \
                        patch.object(base_match, "fetch_pull", return_value=self.base_event()["pull_request"]) as live, \
                        patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(base_match.main([]), 0)
                    runs.assert_called_once()
                    live.assert_called_once()
                    self.assertIn("Checking base='main'", output.getvalue())
                    self.assertIn("BASEMATCH", output.getvalue())
            event_path.write_text(json.dumps(self.base_event()), encoding="utf-8")
            for payload in ("{", "null", "{}"):
                api_path.write_text(payload, encoding="utf-8")
                with self.subTest(payload=payload), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(base_match.main(argv), 1)
                    self.assertIn("failed closed", output.getvalue())
            api_path.unlink()
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(base_match.main(argv), 1)
                self.assertIn("failed closed", output.getvalue())
            for error in (TimeoutError("deadline"), base_match.URLError("denied")):
                with patch.object(base_match, "fetch_runs", side_effect=error), \
                        patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(base_match.main(["--event", str(event_path)]), 1)
                    self.assertIn("failed closed", output.getvalue())

            for payload in ("{", "null", "{}"):
                event_path.write_text(payload, encoding="utf-8")
                with self.subTest(event=payload), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(base_match.main(["--event", str(event_path)]), 1)
                    self.assertIn("failed closed", output.getvalue())
            event_path.unlink()
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(base_match.main(["--event", str(event_path)]), 1)
                self.assertIn("failed closed", output.getvalue())
            with patch.dict(os.environ, {}, clear=True), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(base_match.main([]), 1)
                self.assertIn("missing event JSON", output.getvalue())

    def test_required_context_job_names_are_literal_and_produced_on_pull_requests(self):
        for filename, required in REQUIRED_CONTEXT_JOBS.items():
            workflow = (ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
            self.assertIn("  pull_request:\n", workflow)
            blocks = jobs(workflow)
            for job_id, context in required.items():
                # Matrix producers have separate expanded contexts; fixed required
                # contexts must remain literal even when a job is skipped.
                if "${{" in context:
                    continue
                with self.subTest(workflow=filename, job=job_id, context=context):
                    name = value(blocks[job_id], "name", 4)
                    self.assertNotIn("${{", name)
                    self.assertEqual(name, context)
                    if filename == "ci.yml":
                        self.assertTrue(self.admitted(blocks[job_id], self.context(action="synchronize")))

    def test_metadata_edit_concurrency_is_unique_and_cannot_cancel_validation(self):
        group = value(self.workflow, "group", 2)
        cancellation = value(self.workflow, "cancel-in-progress", 2)
        normal = self.context(action="synchronize")
        normal_group = self.expression(group, normal)
        self.assertEqual(normal_group, "CI-refs/pull/example/merge")
        self.assertIs(self.expression(cancellation, normal), True)
        for changes in (None, {}, {"title": {}}, {"body": {}}, {"base": None}, {"base": ""}):
            groups = []
            for run_id in (1, 2):
                context = self.context(changes=changes, run_id=run_id)
                groups.append(self.expression(group, context))
                self.assertNotEqual(groups[-1], normal_group)
                self.assertIs(self.expression(cancellation, context), False)
            self.assertNotEqual(*groups)
        for changes in ({"base": {}}, {"base": {"ref": {"from": "devel"}}}):
            context = self.context(changes=changes)
            self.assertEqual(self.expression(group, context), normal_group)
            self.assertIs(self.expression(cancellation, context), True)
        for event, base, expected in (("push", "devel", "CI-refs/heads/devel-push"),
                                      ("push", "main", "CI-refs/heads/main-same-sha-1"),
                                      ("workflow_dispatch", "main", "CI-manual-1")):
            context = self.context(event=event, base=base)
            self.assertEqual(self.expression(group, context), expected)
            self.assertIs(self.expression(cancellation, context), False)


class WorkflowPublishedReleasePolicyTests(unittest.TestCase):
    def test_release_notes_body_is_validated_before_creation(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        step = workflow.split("- name: Create source-only GitHub release", 1)[1].split("\n  binary-linux:", 1)[0]
        self.assertNotIn("--generate-notes", step)
        self.assertIn("/releases/generate-notes", step)
        self.assertIn('--notes-file "$notes"', step)
        self.assertLess(step.index('python3 -I -B tools/release/release_notes.py "$notes"'),
                        step.index("gh release create"))
        import ci_paths
        self.assertIn("tools/release/test_release_notes.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/release/release_notes.py", ci_paths.CI_ENTRYPOINTS)

    def test_binary_sbom_generation_binds_each_released_package(self):
        blocks = jobs((ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8"))
        for platform, package, version in (
                ("linux", "build/package/luminumbra-*.tar.gz", '"${GITHUB_REF_NAME#v}"'),
                ("windows", "$archive.FullName", "$env:GITHUB_REF_NAME.TrimStart('v')")):
            with self.subTest(platform=platform):
                block = blocks[f"binary-{platform}"]
                line = next(line for line in block.splitlines() if "tools/release/generate_sbom.py" in line)
                self.assertIn("--root build/stage", line)
                self.assertIn(f"--name luminumbra-{platform}", line)
                self.assertIn(f"--version {version}", line)
                self.assertIn(f"--package-file {package}", line)
                self.assertIn(f"--output build/package/luminumbra-{platform}.spdx.json", line)

    def test_source_sbom_validation_uses_tagged_commit_epoch(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        step = workflow.split("- name: Validate SPDX schema, semantics, and source archive bytes", 1)[1]
        step = step.split("- name: Attest source artifacts", 1)[0]
        self.assertIn("tools/release/validate_sbom.py", step)
        self.assertIn('source_date_epoch="$(git show -s --format=%ct "${GITHUB_REF_NAME}^{commit}")"', step)
        self.assertIn('--source-date-epoch "$source_date_epoch"', step)
        # The package identity is derived from the tag, matching the generate step, never from the inventory.
        self.assertIn("--package-name luminumbra-source", step)
        self.assertIn('--package-version "${GITHUB_REF_NAME#v}"', step)
        generate = workflow.split("tools/release/generate_sbom.py \\\n", 1)[1].split("--output", 1)[0]
        self.assertIn('--name luminumbra-source --version "${GITHUB_REF_NAME#v}"', generate)

    def workflow(self):
        path = ROOT / ".github/workflows/verify-release.yml"
        self.assertTrue(path.is_file(), "published releases need an independent verification workflow")
        return path.read_text(encoding="utf-8")

    def test_verification_runs_only_after_publication(self):
        workflow = self.workflow()
        self.assertEqual(value(workflow, "name", 0), "Verify published release")
        self.assertIn("tools/release/verify_release.py", workflow)
        for name in ("release.yml", "release-cut.yml"):
            self.assertNotIn("verify_release.py", (ROOT / ".github/workflows" / name).read_text(encoding="utf-8"))
        triggers = workflow.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"^  ([\w_]+):", triggers, re.MULTILINE),
                         ["workflow_run", "workflow_dispatch"])
        cut = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        self.assertIn(f"workflows: [{value(cut, 'name', 0)}]", triggers)
        self.assertIn("types: [completed]", triggers)
        self.assertIn("      tag:", triggers)
        self.assertIn("      expected_commit:", triggers)
        self.assertIn("        required: true", triggers)

    def test_runner_admission_is_trusted_and_resolved(self):
        blocks = jobs(self.workflow())
        self.assertEqual(set(blocks), {"resolve", "verify"})
        self.assertEqual(value(blocks["resolve"], "runs-on", 4), "ubuntu-24.04")
        verify = blocks["verify"]
        self.assertEqual(value(verify, "runs-on", 4), "[self-hosted, windows, x64, lum-windows]")
        self.assertEqual(value(verify, "needs", 4), "resolve")
        guard = value(verify, "if", 4)
        for condition in ("needs.resolve.outputs.tag != ''", "github.event_name == 'workflow_dispatch'",
                          "github.ref == 'refs/heads/main'", "github.ref == 'refs/heads/devel'",
                          "github.event_name == 'workflow_run'",
                          "github.event.workflow_run.conclusion == 'success'",
                          "github.event.workflow_run.head_branch == github.event.repository.default_branch",
                          "github.event.workflow_run.head_repository.full_name == github.repository"):
            self.assertIn(condition, guard)
        self.assertIn("python3 -I -B tools/release/resolve_release_target.py", blocks["resolve"])
        self.assertIn("tag: ${{ steps.target.outputs.tag }}", blocks["resolve"])
        self.assertIn("commit: ${{ steps.target.outputs.commit }}", blocks["resolve"])

    def test_permissions_pins_and_shell_input_boundaries(self):
        workflow = self.workflow()
        self.assertEqual(workflow.split("\npermissions:\n", 1)[1].split("\n\n", 1)[0],
                         "  contents: read")
        self.assertNotIn("secrets.", workflow)
        self.assertNotIn("id-token:", workflow)
        self.assertNotRegex(workflow, r": write\b")
        self.assertIn("cancel-in-progress: false", workflow)
        self.assertIn("inputs.tag || github.event.workflow_run.id", workflow)
        expected_permissions = {
            "resolve": {"contents": "read", "actions": "read"},
            "verify": {"contents": "read", "actions": "read", "attestations": "read"},
        }
        for name, job in jobs(workflow).items():
            permissions = re.search(r"^    permissions:\n((?:      [^\n]+\n)+)", job, re.MULTILINE)[1]
            self.assertEqual(dict(re.findall(r"      ([\w-]+): (\w+)", permissions)), expected_permissions[name])
            for step in steps(job):
                action = value(step, "uses", 8)
                if action == "./tools/ci/packages":
                    # Local action is part of the same SHA-bound trusted scripts checkout.
                    self.assertEqual(name, "verify")
                    self.assertLess(job.index("ref: ${{ github.sha }}"), job.index(step))
                    self.assertEqual(value(step, "list", 10), "pip/requirements-sbom.txt")
                    nested = (ROOT / "tools/ci/packages/action.yml").read_text(encoding="utf-8")
                    for remote in re.findall(r"^ +(?:- )?uses: (.*)$", nested, re.M):
                        self.assertRegex(remote, r"^actions/cache/(restore|save)@[0-9a-f]{40} # v[0-9.]+$")
                elif action:
                    self.assertRegex(action, r"^[\w/-]+@[0-9a-f]{40} # v[0-9.]+$")
                    if action.startswith("actions/checkout@"):
                        self.assertIn("persist-credentials: false", step)
                        self.assertIn("ref: ${{ github.sha }}", step)
        for script in workflow_run_scripts(workflow):
            self.assertNotRegex(script, r"\$\{\{\s*(?:inputs\.|github\.event\.)")

    def test_admission_truth_table_refuses_untrusted_or_empty_targets(self):
        blocks = jobs(self.workflow())
        for event, ref, conclusion, branch, repository, tag in product(
                ("workflow_dispatch", "workflow_run", "pull_request", "push"),
                ("refs/heads/main", "refs/heads/devel", "refs/heads/other"),
                ("success", "failure"), ("main", "other"), ("owner/repo", "fork/repo"), ("v1.2.3", "")):
            trusted = ((event == "workflow_dispatch" and ref in ("refs/heads/main", "refs/heads/devel")) or
                       (event == "workflow_run" and conclusion == "success" and branch == "main" and repository == "owner/repo"))
            replacements = {
                "github.event_name": event, "github.ref": ref,
                "github.event.workflow_run.conclusion": conclusion,
                "github.event.workflow_run.head_branch": branch,
                "github.event.repository.default_branch": "main",
                "github.event.workflow_run.head_repository.full_name": repository,
                "github.repository": "owner/repo", "needs.resolve.outputs.tag": tag,
            }
            for name, block in blocks.items():
                expression = value(block, "if", 4)
                for key, replacement in replacements.items():
                    expression = expression.replace(key, repr(replacement))
                expression = expression.replace("&&", " and ").replace("||", " or ")
                self.assertEqual(bool(eval(expression, {"__builtins__": {}})),
                                 trusted and (bool(tag) if name == "verify" else True),
                                 (name, event, ref, conclusion, branch, repository, tag))

    def test_embedded_scripts_parse_without_executing_commands(self):
        for script in workflow_run_scripts(self.workflow()):
            result = run_bash_script(script, flags=("-n",), capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(result.returncode, 0, result.stderr)
            for body in re.findall(r"<<'PY'\n(.*?)\nPY", script, re.DOTALL):
                ast.parse(body)

    def test_verifier_mode_and_failures_follow_the_actual_shell_step(self):
        verify = jobs(self.workflow())["verify"]
        script = next(value(step, "run", 8) for step in steps(verify)
                      if "tools/release/verify_release.py" in (value(step, "run", 8) or ""))
        # The shell function records arguments and models the verifier's exit;
        # no download, interpreter installation or external service is invoked.
        fake = 'python() { printf "%s\\n" "$@"; return "$VERIFY_EXIT"; }\n'
        for source_only, exit_status in product(("true", "false"), (0, 7)):
            environment = dict(os.environ, SOURCE_ONLY=source_only, VERIFY_EXIT=str(exit_status),
                               RELEASE_TAG="v1.2.3", EXPECTED_COMMIT="a" * 40,
                               GITHUB_REPOSITORY="owner/repo", VERIFY_ROOT="verification space")
            result = run_bash_script(fake + script, env=environment, capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(result.returncode, exit_status, result.stderr)
            arguments = result.stdout.splitlines()
            # Whatever the environment says, the verifier is never downgraded to source-only.
            self.assertNotIn("--source-only", arguments)
            for flag, expected in (("--repo", "owner/repo"), ("--tag", "v1.2.3"),
                                   ("--expected-commit", "a" * 40),
                                   ("--python", "verification space/sbom-validator/Scripts/python.exe"),
                                   ("--verdicts", "verification space/verdicts/docs/release-gates/verdicts/v1.2.3")):
                self.assertEqual(arguments[arguments.index(flag) + 1], expected)

    def test_failed_verification_retains_report_and_release_mode(self):
        verify = jobs(self.workflow())["verify"]
        entries = steps(verify)
        check = next(step for step in entries if "tools/release/verify_release.py" in (value(step, "run", 8) or ""))
        self.assertIsNone(value(check, "continue-on-error", 8))
        # The verifier always runs in its strict default mode, which requires both binary packages.
        self.assertNotIn("--source-only", check)
        self.assertNotIn("SOURCE_ONLY", check)
        upload = next(step for step in entries if "uses: actions/upload-artifact@" in step)
        self.assertEqual(value(upload, "if", 8), "${{ always() }}")
        for pin in ("verify-report.json", "if-no-files-found: error", "retention-days: 90",
                    "needs.resolve.outputs.tag"):
            self.assertIn(pin, upload)
        self.assertIn('filter="data"', verify)
        self.assertIn("--format=tar", verify)
        self.assertIn("fetch-depth: 0", verify)

    def extraction_script(self):
        verify = jobs(self.workflow())["verify"]
        return next(value(step, "run", 8) for step in steps(verify)
                    if "Extract committed native verdicts" in step)

    def test_verdict_extraction_tolerates_tags_without_committed_verdicts(self):
        # #1731: a tag without verdicts (such as v0.3.0) aborted extraction before the verifier
        # ran, so no report existed. Run the real step against real commits.
        script = ('python() { "$PYTHON" "$@"; }\n' + self.extraction_script())
        with tempfile.TemporaryDirectory(prefix="verdict extraction ") as directory:
            repo = Path(directory) / "repo"
            repo.mkdir()
            environment = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
                               GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid",
                               PYTHON=sys.executable, RELEASE_TAG="v1.2.3")

            def git(*arguments):
                return subprocess.run(["git", "-C", str(repo), *arguments], env=environment, check=True,
                                      capture_output=True, text=True, encoding="utf-8").stdout.strip()

            git("init", "-q")
            (repo / "README").write_text("no verdicts\n", encoding="utf-8")
            git("add", "README")
            git("commit", "-q", "-m", "without verdicts")
            absent = git("rev-parse", "HEAD")
            verdicts = repo / "docs/release-gates/verdicts/v1.2.3"
            verdicts.mkdir(parents=True)
            (verdicts / "smoke.json").write_bytes(b'{"schema": "x"}\n')
            git("add", "docs")
            git("commit", "-q", "-m", "with verdicts")
            present = git("rev-parse", "HEAD")

            def extract(commit, name):
                root = Path(directory) / name
                root.mkdir()
                result = run_bash_script(script, env=dict(environment, VERIFY_ROOT=str(root),
                                                          EXPECTED_COMMIT=commit),
                                         cwd=repo, capture_output=True, text=True, encoding="utf-8")
                return root, result

            root, result = extract(absent, "absent")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("::warning::No committed native verdicts for v1.2.3", result.stdout)
            self.assertEqual(list((root / "verdicts/docs/release-gates/verdicts/v1.2.3").iterdir()), [])
            root, result = extract(present, "present")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                (root / "verdicts/docs/release-gates/verdicts/v1.2.3/smoke.json").read_bytes(),
                b'{"schema": "x"}\n')
            # A real git failure is not mistaken for absent verdicts.
            root, result = extract("f" * 40, "unknown")
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((root / "verdicts").exists())

    def test_windows_git_archive_keeps_committed_line_endings(self):
        # #1672 review: Git for Windows converts `* text=auto` files to CRLF in `git archive`
        # unless core.autocrlf=false and core.eol=lf are set, so archived verdicts stop
        # matching their committed blobs.
        workflows = {path.name: path.read_text(encoding="utf-8")
                     for path in sorted((ROOT / ".github/workflows").glob("*.yml"))}
        self.assertEqual(windows_git_archive_violations(workflows), [])
        bad = ("name: x\njobs:\n  verify:\n    runs-on: [self-hosted, windows, x64]\n    steps:\n"
               "      - name: Extract\n        run: |\n          git archive --format=tar HEAD docs\n"
               "  linux:\n    runs-on: ubuntu-24.04\n    steps:\n"
               "      - name: Source\n        run: git archive --format=tar HEAD\n")
        self.assertEqual(windows_git_archive_violations({"bad.yml": bad}),
                         [("bad.yml", "verify", "git archive --format=tar HEAD docs")])
        good = bad.replace("git archive --format=tar HEAD docs",
                           "git -c core.autocrlf=false -c core.eol=lf archive --format=tar HEAD docs")
        self.assertEqual(windows_git_archive_violations({"good.yml": good}), [])


def windows_git_archive_violations(workflows):
    """`git archive` lines in Windows jobs that do not pin LF output."""
    found = []
    for name, workflow in sorted(workflows.items()):
        if "\njobs:\n" not in workflow:
            continue
        for job_id, block in jobs(workflow).items():
            if "windows" not in (value(block, "runs-on", 4) or "").lower():
                continue
            for line in block.splitlines():
                text = line.strip()
                if text.startswith("#") or not re.search(r"\bgit\b(?:\s+-c\s+\S+)*\s+archive\b", text):
                    continue
                if "core.autocrlf=false" not in text or "core.eol=lf" not in text:
                    found.append((name, job_id, text))
    return found


class WorkflowCacheCleanupPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")

    def test_only_cache_writer_completions_trigger_serialized_cleanup(self):
        triggers = self.workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        events = "\n".join(line for line in triggers.splitlines() if not line.lstrip().startswith("#"))
        self.assertEqual(events.strip(),
                         "workflow_run:\n"
                         "    workflows: [CI, AddressSanitizer, Performance observations]\n"
                         "    types: [completed]")
        self.assertEqual(value(self.workflow, "group", 2), "cache-cleanup")
        self.assertEqual(value(self.workflow, "cancel-in-progress", 2), "false")

    def test_completion_list_covers_every_cache_saving_workflow(self):
        writers = set()
        for path in (ROOT / ".github/workflows").glob("*.yml"):
            workflow = path.read_text(encoding="utf-8")
            # Rolling caches trigger cleanup. Exact package and dependency
            # caches in the two composites are swept in the same repository budget.
            saves = re.search(r"^\s+(?:- )?uses: actions/cache(?:/save)?@", workflow, re.MULTILINE)
            package_cache = any(
                setting.strip() != "false"
                for setting in re.findall(r"^\s+cache: ([^\n#]+)", workflow, re.MULTILINE)
            )
            if saves or package_cache:
                writers.add(value(workflow, "name", 0))
        self.assertEqual(writers, {"CI", "AddressSanitizer", "Performance observations"})
        completions = value(self.workflow, "workflows", 4).strip("[]").split(", ")
        self.assertEqual(set(completions), writers)

    def test_cleanup_filter_accepts_only_main_and_devel_push_completions(self):
        expression = value(jobs(self.workflow)["cleanup"], "if", 4)
        for event in ("workflow_run", "push", "pull_request", "workflow_dispatch"):
            for source_event in ("push", "pull_request", "schedule", "workflow_dispatch"):
                for branch in ("main", "devel", "feature"):
                    for ref in ("refs/heads/main", "refs/heads/devel", "refs/heads/feature"):
                        actual = expression
                        for key, replacement in (
                            ("github.event.workflow_run.head_branch", branch),
                            ("github.event.workflow_run.event", source_event),
                            ("github.event_name", event), ("github.ref", ref),
                        ):
                            actual = actual.replace(key, repr(replacement))
                        actual = actual.replace("&&", "and").replace("||", "or")
                        expected = (event == "workflow_run" and source_event == "push"
                                    and branch in ("main", "devel"))
                        with self.subTest(event=event, source_event=source_event, branch=branch, ref=ref):
                            self.assertEqual(eval(actual, {"__builtins__": {}}), expected)


class WorkflowChecklistXrefPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/checklist-xref.yml").read_text(encoding="utf-8")

    def test_scheduled_and_manual_runs_only_with_read_only_permissions(self):
        trigger = self.workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        events = "\n".join(line for line in trigger.splitlines() if not line.lstrip().startswith("#"))
        self.assertEqual(events.strip(), 'schedule:\n    - cron: "23 6 * * *"\n  workflow_dispatch:')
        permissions = self.workflow.split("\npermissions:\n", 1)[1].split("\nconcurrency:\n", 1)[0]
        self.assertEqual(permissions.strip(), "issues: read\n  pull-requests: read\n  contents: read")
        self.assertEqual(self.workflow.count("permissions:"), 1)
        self.assertNotRegex(self.workflow, r"(?m)^\s+[\w-]+: write\b")
        for event in ("push", "pull_request", "pull_request_target", "workflow_run"):
            self.assertNotIn(event, trigger)
        self.assertEqual(value(self.workflow, "group", 2), "checklist-xref")
        self.assertEqual(value(self.workflow, "cancel-in-progress", 2), "false")

    def test_job_runs_only_the_trusted_devel_report_script_without_credentials(self):
        self.assertEqual(list(jobs(self.workflow)), ["report"])
        self.assertIn("    timeout-minutes: 5\n", self.workflow)
        self.assertEqual(re.findall(r"^\s+run: (.+)$", self.workflow, re.MULTILINE),
                         ["python3 -I -B tools/ci/checklist_xref.py"])
        for line in ("ref: devel", "persist-credentials: false", "sparse-checkout-cone-mode: false",
                     "sparse-checkout: |\n            tools/ci/checklist_xref.py\n"
                     "            tools/ci/devel_issue_sync.py\n"):
            self.assertIn("          " + line, self.workflow)
        actions = re.findall(r"uses: (\S+)", self.workflow)
        self.assertEqual(len(actions), 1)
        self.assertRegex(actions[0], r"^actions/checkout@[0-9a-f]{40}$")
        self.assertIn("uses: " + actions[0],
                      (ROOT / ".github/workflows/devel-issue-sync.yml").read_text(encoding="utf-8"))
        self.assertNotIn("${{ github.event.", self.workflow)
        self.assertIn("          GITHUB_TOKEN: ${{ github.token }}", self.workflow)


class WorkflowAttributionPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/ucrt-attribution.yml").read_text(encoding="utf-8")
        triggers = cls.workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        cls.events = dict(re.findall(
            r"^  (\w+):\n(.*?)(?=^  \w+:|\Z)", triggers, re.MULTILINE | re.DOTALL,
        ))
        cls.input_paths = [
            ".github/workflows/ucrt-attribution.yml",
            "tools/ci/ucrt_attribution.sh",
            "tools/ci/ci_shell.py",
            "tools/ci/test_ucrt_attribution.py",
            "tools/ci/test_ucrt_gcc_cohort.py",
            "tools/ci/check_worldgen_probe_smoke.py",
            "tools/ci/test_check_worldgen_probe_smoke.py",
            "test/diagnostics/worldgen_probe.cpp",
        ]

    def test_only_input_changes_trigger_devel_pull_requests(self):
        pr = self.events["pull_request"]
        self.assertEqual(value(pr, "branches", 4), "[devel]")
        self.assertEqual(value(pr, "types", 4), "[opened, synchronize, reopened, ready_for_review]")
        # Preserve the diagnostic's narrow admission filter; routing must not
        # introduce costly cohort runs on general engine changes.
        self.assertEqual(re.findall(r"^      - (.+)$", pr, re.MULTILINE), self.input_paths)
        self.assertIsNone(value(pr, "paths-ignore", 4))

    def test_side_lanes_reuse_the_trusted_classifier_and_required_skip_pattern(self):
        def pr_classifier(block):
            # Compare the entire PR bootstrap across workflows, including the lanes
            # that do not subscribe to merge groups. Remove only the queue alternatives.
            block = block.replace("Classify PR or merge group diff",
                                  "Classify merge-base diff (all lanes for non-PR events)")
            for prefix in ("github.event_name == 'merge_group' && github.repository",
                           "github.event.merge_group.base_ref == 'refs/heads/devel' && 'devel'",
                           "github.event.merge_group.base_sha", "github.event.merge_group.head_sha"):
                block = block.replace(prefix + " || ", "")
            return block.replace(
                '{ [ "$CI_EVENT" != pull_request ] && [ "$CI_EVENT" != merge_group ]; } ||\n             ',
                '[ "$CI_EVENT" != pull_request ] || ')

        performance = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        reference = pr_classifier(jobs(performance)["changes"])
        reference = reference.split("      - name: Classify server performance paths\n", 1)[0]
        reference = reference.replace(
            "      needs_server_perf: ${{ steps.server-paths.outputs.needs_server_perf }}\n", "", 1)
        native_steps = {}
        for filename in ("ci.yml", "asan.yml", "ucrt-attribution.yml"):
            workflow = (ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
            classifier = pr_classifier(jobs(workflow)["changes"])
            # The native route is one extra trusted step; the shared classifier stays identical.
            classifier, _, native = classifier.partition("      - name: Classify native analysis paths\n")
            if native:
                native_steps[filename] = native.split("\n  #", 1)[0].strip()
            classifier = classifier.replace(
                "      # Static analysis and the GNS probe skip documentation and reviewed Python PRs.\n"
                "      needs_native: ${{ steps.native-paths.outputs.needs_native }}\n", "", 1).replace(
                "    # PRs run ASan only with the ci:asan label; other events always run.\n"
                "    if: ${{ (" + ASAN_ADMISSION + ") && (!cancelled()) }}\n", "", 1).replace(
                "      # Documentation and reviewed Python cannot change sanitizer results.\n"
                "      needs_cpp: ${{ steps.native-paths.outputs.needs_native == 'false' && 'false' || steps.paths.outputs.needs_cpp }}\n",
                "      needs_cpp: ${{ steps.paths.outputs.needs_cpp }}\n", 1)
            with self.subTest(workflow=filename):
                if filename == "ci.yml":
                    self.assertNotIn("      - name: Classify UCRT64 paths\n", classifier)
                    self.assertEqual(value(classifier, "name", 4), "Classify changed paths")
                    self.assertIsNone(value(classifier, "if", 4))
                # The layout reader includes comments preceding the next job.
                self.assertEqual(classifier.split("\n  #", 1)[0].strip(), reference.strip())
                for output in ("needs_cpp", "needs_python"):
                    self.assertEqual(value(classifier, output, 6), value(reference, output, 6))
        self.assertEqual(set(native_steps), {"ci.yml", "asan.yml"})
        self.assertEqual(native_steps["ci.yml"], native_steps["asan.yml"])
        # Required checks already report path-routed skips without changing names.
        ci = jobs((ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))
        for job_id, route in (("gns-compile-probe", "needs_native"), ("diligent-rhi", "needs_cpp")):
            self.assertEqual(value(ci[job_id], "needs", 4), "changes")
            self.assertIn(f"needs.changes.outputs.{route} != 'false'", value(ci[job_id], "if", 4))
        runner = jobs(performance)["runner-contract"]
        self.assertEqual(value(runner, "name", 4), "Runner contract / ${{ matrix.os }}")
        self.assertEqual(value(runner, "os", 8), "[ubuntu-24.04, windows-2025, macos-15]")

    def test_side_lane_conditions_fail_open_and_preserve_non_pr_routes(self):
        performance = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        for workflow, job_id, python_inputs in (
                (performance, "runner-contract", True), (self.workflow, "attribution", False)):
            job = jobs(workflow)[job_id]
            self.assertEqual(value(job, "needs", 4), "changes")
            condition = value(job, "if", 4)
            expected = "${{ !cancelled() && (github.event_name != 'pull_request' || "
            if not python_inputs:
                expected += "(github.event.pull_request.draft == false && ("
            expected += "needs.changes.result != 'success' || needs.changes.outputs.needs_cpp != 'false'"
            if python_inputs:
                expected += " || needs.changes.outputs.needs_python != 'false'"
            self.assertEqual(condition, expected + (") }}" if python_inputs else "))) }}"))
            # Finite cross-product covers partial/unknown output and failed,
            # skipped or cancelled classification, including stale false output.
            for event in ("pull_request", "push", "schedule", "workflow_dispatch"):
                for result in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                    for cpp in ("true", "false", "", "unknown"):
                        for python in ("true", "false", "", "unknown"):
                            for cancelled in (False, True):
                                rendered = condition
                                for key, item in (("github.event_name", event),
                                                  ("needs.changes.outputs.needs_cpp", cpp),
                                                  ("needs.changes.outputs.needs_python", python)):
                                    rendered = rendered.replace(key, repr(item))
                                for draft in (True, False, None):
                                    # GitHub's missing boolean property is not false.
                                    draft_rendered = rendered.replace(
                                        "github.event.pull_request.draft == false", repr(draft is False))
                                    with self.subTest(job=job_id, event=event, result=result,
                                                      cpp=cpp, python=python, cancelled=cancelled, draft=draft):
                                        routed = (result != "success" or cpp != "false"
                                                  or (python_inputs and python != "false"))
                                        ready = python_inputs or draft is False
                                        self.assertEqual(evaluate_condition(
                                            draft_rendered, {"changes": result}, cancelled=cancelled),
                                            not cancelled and (event != "pull_request" or (ready and routed)))

    def test_side_lane_input_groups_cover_native_toolchain_and_python_contracts(self):
        import ci_paths
        for path in ("src/world.cpp", "include/world.hpp", "CMakeLists.txt", "CMakePresets.json",
                     "cmake/toolchain.cmake", "vendor/library/source.c", "vcpkg.json",
                     "vcpkg-configuration.json", "deps/packages.txt", "scripts/packages.txt",
                     ".github/workflows/performance.yml", ".github/workflows/ucrt-attribution.yml",
                     *self.input_paths, "tools/CMakeLists.txt", "test/CMakeLists.txt", "new-tool"):
            with self.subTest(path=path):
                self.assertTrue(ci_paths.needs_cpp(path))
        for path, python_lane in (("docs/development.md", True), ("README.md", True),
                                  ("docs/diagram.svg", False)):
            with self.subTest(path=path):
                self.assertFalse(ci_paths.needs_cpp(path))
                self.assertEqual(ci_paths.needs_python(path), python_lane)
        # Covered performance modules can skip native work but must retain the
        # runner's Python contract coverage on every OS.
        self.assertFalse(ci_paths.needs_cpp("tools/perf/render_budget.py"))
        self.assertTrue(ci_paths.needs_python("tools/perf/render_budget.py"))

    def test_devel_pushes_also_cover_probe_build_definitions(self):
        push = self.events["push"]
        self.assertEqual(value(push, "branches", 4), "[devel]")
        self.assertEqual(
            re.findall(r"^      - (.+)$", push, re.MULTILINE),
            self.input_paths[:-1] + ["tools/CMakeLists.txt", "test/CMakeLists.txt"] + self.input_paths[-1:],
        )

    def test_weekly_schedule_and_manual_dispatch_remain_available(self):
        self.assertEqual(set(self.events), {"pull_request", "push", "schedule", "workflow_dispatch"})
        self.assertEqual(self.events["schedule"].strip(), '- cron: "43 4 * * 0"')
        self.assertEqual(self.events["workflow_dispatch"].strip(), "")

    def test_concurrency_separates_schedules_pushes_and_manual_runs(self):
        # Evaluate the actual routing expressions for both possible default refs.
        cases = [
            ("push", "refs/heads/devel", 1, "attribution-refs/heads/devel-push", False),
            ("push", "refs/heads/devel", 2, "attribution-refs/heads/devel-push", False),
            ("schedule", "refs/heads/devel", 3, "attribution-refs/heads/devel", True),
            ("schedule", "refs/heads/main", 4, "attribution-refs/heads/main", True),
            ("push", "refs/heads/main", 5, "attribution-refs/heads/main-sha-5", False),
            ("workflow_dispatch", "refs/heads/devel", 6, "attribution-manual-6", False),
            ("workflow_dispatch", "refs/heads/devel", 7, "attribution-manual-7", False),
            ("pull_request", "refs/pull/example/merge", 8, "attribution-refs/pull/example/merge", True),
            ("pull_request", "refs/pull/example/merge", 9, "attribution-refs/pull/example/merge", True),
        ]
        for event, ref, run_id, group, cancel in cases:
            for key, expected in (("group", group), ("cancel-in-progress", cancel)):
                expression = value(self.workflow, key, 2).removeprefix("${{ ").removesuffix(" }}")
                for name, replacement in (
                    ("event_name", event), ("ref", ref), ("workflow", "attribution"),
                    ("sha", "sha"), ("run_id", run_id),
                ):
                    expression = expression.replace("github." + name, repr(replacement))
                expression = expression.replace("&&", "and").replace("||", "or")
                with self.subTest(event=event, ref=ref, run_id=run_id, key=key):
                    self.assertEqual(eval(expression, {"__builtins__": {}, "format": str.format}), expected)

    def test_revision_recording_handles_missing_pull_request_metadata(self):
        step = next(step for step in steps(jobs(self.workflow)["attribution"])
                    if step.startswith("      - name: Record revisions and runner image\n"))
        self.assertEqual(value(step, "shell", 8), "pwsh")
        self.assertEqual(value(step, "HEAD_SHA", 10), "${{ github.event.pull_request.head.sha }}")
        self.assertEqual(value(step, "MERGE_SHA", 10), "${{ github.sha }}")
        script = value(step, "run", 8)
        self.assertIn("$headSha = if ($env:HEAD_SHA) { $env:HEAD_SHA } else { 'not a pull request' }", script)
        self.assertIn('"| pull request head sha | $headSha |"', script)
        self.assertIn('"| checked out sha | $env:MERGE_SHA |"', script)



class WorkflowTestingConfigurePolicyTests(unittest.TestCase):
    """test/CMakeLists.txt stops configuration without NumPy and Pillow unless BUILD_TESTING is off."""

    def test_testing_configures_provision_numpy_and_pillow(self):
        configure = re.compile(r"\bcmake\s+(?:--preset|-S\b)")
        checked = []
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for name, block in jobs(path.read_text(encoding="utf-8")).items():
                if configure.search(block) is None or "-DBUILD_TESTING=OFF" in block:
                    continue
                checked.append(f"{path.name}:{name}")
                lower = "\n".join((ROOT / "tools/ci/packages" / item).read_text(encoding="utf-8").lower()
                                  for item in re.findall(r"^          list: (\S+)$", block, re.M))
                with self.subTest(job=checked[-1]):
                    self.assertIn("numpy", lower, "configure with BUILD_TESTING on needs NumPy, or pass -DBUILD_TESTING=OFF")
                    self.assertRegex(lower, r"pillow|python3-pil\b",
                                     "configure with BUILD_TESTING on needs Pillow, or pass -DBUILD_TESTING=OFF")
        self.assertTrue(checked, "no CMake configure found in any workflow")


class WorkflowReleaseRecordsPolicyTests(unittest.TestCase):
    def setUp(self):
        self.workflow = (ROOT / ".github/workflows/release-records.yml").read_text(encoding="utf-8")
        self.jobs = jobs(self.workflow)

    def test_promotion_preflight_precedes_branch_publication(self):
        workflow = jobs((ROOT / ".github/workflows/release-cut.yml").read_text())
        self.assertIn('--promotion-repo-root "$GITHUB_WORKSPACE"', workflow["decide"])
        self.assertIn("needs: decide", workflow["promote"])
        fast = jobs((ROOT / ".github/workflows/ci.yml").read_text())["fast-compile"]
        self.assertIn("fetch-depth: 0", fast)
        self.assertIn("promotion: units already ratcheted on devel", fast)

    def test_every_job_that_launches_the_client_acquires_game_assets_first(self):
        # The client refuses to open a world without the acquired runtime asset pack, and
        # a clean self-hosted checkout has none: a job that launches it must acquire first.
        launch = re.compile(r"release_records\.py capture\b|--client\b")
        launches = 0
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for name, job in jobs(path.read_text(encoding="utf-8")).items():
                acquired = False
                for script in workflow_run_scripts(job):
                    for line in script.splitlines():
                        if "tools/assets/acquire.py" in line:
                            acquired = True
                        elif launch.search(line):
                            launches += 1
                            with self.subTest(workflow=path.name, job=name):
                                self.assertTrue(acquired, "client launched before game asset acquisition: " + line.strip())
        self.assertGreater(launches, 0)

    def test_exact_triggers_and_concurrency(self):
        top = self.workflow.split("\njobs:\n", 1)[0]
        triggers = top.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"^  ([\w-]+):", triggers, re.MULTILINE), ["push", "workflow_dispatch"])
        self.assertIn("    branches: [main]", triggers)
        self.assertIn("    paths: [VERSION]", triggers)
        self.assertRegex(triggers, r"dry_run:\n        description: [^\n]+\n        type: boolean\n        default: true")
        self.assertEqual(value(top, "group", 2), "release-records")
        self.assertEqual(value(top, "cancel-in-progress", 2), "false")
        self.assertEqual(set(self.jobs), {"plan", "request-evidence", "windows-build",
                                         "linux-determinism", "native-smoke", "capture",
                                         "assemble", "open-pr"})
        for block in self.jobs.values():
            self.assertIn("github.ref == 'refs/heads/main'", value(block, "if", 4))
        for event in ("pull_request", "pull_request_target", "workflow_run", "issue_comment", "schedule"):
            self.assertNotIn(event + ":", triggers)

    def test_captured_ls_remote_output_is_filtered_to_the_exact_ref(self):
        # `git ls-remote origin refs/heads/main` matches any ref ending in refs/heads/main,
        # such as refs/archive/2026-06/refs/heads/main. Reading its first line then compares
        # the qualified commit with an archived commit and stops release records. Every
        # captured ls-remote must keep only the line whose ref name is exactly the one asked.
        captured = []
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for match in re.finditer(r"\$\(git ls-remote ([^)]*)\)", path.read_text(encoding="utf-8")):
                captured.append(match[1])
                with self.subTest(workflow=path.name, command=match[1]):
                    self.assertRegex(match[1], r"^origin (refs/[\w./-]+) \| awk '\$2 == \"\1\" \{print \$1\}'$")
        self.assertGreaterEqual(len(captured), 4)

    @unittest.skipUnless(BASH, "Bash is required")
    def test_plan_ignores_refs_that_only_end_in_refs_heads_main(self):
        plan = self.jobs["plan"]
        line = next(text.strip() for text in plan.splitlines() if "git ls-remote" in text)
        main, archived = "a" * 40, "c" * 40
        # A shell function stands in for git, so no fake executable, shebang or PATH
        # entry is needed on any host.
        fake_git = (f"git() {{ printf '%s\\t%s\\n' {archived} refs/archive/2026-06/refs/heads/main "
                    f"{main} refs/heads/main; }}")
        result = subprocess.run([BASH, "-c", f"set -euo pipefail\n{fake_git}\n{line}\n"
                                 f"printf '%s' \"${{remote%%[[:space:]]*}}\""],
                                capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertEqual(result.stdout, main)

    def test_plan_qualifies_trigger_and_skips_complete_records(self):
        plan = self.jobs["plan"]
        for fragment in ("ref: ${{ github.sha }}", "fetch-depth: 0", "persist-credentials: false",
                         "release_cut.py candidate --branch main", "--version-file VERSION",
                         "git ls-remote origin refs/heads/main | awk", '"$QUALIFIED_COMMIT"',
                         "gates.validate_git_record", "gates.validate_verdict_files",
                         "gates.validate_native_provenance", "GH_TOKEN: ${{ github.token }}",
                         "require_smoke=True", "proceed=false", "complete release record already exists"):
            self.assertIn(fragment, plan)
        for output in ("version", "proceed"):
            self.assertIn(f"{output}: ${{{{ steps.plan.outputs.{output} }}}}", plan)
        # The qualified commit is the triggering main commit itself, so the output names
        # it directly; the trusted-checkout checker can then prove it, which it cannot
        # for a value a script wrote.
        self.assertIn("      commit: ${{ github.sha }}\n", plan)
        self.assertNotIn("steps.plan.outputs.commit", plan)

    def test_bash_steps_parse_and_stop_on_errors(self):
        for name, job in self.jobs.items():
            for step in steps(job):
                if value(step, "shell", 8) != "bash":
                    continue
                script = value(step, "run", 8)
                if "name: Select pinned Linux toolchain" in step:
                    self.assertEqual(script, "python3 -I -B tools/ci/image/runner.py select")
                else:
                    self.assertTrue(script.startswith("set -euo pipefail"))
                result = subprocess.run([BASH, "--noprofile", "--norc", "-n"], input=script,
                                        text=True, encoding="utf-8", capture_output=True, check=False, timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 0, f"{name}: {result.stderr}")

    def test_least_privilege_and_secret_boundary(self):
        top = self.workflow.split("\njobs:\n", 1)[0]
        self.assertRegex(top, r"permissions:\n  contents: read\n\nconcurrency:")
        for name, block in self.jobs.items():
            permission = re.search(r"^    permissions:\n((?:      [^\n]+\n)+)", block, re.MULTILINE)[1]
            expected = {"contents": "read"}
            if name == "request-evidence":
                expected["actions"] = "write"
            if name == "assemble":
                expected["actions"] = "read"
            if name == "plan":
                # Verifying an existing record's attestation reads the attestations API.
                expected["attestations"] = "read"
            if name in ("capture", "assemble", "native-smoke"):
                # Native record producers attest what they write.
                expected.update({"id-token": "write", "attestations": "write"})
            self.assertEqual(dict(re.findall(r"      ([\w-]+): (\w+)", permission)), expected)
            if name != "open-pr":
                self.assertNotIn("RELEASE_PR_TOKEN", block)
        publish = self.jobs["open-pr"]
        self.assertEqual(value(publish, "environment", 4), "release-cut")
        self.assertIn("github.event_name == 'push' || inputs.dry_run == false", value(publish, "if", 4))
        self.assertNotIn("secrets: inherit", self.workflow)
        self.assertNotRegex(self.workflow, r"contents: write|pull-requests: write")

    def test_actions_and_runner_pins(self):
        expected = {
            "actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1",
            "actions/setup-python": "6d4fd22b20465ccc0f7354476588e8df7c9ca0e0",
            "actions/upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
            "actions/download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333",
            "actions/attest-build-provenance": ATTEST_ACTION_SHA,
        }
        for line in self.workflow.splitlines():
            if "uses:" not in line:
                continue
            target = line.split("uses:", 1)[1].strip()
            if target.startswith("./"):
                self.assertIn(target, {"./.github/workflows/windows-build.yml",
                                       "./.github/workflows/native-smoke.yml", "./tools/ci/sources",
                                       "./tools/ci/packages"})
            else:
                match = re.fullmatch(r"([^@]+)@([0-9a-f]{40}) # v[0-9.]+", target)
                self.assertIsNotNone(match, line)
                self.assertEqual(match[2], expected[match[1]])
        self.assertIn("runner: '[\"self-hosted\",\"windows\",\"x64\",\"lum-windows\"]'", self.jobs["windows-build"])
        self.assertEqual(value(self.jobs["capture"], "runs-on", 4), "[self-hosted, windows, x64, lum-windows]")
        self.assertNotIn("pull_request", self.workflow)
        self.assertIn("python-version: '3.14.8'", self.jobs["capture"])

    def test_capture_build_identity_flags_and_gpu(self):
        capture = self.jobs["capture"]
        self.assertLess(capture.index("ref: ${{ needs.plan.outputs.commit }}"), capture.index("uses: ./tools/ci/sources"))
        for fragment in ("ref: ${{ needs.plan.outputs.commit }}", "clean: true", "persist-credentials: false",
                         "Enter-VsDevShell", "cmake --preset release", "--lane native", "git rev-parse HEAD",
                         "--target luminumbra_client_app", "--parallel 4", "--hidden-window", "--no-audio"):
            self.assertIn(fragment, capture)
        build = next(step for step in steps(capture) if "name: Build qualified client" in step)
        for fragment in ("-DCMAKE_C_FLAGS=/Z7", "'-DCMAKE_CXX_FLAGS=/Z7 /EHsc'",
                         "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON", "-DGENERATE_DEBUG_SYMBOLS=OFF",
                         "'-DCMAKE_EXE_LINKER_FLAGS=/DEBUG /OPT:REF /OPT:ICF'"):
            self.assertIn(fragment, build)
            self.assertIn(fragment, (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8"))
        self.assertNotIn("Copy-Item", build)
        self.assertNotIn("Invoke-WebRequest", build)
        for step in steps(capture):
            if value(step, "shell", 8) == "pwsh":
                self.assertIn("$ErrorActionPreference = 'Stop'", step)
                self.assertIn("$LASTEXITCODE", step)
        script = (ROOT / "tools/release/release_records.py").read_text(encoding="utf-8")
        namespace = {}
        import ast
        module = ast.parse(script)
        assignment = next(node for node in module.body if isinstance(node, ast.Assign)
                          and any(isinstance(target, ast.Name) and target.id == "CAPTURE_RECIPES" for target in node.targets))
        recipes = ast.literal_eval(assignment.value)
        for recipe in recipes:
            self.assertIn("--hidden-window", recipe["flags"])
            self.assertIn("--no-audio", recipe["flags"])
        self.assertIn('"--verdict-out", str(verdict)', script)
        self.assertNotRegex(capture, r"(?m)^          [.&]? ?[^#\n]*luminumbra_client_app\.exe(?! --out)")

    def test_release_determinism_requires_all_four_captures_before_attestation(self):
        linux = self.jobs["linux-determinism"]
        enabled = "startsWith(needs.plan.outputs.version, '1.')"
        self.assertIn(enabled, linux)
        self.assertIn(enabled, self.jobs["windows-build"])
        self.assertIn("ref: ${{ needs.plan.outputs.commit }}", linux)
        self.assertIn("lane: linux-gcc\n            cc: gcc\n            cxx: g++", linux)
        self.assertIn("lane: linux-clang\n            cc: clang-18\n            cxx: clang++-18", linux)
        self.assertIn('cross_platform_determinism.py capture', linux)
        self.assertIn('--toolchain "$COMPILER" --commit "$GITHUB_SHA"', linux)
        self.assertIn("name: determinism-${{ matrix.lane }}", linux)
        windows = jobs((ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8"))
        for lane in ("windows-msvc", "windows-ucrt64"):
            block = windows[lane]
            self.assertIn("inputs.determinism_capture && matrix.shard == 1", block)
            self.assertIn("cross_platform_determinism.py capture", block)
            self.assertIn(f"--toolchain {lane} --server build/release/bin/luminumbra_server_app.exe", block)
            self.assertIn(f"name: determinism-{lane}", block)
        assembly = self.jobs["assemble"]
        self.assertIn("pattern: determinism-*", assembly)
        self.assertIn('test "$LINUX_RESULT" = success', assembly)
        self.assertIn('test "$WINDOWS_RESULT" = success', assembly)
        self.assertIn('--commit "$QUALIFIED_COMMIT" "$RUNNER_TEMP"/determinism/*/*.json', assembly)
        compare = assembly.index("cross_platform_determinism.py compare")
        receipt = assembly.index('evidence+=(--determinism "$RUNNER_TEMP/equality.json")')
        self.assertLess(compare, receipt)
        self.assertLess(receipt, assembly.index("release_records.py assemble"))
        self.assertLess(assembly.index("release_records.py assemble"), assembly.index("actions/attest-"))

    def test_assembly_failure_coverage_and_evidence_bindings(self):
        assembly = self.jobs["assemble"]
        self.assertIn("!cancelled()", value(assembly, "if", 4))
        self.assertEqual(value(assembly, "needs", 4),
                         "[plan, windows-build, linux-determinism, native-smoke, capture, request-evidence]")
        for fragment in ("--event push --branch main --status success --json databaseId,url,headSha",
                         "ci.yml", "performance.yml", "Simulation budget qualification / candidate",
                         "Windows / MSYS2 UCRT64", 'test "$CAPTURE_RESULT" = success',
                         'test "$WINDOWS_RESULT" = success', 'test "$SMOKE_RESULT" = success',
                         'test "$SMOKE_OUTPUT" = pass', "--paginate", "--summary", "$GITHUB_STEP_SUMMARY",
                         "/jobs?filter=all&per_page=100"):
            self.assertIn(fragment, assembly)
        self.assertIn('--evidence "owner-native-windows-smoke=$url"', assembly)
        self.assertNotIn("gh run watch", assembly)
        # request-evidence only dispatches the qualification capture, so assembly waits for a
        # queued or running capture, with a bound, before it looks for successful evidence.
        self.assertEqual(re.findall(r"\bsleep\b[^\n]*", assembly), ["sleep 60"])
        wait = assembly.index("for attempt in $(seq 1 90); do")
        self.assertLess(wait, assembly.index("&status=success&per_page=100"))
        self.assertIn(r'.display_title == \"$qualification_title\" and .status != \"completed\"', assembly)
        self.assertIn('if test "$attempt" -eq 90; then', assembly)
        self.assertIn("continue-on-error: true", next(step for step in steps(assembly) if "name: Download raw verdicts" in step))
        self.assertIn("release_records.py assemble", assembly)
        self.assertNotIn("/attempts/", assembly)
        download = next(step for step in steps(assembly) if "name: Download native smoke record" in step)
        self.assertIn("name: windows-smoke-record", download)
        self.assertIn("continue-on-error: true", download)
        gather = next(step for step in steps(assembly) if "name: Gather gate sources and assemble" in step)
        self.assertIn('smoke-record/smoke.json" "$RUNNER_TEMP/raw-verdicts/smoke.json"', gather)
        self.assertLess(gather.index("raw-verdicts/smoke.json"), gather.index("release_records.py assemble"))
        self.assertIn("SMOKE_RESULT: ${{ needs.native-smoke.result }}", gather)
        self.assertIn("SMOKE_OUTPUT: ${{ needs.native-smoke.outputs.result }}", gather)
        self.assertIn('python3 -I -B tools/release/native_smoke.py validate "$RUNNER_TEMP/raw-verdicts/smoke.json" --version "$VERSION" --commit "$QUALIFIED_COMMIT"; then', gather)
        for job in (self.jobs["capture"], assembly):
            upload = next(step for step in steps(job) if "uses: actions/upload-artifact@" in step)
            self.assertIn("overwrite: true", upload)

    def test_dispatch_is_idempotent_and_binds_inputs(self):
        request = self.jobs["request-evidence"]
        self.assertIn("--paginate", request)
        self.assertIn("Qualification capture $QUALIFIED_COMMIT", request)
        self.assertIn(r'.status != \"completed\"', request)
        self.assertIn('gh workflow run performance.yml --ref main -f qualification_capture=true -f "expected_sha=$QUALIFIED_COMMIT"', request)
        performance = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        self.assertIn("inputs.qualification_capture && format('Qualification capture {0}', inputs.expected_sha)", performance)
        self.assertIn('--expected-sha "$QUALIFICATION_EXPECTED_SHA"', performance)

    def test_smoke_evidence_requires_success_pass_and_valid_record(self):
        sys.path.insert(0, str(ROOT / "tools/release"))
        from test_native_smoke import smoke_record
        gather = next(step for step in steps(self.jobs["assemble"])
                      if "name: Gather gate sources and assemble" in step)
        script = value(gather, "run", 8)
        start = script.index('# Gate 6')
        script = script[start:script.index("python3 -I -B tools/release/release_records.py assemble")]
        script = ubuntu_workflow_script(script)
        version, commit = "9.8.7", "0123456789abcdef0123456789abcdef01234567"
        valid = json.dumps(smoke_record(version, commit))
        failed = smoke_record(version, commit)
        failed["steps"][3].update(status="fail", failure="world-mismatch")
        failed["steps"][3]["evidence"]["phase"]["world_hash"] = "b" * 16
        failed.update(result="world-mismatch", failure="reload: world-mismatch")
        cases = (("success", "pass", valid, True), ("failure", "pass", valid, False),
                 ("skipped", "pass", valid, False), ("cancelled", "pass", valid, False),
                 ("unknown", "pass", valid, False), ("success", "", valid, False),
                 ("success", "unknown", valid, False), ("success", "pass", None, False),
                 ("success", "pass", '{"schema":', False),
                 ("success", "pass", json.dumps(failed), False),
                 ("success", "pass", json.dumps(smoke_record(version, "f" * 40)), False))
        for result, output, data, accepted in cases:
            with self.subTest(result=result, output=output, data=data is not None), \
                    tempfile.TemporaryDirectory() as directory:
                record = Path(directory) / "smoke-record" / "smoke.json"
                record.parent.mkdir()
                if data is not None:
                    record.write_text(data, encoding="utf-8")
                environment = dict(os.environ, RUNNER_TEMP=directory, SMOKE_RESULT=result,
                                   SMOKE_OUTPUT=output, VERSION=version, QUALIFIED_COMMIT=commit)
                run = subprocess.run([BASH, "--noprofile", "--norc", "-c",
                                      'set -euo pipefail\nevidence=()\nurl=https://github.com/owner/repository/actions/runs/123\n'
                                      + script + '\nprintf "%s\\n" "${evidence[@]}"\n'],
                                     cwd=ROOT, env=environment, text=True, encoding="utf-8", capture_output=True,
                                     check=False, timeout=HANG_GUARD_SECONDS)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertEqual("owner-native-windows-smoke=" in run.stdout, accepted, run)

    def test_records_only_guard_precedes_signed_commit(self):
        publish = self.jobs["open-pr"]
        self.assertLess(publish.index("release_records.py apply"), publish.index("git commit"))
        self.assertLess(publish.index("release_records.py guard"), publish.index("git commit"))
        self.assertIn('BRANCH="release-records/v$VERSION"', publish)
        self.assertIn('git commit -m "Record native release gates for v$VERSION"', publish)
        for fragment in ("vars.RELEASE_SIGNER_NAME", "vars.RELEASE_SIGNER_EMAIL", "secrets.RELEASE_SIGNING_KEY",
                         'git config commit.gpgsign true', 'git config user.email "$SIGNER_EMAIL"',
                         'gh pr create --base main', 'gh pr merge "$BRANCH" --auto --merge',
                         'git ls-remote --exit-code --heads origin', 'gh pr list --state open --head "$BRANCH"'):
            self.assertIn(fragment, publish)
        self.assertNotRegex(self.workflow, r"[A-Za-z0-9_.+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
        self.assertEqual(self.workflow.count("git ls-remote origin refs/heads/main | awk '$2 == \"refs/heads/main\" {print $1}'"), 4)
        self.assertNotRegex(publish, r"git (?:merge |rebase |reset )")

    @unittest.skipUnless(BASH and shutil.which("git"), "Bash and Git are required")
    def test_retry_reuses_pushed_records_branch(self):
        step, = [step for step in steps(self.jobs["open-pr"])
                 if value(step, "- name", 6) == "Create signed records branch and pull request"]
        script = ubuntu_workflow_script(value(step, "run", 8))
        version = "0.3.2"
        branch = f"release-records/v{version}"
        record = f"docs/release-gates/v{version}.json"
        with tempfile.TemporaryDirectory(prefix="release records retry ") as directory:
            base = Path(directory)
            environment = dict(
                os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="Test",
                GIT_AUTHOR_EMAIL="test@example.invalid", GIT_COMMITTER_NAME="Test",
                GIT_COMMITTER_EMAIL="test@example.invalid")

            def git(*arguments, cwd, **kwargs):
                return subprocess.run(["git", "-c", "commit.gpgsign=false", *arguments], cwd=cwd, env=environment,
                                      check=True, capture_output=True, text=True, timeout=HANG_GUARD_SECONDS, **kwargs, encoding="utf-8").stdout.strip()

            origin, work = base / "origin.git", base / "work"
            git("init", "--bare", "-b", "main", str(origin), cwd=base)
            git("init", "-b", "main", str(work), cwd=base)
            git("remote", "add", "origin", str(origin), cwd=work)
            # Only the two real guard modules participate in this fixture.
            release_tools = work / "tools/release"
            release_tools.mkdir(parents=True)
            for name in ("release_records.py", "validate_release_gates.py"):
                shutil.copyfile(ROOT / "tools/release" / name, release_tools / name)
            (work / "README.md").write_text("base\n", encoding="utf-8")
            git("add", "-A", cwd=work)
            git("commit", "-m", "Qualified commit", cwd=work)
            qualified = git("rev-parse", "HEAD", cwd=work)
            git("push", "origin", "main", cwd=work)

            def push_branch(files, parent=qualified):
                git("switch", "-q", "--detach", parent, cwd=work)
                for name, text in files.items():
                    (work / name).parent.mkdir(parents=True, exist_ok=True)
                    (work / name).write_text(text, encoding="utf-8")
                git("add", "-A", cwd=work)
                git("commit", "-m", "Record native release gates", cwd=work)
                git("push", "-f", "origin", f"HEAD:refs/heads/{branch}", cwd=work)
                git("switch", "-q", "--detach", qualified, cwd=work)

            git("switch", "-q", "--detach", qualified, cwd=work)
            orphan = git("commit-tree", "-m", "Unrelated history", git("show", "-s", "--format=%T", "HEAD", cwd=work), cwd=work)
            records = {record: "{}\n", f"docs/release-gates/verdicts/v{version}/a.json": "{}\n"}
            bin_dir = base / "bin"
            bin_dir.mkdir()
            gh = bin_dir / "gh"
            write_bash_script(gh, '#!/usr/bin/env bash\n'
                          'printf \'%s\\n\' "$*" >> "$GH_CALLS"\n'
                          'if test "$1 $2" = "pr list"; then printf \'%s\\n\' "$GH_OPEN"; fi\n')
            gh.chmod(0o755)

            def run(open_pull_requests):
                calls, summary = base / "gh-calls", base / "summary"
                calls.write_text("", encoding="utf-8")
                summary.write_text("", encoding="utf-8")
                (base / "temp").mkdir(exist_ok=True)
                result = subprocess.run(
                    [BASH, "--noprofile", "--norc", "-e", "-o", "pipefail", "-c", script], cwd=work, capture_output=True,
                    text=True, encoding="utf-8", timeout=60, env=dict(
                        environment, PATH=f"{bin_dir}{os.pathsep}{os.environ['PATH']}", GH_CALLS=str(calls),
                        GH_OPEN=str(open_pull_requests), GITHUB_STEP_SUMMARY=str(summary), RUNNER_TEMP=str(base / "temp"),
                        VERSION=version, QUALIFIED_COMMIT=qualified, RELEASE_PR_TOKEN="", RELEASE_SIGNING_KEY="",
                        SIGNER_NAME="", SIGNER_EMAIL="", GH_TOKEN=""))
                return result, [line for line in calls.read_text(encoding="utf-8").splitlines() if line.startswith("pr ")], summary.read_text(encoding="utf-8")

            def create_calls(calls):
                return [call for call in calls if call.startswith("pr create ")]

            with self.subTest(case="branch exists, no open pull request"):
                push_branch(records)
                result, calls, summary = run(0)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(len(create_calls(calls)), 1, calls)
                self.assertIn(f"--head {branch}", create_calls(calls)[0])
                self.assertIn(f"pr merge {branch} --auto --merge", calls)
                self.assertIn("opening it", summary)

            with self.subTest(case="branch exists, pull request already open"):
                result, calls, summary = run(1)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(create_calls(calls), [])
                self.assertIn("already open", summary)

            refused = {
                "records plus a change outside the records paths": lambda: push_branch({**records, "README.md": "changed\n"}),
                "records plus an extra file under tools": lambda: push_branch({**records, "tools/release/extra.py": "x\n"}),
                "commit without this version's record": lambda: push_branch({"docs/release-gates/verdicts/v0.3.2/a.json": "{}\n"}),
                "branch at the qualified commit": lambda: git("push", "-f", "origin", f"{qualified}:refs/heads/{branch}", cwd=work),
                "history unrelated to the qualified commit": lambda: (
                    git("push", "-f", "origin", f"{orphan}:refs/heads/{branch}", cwd=work)),
            }
            for case, prepare in refused.items():
                # Both open-PR states inspect the same remote branch; refusal
                # never mutates it, so publish each candidate once.
                prepare()
                for open_pull_requests in (0, 1):
                    with self.subTest(case=case, open_pull_requests=open_pull_requests):
                        result, calls, _ = run(open_pull_requests)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("refusing to reuse", result.stderr)
                        self.assertEqual(calls, [])

            with self.subTest(case="no branch, pull request already open"):
                git("push", "origin", f":refs/heads/{branch}", cwd=work)
                result, calls, summary = run(1)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(create_calls(calls), [])
                self.assertIn("already open", summary)

    def test_release_cut_only_gains_the_attestation_read_permission_and_regressions_registered(self):
        # Bootstrap-sensitive: main must install these exact release-cut bytes.
        release_cut = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        self.assertEqual(hashlib.sha256(release_cut.encode()).hexdigest(),
                         "c80bdb651944b90ef379d0a289e44baa9f2abcdc86170def08d0b87d6c348a6a")
        # The privileged cut job proves the decided commit is on main before it checks it out:
        # the sha arrives through env, must be exactly 40 lowercase hex, and the repository-bound
        # compare API must report it identical to or behind main, failing the job otherwise.
        cut = release_cut.split("\n  cut:\n", 1)[1].split("\n  promote:", 1)[0]
        guard = cut.index("- name: Prove the decided commit is on main")
        checkout = cut.index("- name: Check out qualified commit")
        self.assertLess(guard, checkout)
        proof = cut[guard:checkout]
        self.assertIn("          DECIDED_SHA: ${{ needs.decide.outputs.sha }}\n", proof)
        self.assertIn('          [[ "$DECIDED_SHA" =~ ^[0-9a-f]{40}$ ]]\n', proof)
        self.assertIn('gh api "repos/${{ github.repository }}/compare/$DECIDED_SHA...main" --jq \'.status\'', proof)
        self.assertIn('if [[ "$status" != ahead && "$status" != identical ]]; then exit 1; fi', proof)
        self.assertNotIn("needs.decide.outputs.sha", proof.split("run: |", 1)[1])
        import ci_paths
        self.assertIn("tools/release/test_release_records.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/release/release_records.py", ci_paths.PYTHON_MODULES)
        self.assertIn("tools/release/release_records.py", ci_paths.CI_ENTRYPOINTS)


# A workflow job produces a native gate record when it runs a producer command. Reading,
# validating, copying or committing records (validate_release_gates.py, apply, guard) is not
# producing one; merely mentioning docs/release-gates is not either.
NATIVE_RECORD_PRODUCER = re.compile(
    r"release_records\.py\s+(?:capture|assemble)\b|native_smoke\.py|--verdict-out\b"
    r"|luminumbra\.verdict\.v1|luminumbra\.smoke")
NATIVE_RECORD_VERIFIER = re.compile(r"validate_release_gates\.py|validate_native_provenance|verify_release\.py")
ATTEST_USES = re.compile(r"^\s*(?:- )?uses: *actions/attest-build-provenance@(\S+) # (v\d+(?:\.\d+)*)\s*$", re.MULTILINE)
# job-level permissions a record-producing job may hold: its contents read, the OIDC and
# attestation writes, and nothing that could publish or alter the repository.
PRODUCER_PERMISSIONS = {"contents": "read", "id-token": "write", "attestations": "write"}
OPTIONAL_PRODUCER_PERMISSIONS = {"actions": "read"}
ASSEMBLED_SMOKE_SUBJECT = (
    "${{ runner.temp }}/assembled/docs/release-gates/verdicts/v${{ needs.plan.outputs.version }}/smoke.json")
SMOKE_VERDICT_COPY = 'cp -- "$RUNNER_TEMP/smoke-record/smoke.json" "$RUNNER_TEMP/raw-verdicts/smoke.json"'
# Every producing job and the exact record paths it attests. A new producing job must be
# added here deliberately, with its subject.
EXPECTED_RECORD_PRODUCERS = {
    "release-records.yml": {
        "capture": "${{ runner.temp }}/release-verdicts-${{ github.run_id }}-${{ github.run_attempt }}/*.json",
        "assemble": ("${{ runner.temp }}/assembled/docs/release-gates/v${{ needs.plan.outputs.version }}.json\n"
                     + ASSEMBLED_SMOKE_SUBJECT),
    },
    "native-smoke.yml": {"smoke": "smoke-out/smoke.json"},
}


def job_permissions(job):
    match = re.search(r"^    permissions:\n((?:      [^\n]+\n)+)", job, re.MULTILINE)
    return None if match is None else dict(re.findall(r"      ([\w-]+): (\w+)", match[1]))


def record_producing_jobs(workflow):
    return {name: job for name, job in jobs(workflow).items() if NATIVE_RECORD_PRODUCER.search(job)}


def attestation_problems(workflow):
    """Return every way a record-producing job fails to attest the records it writes."""
    problems = []
    for name, job in record_producing_jobs(workflow).items():
        permissions = job_permissions(job)
        if permissions is None:
            problems.append(f"{name}: no job-level permissions")
        else:
            for key, expected in PRODUCER_PERMISSIONS.items():
                if permissions.get(key) != expected:
                    problems.append(f"{name}: permission {key}: {expected} is required")
            allowed = {**PRODUCER_PERMISSIONS, **OPTIONAL_PRODUCER_PERMISSIONS}
            for key, level in permissions.items():
                if allowed.get(key) != level:
                    problems.append(f"{name}: permission {key}: {level} is not allowed")
        job_steps = steps(job)
        produced = [i for i, step in enumerate(job_steps) if NATIVE_RECORD_PRODUCER.search(step)]
        attested = [i for i, step in enumerate(job_steps) if "actions/attest-build-provenance" in step]
        if not attested:
            problems.append(f"{name}: produces a native gate record without attesting it")
            continue
        for index in attested:
            step = job_steps[index]
            uses = ATTEST_USES.search(step)
            if uses is None or uses[1] != ATTEST_ACTION_SHA:
                problems.append(f"{name}: attest action must be pinned by the approved full SHA with a version comment")
            if not (value(step, "subject-path", 10) or "").strip():
                problems.append(f"{name}: attest step has no subject-path")
            if value(step, "if", 8) is not None or value(step, "continue-on-error", 8) is not None:
                problems.append(f"{name}: attest step must not be skippable or allowed to fail")
            if re.search(r"secrets\.|token:|push-to-registry|subject-digest|subject-checksums", step):
                problems.append(f"{name}: attest step must use only the built-in token and a file subject")
            if produced and index < max(produced):
                problems.append(f"{name}: attest step must follow the step that produces the record")
        if produced and not any(index > max(produced) for index in attested):
            problems.append(f"{name}: no attest step follows the step that produces the record")
        if "release_records.py assemble" in job:
            copies = [i for i, step in enumerate(job_steps) if SMOKE_VERDICT_COPY in step]
            smoke_attested = [i for i in attested
                              if ASSEMBLED_SMOKE_SUBJECT in (value(job_steps[i], "subject-path", 10) or "").splitlines()]
            if not copies or not any(index > max(copies + produced) for index in smoke_attested):
                problems.append(f"{name}: assembled smoke.json must be attested in this job after copying and assembly")
    return problems


class WorkflowNativeRecordAttestationPolicyTests(unittest.TestCase):
    """Every workflow that writes a native gate record attests it; discovery, not a list."""

    @staticmethod
    def workflows():
        return {path.name: path.read_text(encoding="utf-8")
                for path in sorted((ROOT / ".github/workflows").glob("*.yml"))}

    def test_discovered_producers_match_the_pinned_inventory_and_are_clean(self):
        discovered = {name: sorted(record_producing_jobs(text)) for name, text in self.workflows().items()
                      if record_producing_jobs(text)}
        self.assertEqual(discovered, {name: sorted(jobs_) for name, jobs_ in EXPECTED_RECORD_PRODUCERS.items()})
        for name, text in self.workflows().items():
            with self.subTest(workflow=name):
                self.assertEqual(attestation_problems(text), [])

    def test_each_producing_job_attests_exactly_its_pinned_record_subject(self):
        for name, expected in EXPECTED_RECORD_PRODUCERS.items():
            text = self.workflows()[name]
            for job_name, subject in expected.items():
                with self.subTest(workflow=name, job=job_name):
                    job = jobs(text)[job_name]
                    attest = [step for step in steps(job) if "actions/attest-build-provenance" in step]
                    self.assertEqual(len(attest), 1)
                    self.assertEqual(value(attest[0], "subject-path", 10), subject)
                    self.assertEqual(job_permissions(job)["id-token"], "write")
                    self.assertEqual(job_permissions(job)["attestations"], "write")
                    self.assertEqual(job_permissions(job)["contents"], "read")

    def test_release_records_attests_smoke_after_copy_and_assembly(self):
        workflow = self.workflows()["release-records.yml"]
        self.assertEqual(attestation_problems(workflow), [])
        assembly = jobs(workflow)["assemble"]
        items = steps(assembly)
        gather = next(i for i, step in enumerate(items) if SMOKE_VERDICT_COPY in step)
        assemble = next(i for i, step in enumerate(items) if "release_records.py assemble" in step)
        attest = next(i for i, step in enumerate(items)
                      if ASSEMBLED_SMOKE_SUBJECT in (value(step, "subject-path", 10) or "").splitlines())
        self.assertLess(items[gather].index(SMOKE_VERDICT_COPY), items[gather].index("release_records.py assemble"))
        self.assertLess(gather, attest)
        self.assertLess(assemble, attest)
        self.assertIn("github.ref == 'refs/heads/main'", value(assembly, "if", 4))
        self.assertIn("ref: ${{ needs.plan.outputs.commit }}", assembly)

    def test_release_records_without_smoke_attestation_is_flagged(self):
        workflow = self.workflows()["release-records.yml"]
        self.assertEqual(attestation_problems(workflow), [])
        subject_line = "            " + ASSEMBLED_SMOKE_SUBJECT + "\n"
        self.assertEqual(workflow.count(subject_line), 1)
        for replacement in ("", subject_line.replace("assembled/docs/release-gates/verdicts/v${{ needs.plan.outputs.version }}",
                                                                   "raw-verdicts"),
                            subject_line.replace("smoke.json", "survey.json")):
            with self.subTest(replacement=replacement):
                missing = workflow.replace(subject_line, replacement, 1)
                self.assertIn("assemble: assembled smoke.json must be attested in this job after copying and assembly",
                              attestation_problems(missing))
        # Attesting the same subject in capture cannot cover the later assembly copy.
        missing = workflow.replace(subject_line, "", 1)
        capture_subject = "          subject-path: " + EXPECTED_RECORD_PRODUCERS["release-records.yml"]["capture"]
        wrong_job = missing.replace(capture_subject, "          subject-path: |\n            "
                                    + EXPECTED_RECORD_PRODUCERS["release-records.yml"]["capture"] + "\n"
                                    + subject_line.rstrip(), 1)
        self.assertIn("assemble: assembled smoke.json must be attested in this job after copying and assembly",
                      attestation_problems(wrong_job))
        items = steps(jobs(workflow)["assemble"])
        gather = next(step for step in items if SMOKE_VERDICT_COPY in step)
        attest = next(step for step in items if "actions/attest-build-provenance" in step)
        reordered = workflow.replace(attest, "", 1).replace(gather, attest + gather, 1)
        self.assertIn("assemble: assembled smoke.json must be attested in this job after copying and assembly",
                      attestation_problems(reordered))
        self.assertIn("assemble: assembled smoke.json must be attested in this job after copying and assembly",
                      attestation_problems(workflow.replace(SMOKE_VERDICT_COPY, "true", 1)))

    def test_synthetic_producer_without_attestation_is_flagged(self):
        unattested = textwrap.dedent("""\
            name: Synthetic native record
            on: workflow_dispatch
            permissions:
              contents: read
            jobs:
              capture:
                runs-on: [self-hosted, windows, x64, lum-windows]
                permissions:
                  contents: read
                steps:
                  - name: Write a record
                    run: python -I -B tools/release/native_smoke.py --out smoke.json
                  - name: Upload
                    uses: actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9 # v7.0.2
                    with:
                      path: smoke.json
            """)
        self.assertEqual(sorted(record_producing_jobs(unattested)), ["capture"])
        problems = attestation_problems(unattested)
        self.assertIn("capture: produces a native gate record without attesting it", problems)
        self.assertIn("capture: permission id-token: write is required", problems)
        self.assertIn("capture: permission attestations: write is required", problems)

    def test_every_weakening_of_an_attest_step_is_flagged(self):
        good = jobs(self.workflows()["release-records.yml"])["capture"]
        text = "name: Synthetic\non: push\njobs:\n  capture:\n" + good
        self.assertEqual(attestation_problems(text), [])
        pin = f"actions/attest-build-provenance@{ATTEST_ACTION_SHA} # v4.2.2"
        self.assertIn(pin, text)
        weakened = {
            "tag pin": (pin, "actions/attest-build-provenance@v4"),
            "unknown sha": (pin, "actions/attest-build-provenance@" + "a" * 40 + " # v4.2.2"),
            "missing version comment": (pin, f"actions/attest-build-provenance@{ATTEST_ACTION_SHA}"),
            "no id-token": ("      id-token: write\n", ""),
            "no attestations": ("      attestations: write\n", ""),
            "extra write": ("      attestations: write\n", "      attestations: write\n      contents: write\n"),
            "empty subject": (next(line for line in text.splitlines() if "subject-path:" in line).strip(), "subject-path:"),
            "skippable": ("      - name: Attest native verdicts\n", "      - name: Attest native verdicts\n        if: ${{ false }}\n"),
            "may fail": ("      - name: Attest native verdicts\n",
                         "      - name: Attest native verdicts\n        continue-on-error: true\n"),
        }
        for label, (old, new) in weakened.items():
            with self.subTest(label):
                self.assertIn(old, text)
                self.assertNotEqual(attestation_problems(text.replace(old, new, 1)), [])
        # Attesting before the producing step records nothing about the record.
        names = re.split(r"(?=^      - name: )", text, flags=re.MULTILINE)
        produce = next(i for i, step in enumerate(names) if NATIVE_RECORD_PRODUCER.search(step))
        attest = next(i for i, step in enumerate(names) if "attest-build-provenance" in step)
        names[produce], names[attest] = names[attest], names[produce]
        self.assertNotEqual(attestation_problems("".join(names)), [])

    def test_verifier_workflow_jobs_may_read_attestations_with_the_builtin_token(self):
        verifying = {}
        for name, text in self.workflows().items():
            for job_name, job in jobs(text).items():
                if NATIVE_RECORD_VERIFIER.search(job) and not NATIVE_RECORD_PRODUCER.search(job):
                    verifying[(name, job_name)] = job
        self.assertGreaterEqual(set(verifying), {("release-cut.yml", "decide"), ("release.yml", "source"),
                                                ("release-records.yml", "plan")})
        for (name, job_name), job in verifying.items():
            with self.subTest(workflow=name, job=job_name):
                self.assertIn(job_permissions(job).get("attestations"), ("read", "write"))
                self.assertRegex(job, r"GH_TOKEN: \$\{\{ (?:github\.token|secrets\.GITHUB_TOKEN) \}\}")
                self.assertNotRegex(job, r"RELEASE_PR_TOKEN")

    def test_validator_pins_the_discovered_producer_workflow_and_trigger_ref(self):
        source = (ROOT / "tools/release/validate_release_gates.py").read_text(encoding="utf-8")
        records = re.search(r'^RECORDS_WORKFLOW = "([^"]+)"', source, re.MULTILINE)[1]
        self.assertIn(Path(records).name, EXPECTED_RECORD_PRODUCERS)
        self.assertEqual(set(EXPECTED_RECORD_PRODUCERS), {"release-records.yml", "native-smoke.yml"})
        self.assertTrue((ROOT / records).is_file())
        producers = re.search(r"^RECORD_PRODUCERS = (\{[^}]*\})", source, re.MULTILINE)[1]
        self.assertEqual(set(re.findall(r'"(\w+)": RECORDS_WORKFLOW', producers)), {"record", "verdict", "smoke"})
        ref = re.search(r'^ATTESTATION_TRUSTED_REF = "([^"]+)"', source, re.MULTILINE)[1]
        # The records workflow runs on pushes to this one branch, so only this ref may sign.
        text = self.workflows()[Path(records).name]
        triggers = text.split("\njobs:\n", 1)[0]
        self.assertIn("    branches: [main]", triggers)
        self.assertEqual(ref, "refs/heads/main")
        for job in jobs(text).values():
            self.assertIn("github.ref == 'refs/heads/main'", value(job, "if", 4))
        self.assertIn("--source-ref", source)
        self.assertIn("--signer-workflow", source)

    def test_release_and_release_cut_verify_through_the_same_validator_check(self):
        for name, job_name in (("release.yml", "source"), ("release-cut.yml", "decide")):
            with self.subTest(workflow=name):
                job = jobs(self.workflows()[name])[job_name]
                self.assertIn("validate_release_gates.py", job)
                self.assertRegex(job, r'--verdicts "?[^\n]*docs/release-gates/verdicts/v')
                self.assertIn('--repository "$GITHUB_REPOSITORY"' if name == "release-cut.yml"
                              else '--repository "${GITHUB_REPOSITORY}"', job)


class ReleaseBinaryPackagesFailClosedTests(unittest.TestCase):
    """Every release must ship Windows and Linux binaries; no variable may skip them."""

    WORKFLOWS = ("release.yml", "release-cut.yml", "verify-release.yml")

    def read(self, name):
        return (ROOT / ".github/workflows" / name).read_text(encoding="utf-8")

    def test_no_workflow_consults_the_binary_release_variable(self):
        for name in sorted(path.name for path in (ROOT / ".github/workflows").glob("*.yml")):
            text = self.read(name)
            with self.subTest(workflow=name):
                self.assertNotRegex(text, r"vars\.ENABLE_BINARY_RELEASES")
                # The CMake cache option -DENABLE_BINARY_RELEASES=ON/OFF is a different switch.
                self.assertEqual([line for line in text.splitlines()
                                  if "ENABLE_BINARY_RELEASES" in line and "-DENABLE_BINARY_RELEASES=" not in line],
                                 [])

    def test_binary_jobs_have_no_skip_condition_and_stay_on_hosted_runners(self):
        release_jobs = jobs(self.read("release.yml"))
        expected = {"binary-linux": "ubuntu-24.04", "binary-windows": "windows-2025",
                    "publish-binaries": "ubuntu-24.04"}
        for name, runner in expected.items():
            with self.subTest(job=name):
                self.assertIn(name, release_jobs)
                job = release_jobs[name].split("\n    steps:", 1)[0]
                self.assertIsNone(value(job, "if", 4), "a binary job must not be conditional")
                self.assertEqual(value(job, "runs-on", 4), runner)
        self.assertEqual(value(release_jobs["publish-binaries"], "needs", 4),
                         "[source, binary-linux, binary-windows]")

    def test_publish_requires_every_binary_job_to_succeed(self):
        shell = jobs(self.read("release-cut.yml"))["publish"].split("        run: |\n", 1)[1]
        loop = shell[shell.index("for job in "):shell.index("\n          done\n")]
        for name in ("Signed source release", "Dormant binary package / Linux",
                     "Dormant binary package / Windows", "Publish enabled binary packages"):
            self.assertIn(f'"{name}"', loop)
        # The only accepted conclusion is success: no skipped-job exemption remains.
        self.assertNotIn("skipped", loop)
        self.assertEqual(loop.count("continue"), 1)
        self.assertIn("test \"$result\" = success; then continue; fi", loop)

    def test_verify_release_never_downgrades_to_source_only(self):
        self.assertNotIn("--source-only", self.read("verify-release.yml"))
        self.assertNotIn("SOURCE_ONLY", self.read("verify-release.yml"))

    def test_release_job_names_match_the_publish_gate(self):
        release_jobs = jobs(self.read("release.yml"))
        names = {value(job.split("\n    steps:", 1)[0], "name", 4) for job in release_jobs.values()}
        self.assertTrue({"Signed source release", "Dormant binary package / Linux",
                         "Dormant binary package / Windows", "Publish enabled binary packages"} <= names)


class ReleaseCutRecoveryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")

    def test_decide_logs_each_branch_and_validator_tail(self):
        shell = value(steps(jobs(self.workflow)["decide"])[1], "run", 8)
        self.assertIn('echo "$branch: action=$action reason=$(jq -r \'.reason\' decision.json)"', shell)
        self.assertIn('tail -n 30 "${RUNNER_TEMP}/release-gates-$branch.log"', shell)
        self.assertIn("--waiting-exit-code 3", shell)
        self.assertIn('if test "$gate_status" = 3; then release_gate=waiting; fi', shell)
        self.assertLess(shell.index('echo "$branch: action='), shell.index("# Consider a ready devel"))

    def test_dry_run_checks_credentials_in_the_release_environment(self):
        blocks = jobs(self.workflow)
        self.assertIn("dry-run-credentials", set(blocks))
        job = blocks["dry-run-credentials"]
        self.assertEqual(value(job, "environment", 4), "release-cut")
        self.assertEqual(value(job, "runs-on", 4), "ubuntu-24.04")
        self.assertEqual(value(job, "contents", 6), "read")
        self.assertIsNone(value(job, "needs", 4))
        self.assertIsNone(value(job, "continue-on-error", 4))
        condition = value(job, "if", 4)
        self.assertEqual(condition, "github.event_name == 'workflow_dispatch' && inputs.dry_run")
        for event, dry_run in product(("workflow_dispatch", "schedule", "push", "pull_request"), (True, False)):
            with self.subTest(event=event, dry_run=dry_run):
                self.assertEqual(bool(WorkflowBaseEditPolicyTests.expression(condition, {
                    "github.event_name": event, "inputs.dry_run": dry_run})),
                    event == "workflow_dispatch" and dry_run)
        items = steps(job)
        self.assertEqual(len(items), 1)
        step = items[0]
        self.assertEqual(value(step, "shell", 8), "bash")
        self.assertIsNone(value(step, "if", 8))
        self.assertIsNone(value(step, "continue-on-error", 8))
        self.assertNotIn("uses:", job)
        expected = {"RELEASE_PR_TOKEN", "RELEASE_SIGNING_KEY", "RELEASE_SIGNER_NAME", "RELEASE_SIGNER_EMAIL"}
        # Sweep all credential consumers, including the later release-record signing job.
        consumers = blocks["promote"] + blocks["cut"] + (
            ROOT / ".github/workflows/release-records.yml").read_text(encoding="utf-8")
        self.assertEqual(set(re.findall(r"(?:secrets|vars)\.(RELEASE_\w+)", consumers)), expected)
        self.assertEqual(set(re.findall(r"^          (\w+):", step, re.MULTILINE)), expected)
        for name in sorted(expected):
            source = "vars" if name.startswith("RELEASE_SIGNER_") else "secrets"
            self.assertEqual(value(step, name, 10), "${{ " + source + "." + name + " }}")
        script = value(step, "run", 8)
        # Only builtins inspect presence; no checkout, external calls, writes or secret output.
        self.assertEqual(script, textwrap.dedent('''\
            set -euo pipefail
            missing=false
            for name in RELEASE_PR_TOKEN RELEASE_SIGNING_KEY RELEASE_SIGNER_NAME RELEASE_SIGNER_EMAIL; do
              if test -z "${!name:-}"; then
                echo "::error::$name must be configured in the release-cut environment." >&2
                missing=true
              fi
            done
            test "$missing" = false'''))

    def test_dry_run_refuses_each_empty_or_unset_credential_without_disclosing_values(self):
        blocks = jobs(self.workflow)
        self.assertIn("dry-run-credentials", set(blocks))
        script = value(steps(blocks["dry-run-credentials"])[0], "run", 8)
        names = ("RELEASE_PR_TOKEN", "RELEASE_SIGNING_KEY", "RELEASE_SIGNER_NAME", "RELEASE_SIGNER_EMAIL")
        # Sixteen presence combinations plus four unset cases bound the subprocess work.
        cases = [dict(zip(names, present)) for present in product((False, True), repeat=4)]
        cases += [{name: None if name == unset else True for name in names} for unset in names]
        for present in cases:
            with self.subTest(present=present):
                env = {key: val for key, val in os.environ.items() if key not in names}
                for name, state in present.items():
                    if state is not None:
                        env[name] = "opaque-'\"-$()-`value`\nsecond line" if state else ""
                result = run_bash_script(script, env=env, capture_output=True, text=True, encoding="utf-8",
                                         timeout=HANG_GUARD_SECONDS)
                missing = [name for name in names if not present[name]]
                self.assertEqual(result.returncode, 1 if missing else 0, result.stderr)
                self.assertEqual(result.stdout, "")
                self.assertEqual(result.stderr, "".join(
                    f"::error::{name} must be configured in the release-cut environment.\n" for name in missing))

    def exercise(self, existing="101\tcompleted\tfailure", published=False, dispatched="303",
                 dispatch_error=False, list_error=False, watch_error=False, resume=True, publish_id=None,
                 other_releases=0, page_failure=False, decision=None, download_error=False):
        blocks = jobs(self.workflow)
        state = value(steps(blocks["resume-state"])[0], "run", 8)
        download = value(steps(blocks["resume"])[0], "run", 8)
        build = value(steps(blocks["resume"])[1], "run", 8)
        cut = value(steps(blocks["cut"])[-1], "run", 8)
        cut = cut[cut.index("dispatch=true"):]
        publish = value(steps(blocks["publish"])[0], "run", 8)
        stub = r"""
            git() {
              echo "Unexpected git call: $*" >&2
              return 2
            }
            gh() {
              case "$1 $2" in
                "release list") echo "Capped release list is not allowed." >&2; return 2 ;;
                "release view")
                  if test "$PUBLISHED" = true; then echo false; else echo true; fi ;;
                "run list")
                  test "$LIST_ERROR" = false || return 1
                  [[ "$*" == *"--branch v0.3.2-rc.1 --event workflow_dispatch --limit 1"* ]] || return 2
                  # Publish must use the cut output, even if a newer run appears.
                  if test "$PHASE" = publish; then echo 909
                  elif [[ "$*" == *status,conclusion* ]]; then printf '%s\n' "$EXISTING"
                  elif test -n "$EXISTING"; then echo 101; fi ;;
                "workflow run"|"api --method")
                  echo DISPATCH >> "$CALLS"
                  test "$DISPATCH_ERROR" = false || return 1
                  if test "$1" = api; then
                    [[ "$*" == *return_run_details=true* ]] || return 2
                    [[ "$*" == *ref=v0.3.2-rc.1* ]] || return 2
                    [[ "$*" == *workflow_run_id* ]] || return 2
                    printf '%s\n' "$DISPATCHED"
                  fi ;;
                "run watch")
                  echo "WATCH $3" >> "$CALLS"
                  test "$WATCH_ERROR" = false ;;
                "api -H")
                  # The helper download: the devel branch, through the contents API.
                  test "$DOWNLOAD_ERROR" = false || return 1
                  [[ "$4" == "repos/owner/repo/contents/tools/release/release_cut.py?ref=refs/heads/devel" ]] || return 2
                  cat "$REAL_HELPER" ;;
                "api --paginate")
                  if [[ "$3" == "repos/owner/repo/releases?per_page=100" ]]; then
                    # Emulate gh: apply --jq to every REST page in turn; a failing later
                    # page exits non-zero after the earlier pages were already printed.
                    [[ "$4" == --jq ]] || return 2
                    while IFS= read -r page; do
                      if test "$page" = FAIL; then return 1; fi
                      printf '%s\n' "$page" | jq -c "$5" || return 1
                    done <<< "$RELEASE_PAGES"
                  else echo success; fi ;;
                "release edit") echo PUBLISH >> "$CALLS" ;;
                *) echo "Unexpected gh call: $*" >&2; return 2 ;;
              esac
            }
            sleep() { echo UNEXPECTED_SLEEP >&2; return 2; }
        """
        with tempfile.TemporaryDirectory(prefix="release recovery ") as directory:
            root = Path(directory)
            calls = root / "calls"
            calls.touch()

            def run_step(script, outputs, extra_env=None, preface=""):
                outputs.touch()
                return run_bash_script(REQUIRE_JQ + textwrap.dedent(stub) + "\nPHASE=cut\n" + preface + ubuntu_workflow_script(script),
                                       capture_output=True, text=True, encoding="utf-8",
                                       env={**env, "GITHUB_OUTPUT": outputs.as_posix(), **(extra_env or {})})

            def read_outputs(path):
                return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines() if "=" in line)

            # REST release pages, newest first, 100 per page. The target is the oldest entry,
            # far beyond any 200-entry cap; a failing page follows it when requested.
            rest = [dict(tag_name=f"v0.1.{number}", draft=False) for number in range(other_releases)]
            rest.append(dict(tag_name="v0.3.2-rc.1", draft=not published, name="the target"))
            pages = [json.dumps(rest[start:start + 100]) for start in range(0, len(rest), 100)]
            env = {**os.environ, "RELEASE_PAGES": "\n".join(pages + (["FAIL"] if page_failure else [])),
                   "EXISTING": existing, "PUBLISHED": str(published).lower(),
                   "DISPATCHED": dispatched, "DISPATCH_ERROR": str(dispatch_error).lower(),
                   "LIST_ERROR": str(list_error).lower(), "WATCH_ERROR": str(watch_error).lower(),
                   "DOWNLOAD_ERROR": str(download_error).lower(), "CALLS": calls.as_posix(),
                   "RUNNER_TEMP": root.as_posix(), "REAL_HELPER": (ROOT / "tools/release/release_cut.py").as_posix(),
                   "GITHUB_STEP_SUMMARY": (root / "summary").as_posix(), "GITHUB_REPOSITORY": "owner/repo",
                   "TAG": "v0.3.2-rc.1", "SHA": "a" * 40}
            cut_env = {"BUILD_ACTION": "", "RESUME_RUN_ID": "", "MISSING_DRAFT": ""}
            result = None
            if resume:
                # The resume jobs, in order: state, helper download, decision. Each step gets only
                # the environment its job declares, with the outputs of the earlier jobs.
                result = run_step(state, root / "state-output")
                if result.returncode == 0:
                    state_output = read_outputs(root / "state-output")
                    downloaded = run_step(download, root / "download-output")
                    result = subprocess.CompletedProcess(downloaded.args, downloaded.returncode, "",
                                                         result.stderr + downloaded.stderr)
                if result.returncode == 0:
                    built = run_step(build, root / "build-output", {
                        "RELEASES": state_output["releases"], "EXISTING_RUN": state_output["existing"],
                        "RUN_LIST_FAILED": state_output["run_list_failed"]})
                    result = subprocess.CompletedProcess(built.args, built.returncode, "",
                                                         result.stderr + built.stderr)
                    outputs = read_outputs(root / "build-output")
                    cut_env = {"BUILD_ACTION": outputs.get("build_action", ""),
                               "RESUME_RUN_ID": outputs.get("run_id", ""),
                               "MISSING_DRAFT": outputs.get("missing_draft", "")}
            cut_env.update(decision or {})
            selected = ""
            if result is None or result.returncode == 0:
                result = run_step(cut, root / "output", cut_env, f"\nresume={str(resume).lower()}\n")
                selected = next((line.split("=", 1)[1] for line in (root / "output").read_text(encoding="utf-8").splitlines()
                                 if line.startswith("run_id=")), "")
            if result.returncode == 0:
                result = run_bash_script(REQUIRE_JQ + textwrap.dedent(stub) + '\nPHASE=publish\n' + publish,
                                         env={**env, "RELEASE_RUN_ID": selected if publish_id is None else publish_id},
                                         capture_output=True, text=True, encoding="utf-8")
            return result, calls.read_text(encoding="utf-8").splitlines(), selected

    def test_failed_and_cancelled_runs_dispatch_and_watch_the_returned_id(self):
        for conclusion in ("failure", "cancelled", "timed_out", "startup_failure", "action_required",
                           "stale", "neutral", "skipped", "unknown"):
            with self.subTest(conclusion=conclusion):
                result, calls, selected = self.exercise(f"202\tcompleted\t{conclusion}")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual((calls, selected), (["DISPATCH", "WATCH 303", "PUBLISH"], "303"))

    def test_ubuntu_helper_uses_selected_interpreter_and_lf_output(self):
        # Simulate native Python's CRLF stdout on every host, behind an absolute
        # executable path with spaces. No parent mock crosses
        # the child boundary; the selected interpreter runs the real helper.
        with tempfile.TemporaryDirectory(prefix="native python ") as directory:
            root = Path(directory)
            interpreter = root / "selected Python"
            driver = ("import runpy, sys; sys.stdout.reconfigure(newline='\\r\\n'); "
                      "sys.argv = sys.argv[1:]\n"
                      "if sys.argv[0] == '-c':\n"
                      "    code = sys.argv[1]; sys.argv = sys.argv[1:]; exec(code)\n"
                      "else: runpy.run_path(sys.argv[0], run_name='__main__')")
            write_bash_script(interpreter, "#!/usr/bin/env bash\nshift 2\nexec " +
                              shlex.quote(sys.executable) + " -I -B -c " + shlex.quote(driver) + ' "$@"\n')
            interpreter.chmod(0o755)
            fallback = root / "python3"
            fallback.write_bytes(interpreter.read_bytes())
            fallback.chmod(0o755)
            helper = root / "helper.py"
            helper.write_text("import sys\nassert sys.flags.isolated and sys.dont_write_bytecode\nprint('reuse')\n",
                              encoding="utf-8")
            with patch.object(sys, "executable", interpreter.as_posix()):
                script = ubuntu_workflow_script('action=$(env -i PATH="$PATH" python3 -I -B ' +
                                                shlex.quote(helper.as_posix()) + ')\n'
                                                'test "$action" = reuse\n')
            result = run_bash_script(script, capture_output=True, text=True, encoding="utf-8",
                                     env=dict(os.environ, PATH=str(root) + os.pathsep + os.environ["PATH"]))
            self.assertEqual(result.returncode, 0, result.stderr)
        with patch.object(sys, "executable", "C:/Program Files/Python/Python.EXE"):
            self.assertIn("'C:/Program Files/Python/Python.EXE' -I -B -c ",
                          ubuntu_workflow_script("python3 -I -B helper.py"))

    def test_active_and_successful_runs_are_reused(self):
        for status, conclusion in (("queued", "unknown"), ("in_progress", "unknown"),
                                   ("waiting", "unknown"), ("pending", "unknown"),
                                   ("requested", "unknown"), ("completed", "success")):
            with self.subTest(status=status):
                result, calls, selected = self.exercise(f"202\t{status}\t{conclusion}")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual((calls, selected), (["WATCH 202", "PUBLISH"], "202"))

    def test_published_release_ignores_failed_runs(self):
        result, calls, selected = self.exercise(published=True, list_error=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((calls, selected), ([], ""))

    def test_missing_run_dispatches_and_two_failures_then_success_recovers(self):
        for existing in ("", "101\tcompleted\tfailure", "202\tcompleted\tfailure", "303\tcompleted\tsuccess"):
            result, calls, selected = self.exercise(existing)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(selected, "303")
            self.assertEqual(calls, (["DISPATCH"] if not existing.endswith("success") else [])
                             + ["WATCH 303", "PUBLISH"])
        result, calls, selected = self.exercise(resume=False, list_error=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((calls, selected), (["DISPATCH", "WATCH 303", "PUBLISH"], "303"))

    def test_partial_unknown_and_failed_api_data_never_publish(self):
        for change in (dict(existing="101"), dict(existing="101\tunknown\tunknown"),
                       dict(existing="null\tcompleted\tsuccess"), dict(existing="101\tcompleted"),
                       dict(existing="101\tcompleted\tsuccess\textra"), dict(list_error=True),
                       dict(existing="101\tcompleted\tsuccess\n202\tcompleted\tfailure"),
                       dict(dispatched=""), dict(dispatched="null"), dict(dispatched="303\n909"),
                       dict(dispatch_error=True), dict(watch_error=True),
                       dict(publish_id=""), dict(publish_id="null"), dict(publish_id="303\n909")):
            with self.subTest(change=change):
                result, calls, _ = self.exercise(**change)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("PUBLISH", calls)

    def test_resume_sees_a_target_release_beyond_any_capped_listing(self):
        # 250 newer releases precede the target, so a 200-entry cap would not see it.
        for published, expected in ((False, ["WATCH 202", "PUBLISH"]), (True, [])):
            with self.subTest(published=published):
                result, calls, selected = self.exercise("202\tcompleted\tsuccess", published=published,
                                                        other_releases=250)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, expected)
                self.assertEqual(selected, "202" if not published else "")
        # A draft older than the cap is not "absent": its successful run is reused, not rebuilt.
        result, calls, _ = self.exercise("202\tcompleted\tsuccess", other_releases=250)
        self.assertNotIn("DISPATCH", calls)

    def test_incomplete_release_lookup_refuses_to_dispatch(self):
        for change in (dict(page_failure=True, other_releases=250), dict(page_failure=True),
                       dict(page_failure=True, existing=""),
                       dict(page_failure=True, existing="202\tcompleted\tfailure")):
            with self.subTest(change=change):
                result, calls, selected = self.exercise(**change)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Could not read release resumption inputs; refusing to dispatch.", result.stderr)
                self.assertNotIn("Capped release list", result.stderr)
                self.assertEqual((calls, selected), ([], ""))

    def test_release_lookup_is_complete_and_never_capped(self):
        state = value(steps(jobs(self.workflow)["resume-state"])[0], "run", 8)
        lookup = state[:state.index("run_list_failed=false")]
        self.assertIn('gh api --paginate "repos/${GITHUB_REPOSITORY}/releases?per_page=100"', lookup)
        self.assertNotIn("gh release list", self.workflow.split("  resume-state:\n", 1)[1].split("  publish:\n", 1)[0])
        self.assertNotIn("--limit", lookup)
        self.assertNotRegex(lookup, r"releases/tags/")
        # The lookup is one of the refusing inputs, ahead of the run lookup and any decision.
        self.assertLess(lookup.index("gh api --paginate"), lookup.index("refusing to dispatch"))
        self.assertLess(lookup.index("refusing to dispatch"), state.index("gh run list"))

    def test_devel_helper_runs_only_in_the_job_without_credentials(self):
        blocks = jobs(self.workflow)
        for name in ("resume-state", "cut", "promote", "publish"):
            with self.subTest(job=name):
                self.assertNotIn("python3", blocks[name])
        # Every python3 line anywhere in the credential-bearing jobs would be in a scrubbed environment.
        for name in ("resume", "cut", "promote", "publish"):
            with self.subTest(job=name):
                for line in blocks[name].splitlines():
                    if "python3" in line and not line.lstrip().startswith("#"):
                        self.assertIn('env -i PATH="$PATH" python3 -I -B', line)
        resume = blocks["resume"]
        header = resume.split("    steps:\n", 1)[0]
        self.assertNotIn("environment:", header)
        self.assertNotRegex(header, r": write\b")
        self.assertIn("permissions:\n      contents: read\n", header)
        self.assertNotIn("secrets.", resume)
        self.assertNotIn("persist-credentials", resume)
        download, build = steps(resume)
        # The step that runs the helper holds no token; the token step runs nothing it downloaded.
        self.assertNotRegex(build, r"GH_TOKEN|GITHUB_TOKEN|github\.token|RELEASE_SIGNING_KEY|RELEASE_PR_TOKEN|secrets\.")
        self.assertNotIn("python3", download)
        self.assertEqual(sorted(re.findall(r"^          (\w+):", build.split("        env:\n", 1)[1].split("        run:", 1)[0],
                                           re.MULTILINE)),
                         ["EXISTING_RUN", "RELEASES", "RUN_LIST_FAILED", "TAG"])
        invocations = [line for line in value(build, "run", 8).splitlines()
                       if "python3" in line and not line.lstrip().startswith("#")]
        self.assertEqual(len(invocations), 2)
        for line in invocations:
            self.assertIn('env -i PATH="$PATH" python3 -I -B "$helper" resume-build', line)
            self.assertNotRegex(line, r"RELEASE_SIGNING_KEY|GH_TOKEN|RELEASE_PR_TOKEN")
        # The signing key and the write token live only in the cut job, which downloads and runs nothing.
        cut = blocks["cut"]
        self.assertIn("RELEASE_SIGNING_KEY: ${{ secrets.RELEASE_SIGNING_KEY }}", cut)
        self.assertNotIn("release_cut.py", cut)
        self.assertNotRegex(cut, r"git show refs/remotes/|/contents/|curl|wget")
        self.assertNotIn("RELEASE_SIGNING_KEY", blocks["resume-state"] + resume)
        self.assertEqual(self.workflow.count("tools/release/release_cut.py?ref=refs/heads/devel"), 1)

    def test_cut_accepts_only_the_closed_set_of_resume_decisions(self):
        for decision in (dict(BUILD_ACTION=""), dict(BUILD_ACTION="other"), dict(BUILD_ACTION="Published"),
                         dict(BUILD_ACTION="reuse\ndispatch"), dict(MISSING_DRAFT=""), dict(MISSING_DRAFT="yes"),
                         dict(BUILD_ACTION="reuse", RESUME_RUN_ID=""), dict(BUILD_ACTION="reuse", RESUME_RUN_ID="0"),
                         dict(BUILD_ACTION="reuse", RESUME_RUN_ID="12x")):
            with self.subTest(decision=decision):
                result, calls, selected = self.exercise(decision=decision)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual((calls, selected), ([], ""))
        # A published answer ends the step with no run ID and no dispatch, as the publish job expects.
        result, calls, selected = self.exercise(published=True, decision=dict(BUILD_ACTION="published"))
        self.assertEqual((result.returncode, calls, selected), (0, [], ""))
        # Reusing a run is accepted only with a numeric run ID, and dispatches nothing.
        result, calls, selected = self.exercise(decision=dict(BUILD_ACTION="reuse", RESUME_RUN_ID="404"))
        self.assertEqual((result.returncode, calls, selected), (0, ["WATCH 404", "PUBLISH"], "404"))

    def test_helper_download_failure_refuses_before_any_decision(self):
        result, calls, selected = self.exercise(download_error=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Could not read release resumption inputs; refusing to dispatch.", result.stderr)
        self.assertEqual((calls, selected), ([], ""))

    def test_cut_output_is_wired_to_publish_without_a_latest_run_lookup(self):
        blocks = jobs(self.workflow)
        self.assertIn("run_id: ${{ steps.release.outputs.run_id }}", blocks["cut"])
        self.assertIn("        id: release\n", blocks["cut"])
        self.assertIn("RELEASE_RUN_ID: ${{ needs.cut.outputs.run_id }}", blocks["publish"])
        self.assertNotIn("gh run list", blocks["publish"])

    def test_resume_is_deferred_once_so_devel_progress_cannot_starve(self):
        shell = value(steps(jobs(self.workflow)["decide"])[1], "run", 8)
        tail = shell[shell.index("action=$(jq -r '.action' decision.json)"):]
        # Execute the actual selection tail for both branches, with only JSON I/O stubbed.
        stub = r'''
            jq() {
              case "$2" in
                .action) cat "$3" ;;
                *) echo value ;;
              esac
            }
            resume_decision=
            for branch in main devel; do
              if test "$branch" = main; then CURRENT_ACTION=$MAIN_ACTION
              else CURRENT_ACTION=$DEVEL_ACTION; fi
              printf '%s\n' "$CURRENT_ACTION" > decision.json
        '''
        for main, devel, expected in (("RESUME-CUT", "PROMOTE", "PROMOTE"),
                                      ("RESUME-CUT", "BUMP-DEVEL", "BUMP-DEVEL"),
                                      ("RESUME-CUT", "RESUME-PR", "RESUME-PR"),
                                      ("RESUME-CUT", "NOOP", "RESUME-CUT"),
                                      ("CUT-RC", "PROMOTE", "CUT-RC"), ("FINALIZE", "PROMOTE", "FINALIZE"),
                                      ("NOOP", "PROMOTE", "PROMOTE"),
                                      ("NOOP", "NOOP", None)):
            with self.subTest(main=main, devel=devel), tempfile.TemporaryDirectory() as directory:
                output = Path(directory) / "output"
                output.touch()
                result = run_bash_script(textwrap.dedent(stub) + tail, env={**os.environ,
                    "MAIN_ACTION": main, "DEVEL_ACTION": devel, "GITHUB_OUTPUT": output.as_posix(),
                    "GITHUB_STEP_SUMMARY": (Path(directory) / "summary").as_posix()}, cwd=directory, capture_output=True, text=True, encoding="utf-8")
                self.assertEqual(result.returncode, 0, result.stderr)
                actions = [line for line in output.read_text(encoding="utf-8").splitlines() if line.startswith("action=")]
                self.assertEqual(actions, [f"action={expected}"] if expected else [])


MUTABLE_HELPER_INTERPRETERS = re.compile(r"^(?:python[\d.]*|bash|sh|dash|node|ruby|perl|pwsh|source|\.)$")
SECRET_REFERENCE = re.compile(r"secrets\.|github\.token")
TOKEN_NAMES = re.compile(r"RELEASE_SIGNING_KEY|RELEASE_PR_TOKEN|GH_TOKEN|GITHUB_TOKEN")
SIMPLE_ASSIGNMENT = re.compile(r"(\w+)=(?:\"([^\"]*)\"|'([^']*)'|(\S*))")
FETCHED_FILE_WRITERS = (
    # A blob of another ref (git show REF:PATH > FILE), a contents API download, a curl or wget download.
    r"\bgit\s+(?:show|cat-file\s+(?:-p|blob))\s+[^\s>]+:[^\s>]*[^>]*?>\s*(\"[^\"]+\"|\S+)",
    r"\bgh\s+api\b[^>|]*?/contents/[^>|]*>\s*(\"[^\"]+\"|\S+)",
    r"\b(?:curl|wget)\b[^>|]*>\s*(\"[^\"]+\"|\S+)",
    r"\bcurl\b[^|;]*?\s(?:-o|--output)\s+(\"[^\"]+\"|\S+)",
    r"\bwget\b[^|;]*?\s(?:-O|--output-document)\s+(\"[^\"]+\"|\S+)",
)


def mutable_helper_script_lines(step):
    script = re.sub(r"\\\n\s*", " ", value(step, "run", 8) or "")
    return [line for line in script.splitlines() if line.strip() and not line.lstrip().startswith("#")]


def mutable_helper_step_env(step):
    match = re.search(r"^        env:[ \t]*\n((?:(?:          .*)?\n)*)", step + "\n", re.MULTILINE)
    return match[1] if match else ""


def mutable_helper_expand(line, assignments):
    for _ in range(3):
        line = re.sub(r"\$\{(\w+)\}|\$(\w+)", lambda found: assignments.get(found[1] or found[2], found[0]), line)
    return line


def mutable_helper_executed(line):
    """Yield every file the line runs as a script (interpreter operand or the command itself)."""
    for command in re.split(r"\$\(|\)|`|&&|\|\||;|\|", line):
        try:
            words = shlex.split(command)
        except ValueError:
            words = command.split()
        while words and (words[0] in ("env", "exec", "command", "!", "time", "nohup") or words[0].startswith("-")
                         or re.match(r"\w+=", words[0])):
            words.pop(0)
        if not words:
            continue
        if MUTABLE_HELPER_INTERPRETERS.match(words[0].rsplit("/", 1)[-1]):
            operands = words[1:]
            script = next((word for word in operands if not word.startswith("-")), None)
            if script is not None and not {"-c", "-m"} & set(operands[:operands.index(script)]):
                yield script
        else:
            yield words[0]


def mutable_helper_violations(workflow):
    """Return the ways a job runs code read from another ref where a secret or a write token is reachable.

    A script fetched from a mutable branch (git show REF:PATH, a contents API download, curl) and then
    executed runs as the job's user: it can read a signing key file, the credentials that a checkout
    persists, and anything else the job holds. Such a helper may only run in a job with no write
    permission, no environment and no secret, in a step whose own environment holds no token, and never
    in or after the step that writes RELEASE_SIGNING_KEY to a file.
    """
    problems = []
    for name, job in jobs(workflow).items():
        header = "\n".join(line for line in job.split("\n    steps:\n", 1)[0].splitlines()
                           if not line.lstrip().startswith("#"))
        job_steps = steps(job)
        fetched, executing, key_steps = set(), [], []
        for index, step in enumerate(job_steps):
            assignments, expanded = {}, []
            lines = mutable_helper_script_lines(step)
            for line in lines:
                assigned = SIMPLE_ASSIGNMENT.fullmatch(line.strip())
                if assigned:
                    assignments[assigned[1]] = mutable_helper_expand(
                        next(group for group in assigned.groups()[1:] if group is not None), assignments)
                expanded.append(mutable_helper_expand(line, assignments))
            for line in expanded:
                fetched.update(target.strip("\"'") for pattern in FETCHED_FILE_WRITERS
                               for target in (found[1] for found in re.finditer(pattern, line)))
            if any(path.strip("\"'") in fetched for line in expanded for path in mutable_helper_executed(line)):
                executing.append(index)
            if any(re.search(r"\$\{?RELEASE_SIGNING_KEY\b[^\n]*>(?!&)", line) for line in lines):
                key_steps.append(index)
        if not executing:
            continue
        if re.search(r"^      [\w-]+: write$", header, re.MULTILINE):
            problems.append(f"{name}: runs a fetched helper in a job with a write permission")
        if re.search(r"^    environment:", header, re.MULTILINE):
            problems.append(f"{name}: runs a fetched helper in a job with an environment")
        if SECRET_REFERENCE.search(header):
            problems.append(f"{name}: runs a fetched helper in a job whose header references a secret or token")
        for index in executing:
            step = job_steps[index]
            label = f"{name}: step {index + 1}"
            if SECRET_REFERENCE.search(mutable_helper_step_env(step)) or TOKEN_NAMES.search(
                    " ".join(mutable_helper_script_lines(step))):
                problems.append(f"{label} runs a fetched helper with a secret or token in reach")
            for key in key_steps:
                if index >= key:
                    problems.append(f"{label} runs a fetched helper in or after the step that writes RELEASE_SIGNING_KEY")
        # A checkout that persists its credentials leaves them in .git/config for the helper to read.
        # That matters when the credential can write: a job whose token may write (or whose permissions
        # are not declared at all) or a checkout with its own token. A read-only token is not a secret.
        declared = "permissions:" in header or re.search(r"^permissions:", workflow, re.MULTILINE)
        top = re.search(r"^permissions:(.*(?:\n  .*)*)", workflow.split("\njobs:\n", 1)[0], re.MULTILINE)
        may_write = (not declared or re.search(r"\bwrite\b|write-all", header if "permissions:" in header
                                              else (top[1] if top else "")) is not None)
        for index, step in enumerate(job_steps):
            if "uses: actions/checkout" not in step or value(step, "persist-credentials", 10) == "false":
                continue
            if may_write or value(step, "token", 10) is not None:
                problems.append(f"{name}: step {index + 1} checks out with persisted credentials "
                                "while the job runs a fetched helper")
    return problems


class MutableHelperIsolationTests(unittest.TestCase):
    CHECKOUT = ("      - name: Check out\n        uses: actions/checkout@0000000000000000000000000000000000000000\n"
                "        with:\n          persist-credentials: {persist}\n")
    HEADER = "jobs:\n  {job}:\n    runs-on: ubuntu-24.04\n{extra}    steps:\n"
    FETCH = '          helper="${{RUNNER_TEMP}}/helper.py"\n          {fetch} > "$helper"\n'
    RUN = '          python3 -I -B "$helper" decide\n'
    KEY = '          printf \'%s\\n\' "$RELEASE_SIGNING_KEY" > "$key"\n'

    def workflow(self, *job_steps, job="cut", extra=""):
        return "name: Fixture\non: push\n\n" + self.HEADER.format(job=job, extra=extra) + "".join(job_steps)

    def step(self, name, script, env=""):
        return (f"      - name: {name}\n        shell: bash\n" + (f"        env:\n{env}" if env else "")
                + "        run: |\n          set -euo pipefail\n" + script)

    def test_release_cut_runs_no_fetched_helper_beside_a_secret_or_a_write_token(self):
        workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        self.assertEqual(mutable_helper_violations(workflow), [])

    def test_release_cut_helper_is_still_fetched_and_run_so_the_isolation_check_is_not_vacuous(self):
        workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        self.assertIn("/contents/tools/release/release_cut.py", workflow)
        helper_job = [name for name, job in jobs(workflow).items() if '"$helper" resume-build' in job]
        self.assertEqual(helper_job, ["resume"])
        # Removing the isolation (the pre-fix layout: the same helper in the signing job) is reported.
        signing = jobs(workflow)["cut"]
        self.assertNotIn("python3", signing)
        merged = workflow.replace(
            "        run: |\n          set -euo pipefail\n          if test -z \"$RELEASE_SIGNING_KEY\"",
            "        run: |\n          set -euo pipefail\n          helper=\"${RUNNER_TEMP}/h.py\"\n"
            "          gh api \"repos/o/r/contents/h.py?ref=devel\" > \"$helper\"\n"
            "          python3 -I -B \"$helper\"\n          if test -z \"$RELEASE_SIGNING_KEY\"", 1)
        self.assertNotEqual(merged, workflow)
        self.assertTrue(mutable_helper_violations(merged))

    def test_no_workflow_runs_a_fetched_helper_beside_a_secret_or_a_write_token(self):
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            with self.subTest(workflow=path.name):
                self.assertEqual(mutable_helper_violations(path.read_text(encoding="utf-8")), [])

    def test_the_detector_rejects_a_helper_that_shares_the_signing_step(self):
        # The shape release-cut.yml had: one step wrote the signing key and then ran the helper.
        helper = self.FETCH.format(fetch="git show refs/remotes/origin/devel:tools/release/release_cut.py")
        workflow = self.workflow(
            self.CHECKOUT.format(persist="true"),
            self.step("Sign", self.KEY + helper + self.RUN,
                      env="          RELEASE_SIGNING_KEY: ${{ secrets.RELEASE_SIGNING_KEY }}\n"
                          "          GH_TOKEN: ${{ github.token }}\n"),
            extra="    environment: release-cut\n    permissions:\n      contents: write\n")
        problems = mutable_helper_violations(workflow)
        for expected in ("runs a fetched helper in or after the step that writes RELEASE_SIGNING_KEY",
                         "checks out with persisted credentials", "with a secret or token in reach",
                         "job with a write permission", "job with an environment"):
            self.assertTrue(any(expected in problem for problem in problems), (expected, problems))

    def test_the_detector_rejects_a_helper_run_after_the_key_step_or_beside_persisted_credentials(self):
        fetch = self.FETCH.format(fetch='gh api -H "Accept: raw" "repos/o/r/contents/tool.py?ref=devel"')
        later = self.workflow(self.CHECKOUT.format(persist="false"),
                              self.step("Key", self.KEY), self.step("Helper", fetch + self.RUN))
        self.assertEqual(len(mutable_helper_violations(later)), 1, mutable_helper_violations(later))
        self.assertIn("in or after the step that writes RELEASE_SIGNING_KEY", mutable_helper_violations(later)[0])
        for checkout in (self.CHECKOUT.format(persist="true"),
                         "      - name: Check out\n        uses: actions/checkout@0000000000000000000000000000000000000000\n"):
            with self.subTest(checkout=checkout):
                persisted = self.workflow(checkout, self.step("Helper", fetch + self.RUN))
                self.assertEqual(len(mutable_helper_violations(persisted)), 1, persisted)
                self.assertIn("persisted credentials", mutable_helper_violations(persisted)[0])

    def test_the_detector_sees_every_way_of_fetching_and_running_a_helper(self):
        for fetch in ("git show refs/remotes/origin/devel:tool.py", 'git show "origin/devel:tool.py"',
                      'gh api "repos/o/r/contents/tool.py?ref=devel"', "curl -fsSL https://example.invalid/tool.py",
                      "wget -qO- https://example.invalid/tool.py"):
            for run in ('python3 "$helper"', 'env -i PATH="$PATH" python3 -I -B "$helper" decide', 'bash "$helper"',
                        'source "$helper"', '"$helper" decide', 'x=$(python3 "$helper" decide)'):
                with self.subTest(fetch=fetch, run=run):
                    workflow = self.workflow(self.step(
                        "Helper", self.FETCH.format(fetch=fetch) + f"          {run}\n",
                        env="          GH_TOKEN: ${{ github.token }}\n"))
                    self.assertEqual(len(mutable_helper_violations(workflow)), 1, mutable_helper_violations(workflow))

    def test_the_detector_accepts_data_use_and_an_isolated_helper_job(self):
        # Fetched files that are only read as data, and a checked-out trusted script, are not helpers.
        data = self.workflow(
            self.CHECKOUT.format(persist="true"),
            self.step("Data", self.KEY + '          git show refs/remotes/origin/main:VERSION > "$RUNNER_TEMP/v.txt"\n'
                      '          python3 -I -B tools/release/release_cut.py draft --file "$RUNNER_TEMP/v.txt"\n'
                      '          python3 -I -B tools/release/release_cut.py candidate "$RUNNER_TEMP/v.txt"\n'))
        self.assertEqual(mutable_helper_violations(data), [])
        # A helper in a job of its own: read-only token for the download step, none for the helper step.
        isolated = (self.workflow(
            self.step("Fetch", self.FETCH.format(fetch='gh api "repos/o/r/contents/tool.py?ref=devel"'),
                      env="          GH_TOKEN: ${{ github.token }}\n"),
            self.step("Run", '          helper="${RUNNER_TEMP}/helper.py"\n          env -i PATH="$PATH" python3 -I -B "$helper"\n'),
            job="resume", extra="    permissions:\n      contents: read\n")
            + "  sign:\n    runs-on: ubuntu-24.04\n    environment: release\n    permissions:\n      contents: write\n"
            "    steps:\n"
            + self.CHECKOUT.format(persist="true") + self.step("Sign", self.KEY,
                                                               env="          RELEASE_SIGNING_KEY: ${{ secrets.K }}\n"))
        self.assertEqual(mutable_helper_violations(isolated), [])


class PolicyRouteCase(NamedTuple):
    parameters: tuple[str, ...]
    accepted: bool
    command: tuple[str, ...]
    cwd: str
    environment: tuple[tuple[str, str], ...]


def policy_run_route_case(case):
    return subprocess.run(case.command, cwd=case.cwd, env=dict(case.environment),
                          capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)


def policy_route_results(cases, workers):
    """Keep at most two submitted cases; report outcomes in original roster order."""
    if type(workers) is not int or workers not in (1, 2):
        raise ValueError("route case workers must be 1 or 2")
    if workers == 1:
        for case in cases:
            future = Future()
            try:
                future.set_result(policy_run_route_case(case))
            except Exception as error:
                future.set_exception(error)
            yield case, future
        return
    # The window bounds descriptors, futures and owned subprocesses to two.
    # Closing the iterator drains the executor before its temporary files go away.
    iterator = iter(cases)
    with ThreadPoolExecutor(max_workers=workers) as executor:
        pending = deque((case, executor.submit(policy_run_route_case, case))
                        for case in islice(iterator, workers))
        while pending:
            case, future = pending.popleft()
            wait((future,))
            yield case, future
            for following in islice(iterator, 1):
                pending.append((following, executor.submit(policy_run_route_case, following)))


class WorkflowNativeSmokePolicyTests(unittest.TestCase):
    def test_native_smoke_is_reusable_attested_and_pinned(self):
        workflow = (ROOT / ".github/workflows/native-smoke.yml").read_text(encoding="utf-8")
        triggers = re.findall(r"^  ([a-z_]+):", workflow.split("\non:\n")[1].split("\npermissions:")[0], re.MULTILINE)
        self.assertEqual(triggers, ["workflow_call", "workflow_dispatch"])
        self.assertNotIn("secrets:", workflow)
        self.assertNotIn("pull_request", workflow)
        self.assertEqual(workflow.split("\npermissions:\n", 1)[1].split("\nconcurrency:", 1)[0].strip(),
                         "contents: read")
        self.assertEqual(workflow.count("permissions:"), 2)
        self.assertEqual(value(workflow, "cancel-in-progress", 2), "false")
        self.assertEqual(set(jobs(workflow)), {"smoke"})
        job = jobs(workflow)["smoke"]
        self.assertEqual(value(job, "runs-on", 4), "[self-hosted, windows, x64, lum-windows]")
        self.assertEqual(value(job, "timeout-minutes", 4), "90")
        self.assertIn("github.ref == 'refs/heads/main'", value(job, "if", 4))
        self.assertIn("value: ${{ jobs.smoke.outputs.result }}", workflow)
        items = steps(job)
        used = [item for item in items if value(item, "uses", 8)]
        stage, = [item for item in used if value(item, "uses", 8) == "./tools/ci/sources"]
        used.remove(stage)
        self.assertEqual(len(used), 4)
        self.assertEqual(job_permissions(job), PRODUCER_PERMISSIONS)
        for item in used:
            self.assertRegex(value(item, "uses", 8), r"^[a-zA-Z0-9_/-]+@[0-9a-f]{40} # v[0-9.]+$")
        checkout = next(item for item in used if "actions/checkout@" in item)
        self.assertEqual(value(checkout, "persist-credentials", 10), "false")
        self.assertEqual(value(checkout, "ref", 10), "${{ inputs.commit }}")
        # Every trigger, including manual dispatch, proves the commit is on trusted main before checkout.
        guard = next(item for item in items if "name: Validate requested commit" in item)
        self.assertLess(items.index(guard), items.index(checkout))
        self.assertLess(items.index(checkout), items.index(stage))
        self.assertIsNone(value(guard, "if", 8))
        guard_run = value(guard, "run", 8)
        self.assertIn("/compare/$($env:REQUESTED_COMMIT)...main", guard_run)
        self.assertIn("$comparison.status -notin @('ahead', 'identical') -or $comparison.behind_by -ne 0", guard_run)
        self.assertIn("throw", guard_run.split("$comparison.behind_by -ne 0", 1)[1])
        build = next(item for item in items if value(item, "id", 8) == "build")
        for command in ("vswhere.exe", "Enter-VsDevShell", "rmlui_source.py init --root build/release",
                        "cmake --preset release", "-DBUILD_TESTING=OFF",
                        "cmake --build --preset release --target luminumbra_client_qa_app --parallel 4"):
            self.assertIn(command, value(build, "run", 8))
        producer = next(item for item in items if "native_smoke.py run" in (value(item, "run", 8) or ""))
        validator = next(item for item in items if "native_smoke.py validate" in (value(item, "run", 8) or ""))
        shipping_factory = (ROOT / "src/luminumbra_client/core/ScenarioRunnerFactoryShipping.cpp").read_text(encoding="utf-8")
        qa_factory = (ROOT / "src/luminumbra_client/core/ScenarioRunnerFactoryQa.cpp").read_text(encoding="utf-8")
        self.assertIn("return nullptr;", shipping_factory)
        self.assertIn("return &CreateScenarioRunner;", qa_factory)
        self.assertLess(items.index(producer), items.index(validator))
        self.assertIn("steps.build.outcome == 'success'", value(producer, "if", 8))
        self.assertIn("always()", value(validator, "if", 8))
        for option in ("--client build/release/bin/luminumbra_client_qa_app.exe", "--version", "--commit", "--out smoke-out"):
            self.assertIn(option, value(producer, "run", 8))
        for option in ("smoke-out/smoke.json", "--version", "--commit"):
            self.assertIn(option, value(validator, "run", 8))
        upload = next(item for item in used if "actions/upload-artifact@" in item)
        self.assertEqual(value(upload, "if", 8), "always()")
        self.assertEqual(value(upload, "name", 10), "windows-smoke-record")
        self.assertEqual(value(upload, "overwrite", 10), "true")
        self.assertIn("smoke-out/smoke.json", value(upload, "path", 10))
        self.assertIn("smoke-out/**/*.log", value(upload, "path", 10))

    def test_release_records_calls_native_smoke_for_qualified_commit(self):
        path = ROOT / ".github/workflows/release-records.yml"
        job = jobs(path.read_text(encoding="utf-8"))["native-smoke"]
        self.assertEqual(value(job, "uses", 4), "./.github/workflows/native-smoke.yml")
        self.assertEqual(value(job, "needs", 4), "plan")
        self.assertIn("needs.plan.outputs.proceed == 'true'", value(job, "if", 4))
        self.assertEqual(value(job, "commit", 6), "${{ needs.plan.outputs.commit }}")
        self.assertEqual(value(job, "version", 6), "${{ needs.plan.outputs.version }}")
        self.assertNotIn("secrets:", job)


BINARY_IDENTITY_COMMANDS = {
    "binary-linux": ('python3 -I -B tools/release/check_binary_identity.py --root build/stage',
                     '--version "${GITHUB_REF_NAME#v}"', '--commit "$GITHUB_SHA"'),
    "binary-windows": ('python -I -B tools/release/check_binary_identity.py --root build/stage',
                       "--version $env:GITHUB_REF_NAME.TrimStart('v')", "--commit $env:GITHUB_SHA"),
}


def binary_identity_violations(workflow):
    """Every binary package job must prove the staged client and server identity first."""
    found = []
    blocks = jobs(workflow)
    for job_id, needles in BINARY_IDENTITY_COMMANDS.items():
        job = blocks.get(job_id)
        if job is None:
            found.append(f"{job_id}: job is missing")
            continue
        parts = re.split(r"(?=^      - )", job, flags=re.MULTILINE)[1:]

        def position(text):
            return next((i for i, step in enumerate(parts) if text in step), None)

        install = position("cmake --install build/package --prefix build/stage")
        check = position("check_binary_identity.py")
        attest = position("actions/attest-build-provenance")
        upload = position("actions/upload-artifact")
        if None in (install, check, attest, upload):
            found.append(f"{job_id}: install, identity, attest and upload steps are all required")
            continue
        if not install < check < attest < upload:
            found.append(f"{job_id}: identity check must follow the install and precede attestation and upload")
        for needle in needles:
            if needle not in parts[check]:
                found.append(f"{job_id}: identity step lacks {needle}")
        if "continue-on-error" in parts[check] or "|| true" in parts[check]:
            found.append(f"{job_id}: identity step must fail closed")
    publish = blocks.get("publish-binaries", "")
    if "needs: [source, binary-linux, binary-windows]" not in publish:
        found.append("publish-binaries must need the source and both binary jobs")
    return found


class WorkflowReleaseBinaryIdentityPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")

    def test_release_workflow_checks_both_staged_binaries(self):
        self.assertEqual(binary_identity_violations(self.workflow), [])

    def test_a_missing_misordered_or_tolerated_identity_check_is_found(self):
        step = re.search(r"^      - name: Verify staged binary identity\n(?:        .*\n|\n)+", self.workflow, re.MULTILINE)
        self.assertIsNotNone(step)
        without = self.workflow.replace(step[0], "", 1)
        self.assertTrue(any(line.startswith("binary-linux") for line in binary_identity_violations(without)))
        without_both = without.replace(re.search(
            r"^      - name: Verify staged binary identity\n(?:        .*\n|\n)+", without, re.MULTILINE)[0], "", 1)
        self.assertEqual(sum("are all required" in line for line in binary_identity_violations(without_both)), 2)
        tolerated = self.workflow.replace("python3 -I -B tools/release/check_binary_identity.py",
                                          "python3 -I -B tools/release/check_binary_identity.py || true", 1)
        self.assertTrue(any("fail closed" in line for line in binary_identity_violations(tolerated)))
        wrong_commit = self.workflow.replace('--commit "$GITHUB_SHA"', '--commit "$GITHUB_REF_NAME"', 1)
        self.assertTrue(any("--commit" in line for line in binary_identity_violations(wrong_commit)))
        detached = self.workflow.replace("needs: [source, binary-linux, binary-windows]", "needs: [source]", 1)
        self.assertTrue(any("publish-binaries" in line for line in binary_identity_violations(detached)))

    def test_binary_identity_script_is_registered_with_the_python_roster(self):
        roster = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        for path in ("tools/release/check_binary_identity.py", "tools/release/test_check_binary_identity.py"):
            self.assertIn(f'"{path}"', roster)
            self.assertTrue((ROOT / path).is_file())


WINDOWS_PYTHON_BASH_SHELLS = ("bash", "msys2 {0}")
PYTHON_PATH_OUTPUT = re.compile(r"\$\{\{\s*steps\.([\w-]+)\.outputs\.python-path\s*\}\}")
SELECTED_PYTHON_VARIABLE = "CI_PYTHON_EXECUTABLE"
# Bash assignment that converts the selected native path once, quoted at both levels.
NORMALIZED_PYTHON = re.compile(r'(\w+)="\$\(cygpath -u "\$(?:\{CI_PYTHON_EXECUTABLE\}|CI_PYTHON_EXECUTABLE)"\)"')
NORMALIZED_PYTHON_COMMAND = re.compile(r'"\$\(cygpath -u "\$(?:\{CI_PYTHON_EXECUTABLE\}|CI_PYTHON_EXECUTABLE)"\)"(?:\s|$)')
SHELL_WORD = re.compile(r"""(?:[^\s"';&|]+|"(?:\\.|[^"\\])*"|'[^']*')+|[;&|]+""")
CMAKE_PYTHON_BINDINGS = {
    "bash": ('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', '"-DPython3_EXECUTABLE=${CI_PYTHON_EXECUTABLE}"'),
    "pwsh": ('"-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE"',),
}


def selected_python_logical_lines(script, *, powershell=False):
    continuation = r"(?:`|\\)" if powershell else r"\\"
    script = re.sub(continuation + r"[ \t]*\n\s*", " ", script)
    return [line.strip() for line in script.splitlines()
            if line.strip() and not line.lstrip().startswith("#")]


def unquoted_bash_expansions(line, name):
    """Return offsets of $name or ${name} that Bash would word-split (outside double quotes)."""
    found = []
    quoted = [False]  # one double-quote state per nested command substitution
    single = False
    index = 0
    while index < len(line):
        char = line[index]
        if single:
            single = char != "'"
        elif char == "\\":
            index += 1
        elif char == "'" and not quoted[-1]:
            single = True
        elif char == '"':
            quoted[-1] = not quoted[-1]
        elif line.startswith("$(", index):
            quoted.append(False)
            index += 1
        elif char == ")" and len(quoted) > 1:
            quoted.pop()
        elif char == "$" and not quoted[-1] and re.match(r"\$(?:\{%s\}|%s\b)" % (name, name), line[index:]):
            found.append(index)
        index += 1
    return found


def selected_python_commands(line):
    """Keep quotes and separate simple commands so a binding cannot cover a neighbour."""
    words = []
    for word in SHELL_WORD.findall(line):
        if word.startswith("#"):
            break
        if word[0] in ";&|":
            if words:
                yield words
                words = []
        elif words or not (word in ("if", "then", "else", "!", "exec", "command", "env")
                           or re.match(r"[a-zA-Z_]\w*=", word)):
            words.append(word)
    if words:
        yield words


def cmake_configures(line):
    for command in selected_python_commands(line):
        executable = command[0].strip("'\"").replace("\\", "/").rsplit("/", 1)[-1]
        if executable not in ("cmake", "cmake.exe"):
            continue
        args = [word.strip("'\"") for word in command[1:]]
        if any(arg in ("--build", "--install", "--open", "--workflow", "-E", "-P") for arg in args):
            continue
        if any(arg.startswith(("-S", "-B", "--preset=")) or arg == "--preset" for arg in args):
            yield command


def selected_python_command_variables(line):
    """Yield (name, quoted) for each simple command whose first word is a variable expansion."""
    for command in selected_python_commands(line):
        match = re.fullmatch(r'("?)\$\{?(\w+)\}?("?)', command[0])
        if match:
            yield match[2], bool(match[1]) and bool(match[3])


def selected_python_steps(job):
    """Align the first key with the others, including when a step starts with run or id."""
    return ["        " + block for block in re.split(r"^      - ", job, flags=re.MULTILINE)[1:]]


def selected_python_selectors(blocks):
    """Map each setup-python step id to the earliest step index and whether its version is an exact pin."""
    selectors = {}
    for index, step in enumerate(blocks):
        step_id = value(step, "id", 8)
        if step_id and "uses: actions/setup-python@" in step:
            version = (value(step, "python-version", 10) or "").strip("'\"")
            pinned = bool(re.fullmatch(r"\d+\.\d+\.\d+", version)) and value(step, "check-latest", 10) == "false"
            selectors[step_id] = (index, pinned)
    return selectors


def selected_python_consumers(workflow):
    """Yield (job, step name, shell) for every step that reads the selected interpreter path."""
    for job_id, job in jobs(workflow).items():
        for step in selected_python_steps(job):
            if PYTHON_PATH_OUTPUT.search(step):
                yield job_id, value(step, "name", 8) or step.splitlines()[0].split(": ", 1)[-1], value(step, "shell", 8)


def windows_python_boundary_violations(workflow):
    """Return every place the selected interpreter crosses a shell boundary unsafely.

    A path from actions/setup-python is native (C:\\...). CMake takes it as is, quoted. Bash
    and MSYS2 steps must first convert it once with cygpath -u into a quoted variable that is
    then invoked quoted, and every CMake configure beside it must keep the quoted binding.
    """
    found = []
    for job_id, job in jobs(workflow).items():
        blocks = selected_python_steps(job)
        selectors = selected_python_selectors(blocks)
        for step_id, (_, pinned) in selectors.items():
            if not pinned and any(f"steps.{step_id}.outputs.python-path" in step for step in blocks):
                found.append(f"{job_id}: setup-python step {step_id} is not pinned to an exact version")
        job_selects = bool(selectors) or any(PYTHON_PATH_OUTPUT.search(step) for step in blocks)
        for index, step in enumerate(blocks):
            where = f"{job_id}: {value(step, 'name', 8) or index}"
            shell = value(step, "shell", 8)
            run = next(workflow_run_scripts(step), "")
            for step_id in PYTHON_PATH_OUTPUT.findall(step):
                if step_id not in selectors or selectors[step_id][0] >= index:
                    found.append(f"{where}: python-path is not from an earlier setup-python step ({step_id})")
            binding = value(step, SELECTED_PYTHON_VARIABLE, 10)
            if SELECTED_PYTHON_VARIABLE in run:
                match = PYTHON_PATH_OUTPUT.fullmatch((binding or "").strip())
                if match is None or match[1] not in selectors or selectors[match[1]][0] >= index:
                    found.append(f"{where}: {SELECTED_PYTHON_VARIABLE} is not bound to the selected interpreter")
            powershell = shell in ("pwsh", "powershell")
            if job_selects:
                forms = ((*CMAKE_PYTHON_BINDINGS["bash"], *CMAKE_PYTHON_BINDINGS["pwsh"]) if shell is None
                         else CMAKE_PYTHON_BINDINGS["pwsh" if powershell else "bash"])
                if powershell and re.search(rf"(?m)^\s*\$pythonExecutable = \$env:{SELECTED_PYTHON_VARIABLE}\s*$", run):
                    forms += ('"-DPython3_EXECUTABLE=$pythonExecutable"',)
                for line in selected_python_logical_lines(run, powershell=powershell):
                    for command in cmake_configures(line):
                        if not any(form in command for form in forms):
                            found.append(f"{where}: CMake configure does not keep the quoted Python3_EXECUTABLE binding")
            if shell not in WINDOWS_PYTHON_BASH_SHELLS:
                continue
            if PYTHON_PATH_OUTPUT.search(run):
                found.append(f"{where}: python-path is expanded into the Bash script, not passed through env")
            # MSYS2 also runs its own packaged Python (including the NumPy/Pillow
            # preflight). Its Windows interpreter consumers bind the selected path.
            selected = job_selects and (shell == "bash" or binding is not None or PYTHON_PATH_OUTPUT.search(step))
            normalized = set()
            for line in selected_python_logical_lines(run):
                assigned = NORMALIZED_PYTHON.fullmatch(line)
                if assigned and assigned[1] != SELECTED_PYTHON_VARIABLE:
                    normalized.add(assigned[1])
                    continue
                if re.match(rf"(?:export\s+)?{SELECTED_PYTHON_VARIABLE}=", line):
                    found.append(f"{where}: rebinds {SELECTED_PYTHON_VARIABLE}, which CMake must keep as the native path")
                elif re.search(r"cygpath\b", line) and re.search(r"(?i)python", line):
                    found.append(f"{where}: interpreter conversion must be NAME=\"$(cygpath -u \"$CI_PYTHON_EXECUTABLE\")\"")
                if unquoted_bash_expansions(line, SELECTED_PYTHON_VARIABLE):
                    found.append(f"{where}: unquoted {SELECTED_PYTHON_VARIABLE}")
                for name in normalized:
                    if unquoted_bash_expansions(line, name):
                        found.append(f"{where}: unquoted interpreter variable {name}")
                if selected:
                    for command in selected_python_commands(line):
                        if command[0].strip("'\"") in ("python", "python3"):
                            found.append(f"{where}: invoke the normalized selected interpreter instead of {command[0]}")
                if NORMALIZED_PYTHON_COMMAND.match(line):
                    continue
                for name, quoted in selected_python_command_variables(line):
                    if not re.search(r"(?i)python", name):
                        continue
                    if name == SELECTED_PYTHON_VARIABLE:
                        found.append(f"{where}: invokes the native interpreter path without normalization")
                    elif name not in normalized:
                        found.append(f"{where}: invokes {name}, which is not the normalized selected interpreter")
                    elif not quoted:
                        found.append(f"{where}: unquoted interpreter variable {name}")
    return found



def headroom_policy_violations(workflow):
    errors = []
    for profile, producer, shell_name, capture in (
            ("msvc", "native", "pwsh", "Tee-Object -FilePath"),
            ("ucrt64", "tests", "msys2 {0}", "tee")):
        lane = steps(jobs(workflow)["windows-" + profile])
        source_index = next(index for index, step in enumerate(lane) if value(step, "id", 8) == producer)
        checks = [step for step in lane if "tools/ci/ctest_headroom.py" in step]
        if len(checks) != 1:
            errors.append(profile + ": one headroom check required")
            continue
        check = checks[0]
        condition = value(check, "if", 8) or ""
        expected_condition = ("${{ always() && needs.changes.outputs.needs_cpp != 'false' && (steps."
                              + producer + ".outcome == 'success' || steps." + producer + ".outcome == 'failure') }}")
        if condition != expected_condition:
            errors.append(profile + ": check must run after CTest failure on the native route")
        if lane.index(check) != source_index + 1 or value(check, "shell", 8) != shell_name:
            errors.append(profile + ": check must immediately follow CTest in the lane shell")
        run = value(check, "run", 8)
        for argument in ("-I -B tools/ci/ctest_headroom.py", "--profile " + profile,
                         "--inventory build/release/ctest.inventory.json", "--log build/release/ctest-output.log",
                         "--timings-json build/release/ctest-timings.json"):
            if argument not in run:
                errors.append(profile + ": missing " + argument)
        uploads = [step for step in lane if step.startswith("      - name: Upload CTest timings\n")]
        if len(uploads) != 1:
            errors.append(profile + ": one timings upload required")
        else:
            upload = uploads[0]
            if lane.index(upload) <= lane.index(check) or value(upload, "if", 8) != "always()":
                errors.append(profile + ": timings upload must always run after the check")
            expected_name = ("windows-" + profile + "-ctest-timings-${{ needs.changes.outputs.head_sha }}-"
                             "${{ github.run_id }}-shard-${{ matrix.shard }}-attempt-${{ github.run_attempt }}")
            if (value(upload, "uses", 8) != "actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9 # v7.0.2"
                    or value(upload, "name", 10) != expected_name
                    or value(upload, "path", 10) != "build/release/ctest-timings.json"
                    or value(upload, "if-no-files-found", 10) != "warn"
                    or value(upload, "retention-days", 10) != "14"):
                errors.append(profile + ": timings artifact must retain the per-lane, per-shard report")
        producer_run = value(lane[source_index], "run", 8)
        expected = ("tools/ci/ctest_shards.py run --profile " + profile +
                    " --directory build/release | " + capture + " build/release/ctest-output.log")
        guard = ("if ($LASTEXITCODE -ne 0) { throw 'CTest execution failed' }" if profile == "msvc"
                 else "set -o pipefail")
        if expected not in producer_run or guard not in producer_run:
            errors.append(profile + ": retain CTest output and its failing exit status")
    return errors


class WorkflowCTestHeadroomPolicyTests(unittest.TestCase):
    def test_timings_artifacts_remain_available_after_each_lane_refuses(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        self.assertEqual(headroom_policy_violations(workflow), [])
        for profile in ("msvc", "ucrt64"):
            lane = steps(jobs(workflow)["windows-" + profile])
            check = next(step for step in lane if "tools/ci/ctest_headroom.py" in step)
            upload = next(step for step in lane if step.startswith("      - name: Upload CTest timings\n"))
            mutations = [(check, check.replace("--timings-json build/release/ctest-timings.json", "")),
                         (upload, ""), (upload, upload.replace("always()", "success()")),
                         (upload, upload.replace("${{ matrix.shard }}", "1")),
                         (upload, upload.replace("${{ github.run_attempt }}", "1")),
                         (upload, upload.replace("windows-" + profile, "windows-other")),
                         (upload, upload.replace("build/release/ctest-timings.json", "other.json")),
                         (upload, upload.replace("if-no-files-found: warn", "if-no-files-found: error")),
                         (upload, upload.replace("retention-days: 14", "retention-days: 1"))]
            for before, after in mutations:
                with self.subTest(profile=profile, mutation=after):
                    mutated = workflow.replace(before, after, 1)
                    self.assertNotEqual(mutated, workflow)
                    self.assertTrue(headroom_policy_violations(mutated))

    def test_ucrt_capture_retains_results_and_failure_status(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        producer = next(step for step in steps(jobs(workflow)["windows-ucrt64"])
                        if value(step, "id", 8) == "tests")
        run = value(producer, "run", 8)
        pipeline = next(line.strip() for line in run.splitlines() if "ctest_shards.py run" in line)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "build/release").mkdir(parents=True)
            for status in (0, 7):
                with self.subTest(status=status):
                    script = ('python() { printf "%s\\n" "Test #1: fixture ... Passed 1 sec"; return '
                              + str(status) + '; }\nset -o pipefail\n' + pipeline)
                    result = run_bash_script(script, cwd=root, capture_output=True, text=True, encoding="utf-8", check=False)
                    self.assertEqual(result.returncode, status, result.stdout + result.stderr)
                    self.assertEqual((root / "build/release/ctest-output.log").read_text(encoding="utf-8"),
                                     "Test #1: fixture ... Passed 1 sec\n")

    def test_both_windows_lanes_check_headroom_after_success_and_failure(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        self.assertEqual(headroom_policy_violations(workflow), [])
        mutations = (
            ("always() && needs.changes.outputs.needs_cpp != 'false' && (steps.native.outcome", "success() && needs.changes.outputs.needs_cpp != 'false' && (steps.native.outcome"),
            ("steps.tests.outcome == 'failure'", "steps.tests.outcome == 'success'"),
            ("--profile msvc --inventory", "--profile ucrt64 --inventory"),
            ("--profile ucrt64 --inventory", "--profile msvc --inventory"),
            (" | Tee-Object -FilePath build/release/ctest-output.log", ""),
            (" | tee build/release/ctest-output.log", ""),
            ("set -o pipefail", "set +o pipefail"),
            ("if ($LASTEXITCODE -ne 0) { throw 'CTest execution failed' }", ""),
            ("steps.native.outcome == 'success' ||", "steps.native.outcome == 'success' &&"),
            ("--log build/release/ctest-output.log", "--log different.log"),
        )
        for before, after in mutations:
            with self.subTest(before=before):
                mutated = workflow.replace(before, after, 1)
                self.assertNotEqual(mutated, workflow)
                self.assertTrue(headroom_policy_violations(mutated))
        for profile in ("msvc", "ucrt64"):
            lane = jobs(workflow)["windows-" + profile]
            check = next(step for step in steps(lane) if "tools/ci/ctest_headroom.py" in step)
            self.assertTrue(headroom_policy_violations(workflow.replace(check, "", 1)))
        self.assertIn('"tools/ci/test_ctest_headroom.py"', (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8"))
        self.assertIn('NAME CTestHeadroomContract', (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8"))

class WorkflowWindowsPythonBoundaryPolicyTests(unittest.TestCase):
    @staticmethod
    def read_workflows(root):
        return {path.name: path.read_text(encoding="utf-8") for path in workflow_files(root)}

    @classmethod
    def setUpClass(cls):
        cls.workflows = cls.read_workflows(ROOT)
        cls.windows = cls.workflows["windows-build.yml"]

    def violations(self, workflow):
        return windows_python_boundary_violations(workflow)

    def test_every_workflow_keeps_the_selected_interpreter_across_shell_boundaries(self):
        for name, workflow in self.workflows.items():
            with self.subTest(workflow=name):
                self.assertEqual(self.violations(workflow), [])

    def test_boundary_sweep_reads_both_workflow_extensions(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            workflows = root / ".github/workflows"
            workflows.mkdir(parents=True)
            for name in ("a.yml", "b.yaml", "c.yml.bak"):
                (workflows / name).write_text(name, encoding="utf-8")
            self.assertEqual(self.read_workflows(root), {"a.yml": "a.yml", "b.yaml": "b.yaml"})

    def test_configure_binding_is_checked_per_command_in_any_option_order(self):
        binding = '"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"'
        original = 'cmake -S tools/ci/contracts -B build/local-check-contracts -G Ninja ' + binding
        self.assertIn(original, self.windows)
        for command in ("cmake -B out -S .", "cmake -G Ninja -S .", "cmake -B out", "cmake -Bout",
                        "cmake --fresh --preset release"):
            with self.subTest(command=command):
                mutated = self.windows.replace(original, command)
                self.assertTrue(any("CMake configure" in error for error in self.violations(mutated)))
                self.assertEqual(self.violations(self.windows.replace(original, command + " " + binding)), [])
        chained = self.windows.replace(original, original + " && cmake -B other")
        self.assertTrue(any("CMake configure" in error for error in self.violations(chained)))
        for command in ("cmake --build --preset release", "cmake -E echo -B", 'echo "cmake -B out"'):
            self.assertEqual(self.violations(self.windows.replace(original, command)), [])

    def test_bash_consumers_cannot_bypass_selected_python_via_path(self):
        for shell, tool in (("bash", "check_ctest_junit"), ("msys2 {0}", "rmlui_source")):
            invocation = f'"$CI_PYTHON_BASH" -I -B tools/ci/{tool}.py'
            self.assertIn(invocation, self.windows)
            for command in ("python", "python3", "true && command python", "env FLAG=1 python3"):
                with self.subTest(shell=shell, command=command):
                    mutated = self.windows.replace(invocation, invocation.replace('"$CI_PYTHON_BASH"', command))
                    self.assertTrue(any("normalized selected interpreter" in error for error in self.violations(mutated)))
        marker = "      - name: Run registered local-check deadlines"
        for command, rejected in (("python3 probe.py", True), ("'python probe.py'", True), ("echo python", False),
                                  ("printf 'test && python3 probe.py'", False)):
            with self.subTest(new_step=command):
                step = f"      - name: New consumer\n        shell: bash\n        run: {command}\n"
                mutated = self.windows.replace(marker, step + marker)
                self.assertNotEqual(mutated, self.windows)
                self.assertEqual(bool(self.violations(mutated)), rejected)

    def test_removing_the_last_path_binding_does_not_disable_the_boundary(self):
        selector = next(step for step in steps(jobs(self.windows)["windows-msvc"])
                        if "uses: actions/setup-python@" in step)
        workflow = "name: Check\njobs:\n  check:\n    runs-on: windows-latest\n    steps:\n" + selector
        for run in ("python3 probe.py", "cmake -B out", "cmake -G Ninja -S ."):
            with self.subTest(run=run):
                consumer = f"      - name: Check\n        shell: bash\n        run: {run}\n"
                self.assertTrue(self.violations(workflow + consumer))
            with self.subTest(unnamed=run):
                steps_text = "      - run: echo ready\n        shell: bash\n" + f"      - run: {run}\n        shell: bash\n"
                self.assertTrue(self.violations(workflow + steps_text))

    def test_the_sweep_is_not_vacuous(self):
        consumers = {name: list(selected_python_consumers(workflow)) for name, workflow in self.workflows.items()}
        bash = [(name, step) for name, items in consumers.items() for _, step, shell in items
                if shell in WINDOWS_PYTHON_BASH_SHELLS]
        self.assertEqual(sorted(step for _, step in bash), sorted([
            "Run registered local-check deadlines", "Prepare fresh RmlUi build root", "Configure",
            "Expose selected Python to Bash", "Expose selected Python to Bash",
            "Check CTest timeout headroom", "Capture windows-ucrt64 determinism"]))
        self.assertEqual({name for name, _ in bash}, {"windows-build.yml"})
        configures = sum(1 for workflow in self.workflows.values() for job in jobs(workflow).values()
                         if PYTHON_PATH_OUTPUT.search(job)
                         for step in steps(job)
                         for line in selected_python_logical_lines(value(step, "run", 8) or "", powershell=True)
                         for command in cmake_configures(line))
        self.assertGreaterEqual(configures, 7)

    def test_a_missing_or_wrong_normalization_is_found(self):
        normalize = '          CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n'
        invoke = '"$CI_PYTHON_BASH" -I -B tools/ci/check_ctest_junit.py'
        cases = {
            "missing normalization": (self.windows.replace(normalize, "", 1), "not the normalized"),
            "native path invoked": (self.windows.replace(invoke, '"$CI_PYTHON_EXECUTABLE" -I -B tools/ci/check_ctest_junit.py', 1),
                                    "without normalization"),
            "native path rebound": (self.windows.replace(normalize, normalize.replace("CI_PYTHON_BASH=", "CI_PYTHON_EXECUTABLE=", 1), 1),
                                    "rebinds"),
            "backslash form": (self.windows.replace("cygpath -u \"$CI_PYTHON_EXECUTABLE\")\"\n          \"$CI_PYTHON_BASH\"",
                                                    "cygpath -w \"$CI_PYTHON_EXECUTABLE\")\"\n          \"$CI_PYTHON_BASH\"", 1),
                               "interpreter conversion"),
            "unquoted conversion input": (self.windows.replace('cygpath -u "$CI_PYTHON_EXECUTABLE")"\n          "$CI_PYTHON_BASH"',
                                                               'cygpath -u $CI_PYTHON_EXECUTABLE)"\n          "$CI_PYTHON_BASH"', 1),
                                          "unquoted CI_PYTHON_EXECUTABLE"),
            "unquoted substitution": (self.windows.replace(normalize, normalize.replace('="$(', '=$(').replace(')"', ')'), 1),
                                      "interpreter conversion"),
            "unquoted executable": (self.windows.replace(invoke, '$CI_PYTHON_BASH -I -B tools/ci/check_ctest_junit.py', 1),
                                    "unquoted interpreter variable CI_PYTHON_BASH"),
            "different variable": (self.windows.replace(invoke, '"$OTHER_PYTHON" -I -B tools/ci/check_ctest_junit.py', 1),
                                   "not the normalized"),
            "different conversion": (self.windows.replace('cygpath -u "$CI_PYTHON_EXECUTABLE"', 'cygpath -u "$OTHER_PYTHON"', 1),
                                     "interpreter conversion"),
        }
        for label, (mutated, expected) in cases.items():
            with self.subTest(label):
                self.assertNotEqual(mutated, self.windows)
                self.assertTrue(any(expected in line for line in self.violations(mutated)), self.violations(mutated))

    def test_a_different_or_unpinned_interpreter_is_found(self):
        binding = "CI_PYTHON_EXECUTABLE: ${{ steps.python.outputs.python-path }}"
        cases = {
            "different step": (self.windows.replace(binding, "CI_PYTHON_EXECUTABLE: ${{ steps.other.outputs.python-path }}", 1),
                               "not from an earlier setup-python step"),
            "fixed path": (self.windows.replace(binding, "CI_PYTHON_EXECUTABLE: C:\\Python\\python.exe", 1),
                           "is not bound to the selected interpreter"),
            "dropped binding": (self.windows.replace("          " + binding + "\n", "", 1),
                                "is not bound to the selected interpreter"),
            "range version": (self.windows.replace("python-version: '3.14.8'", "python-version: '3.14'", 1), "not pinned"),
            "floating version": (self.windows.replace("check-latest: false", "check-latest: true", 1), "not pinned"),
            "script interpolation": (self.windows.replace(
                '"$CI_PYTHON_BASH" -I -B tools/ci/check_ctest_junit.py',
                '"${{ steps.python.outputs.python-path }}" -I -B tools/ci/check_ctest_junit.py', 1), "expanded into the Bash script"),
        }
        for label, (mutated, expected) in cases.items():
            with self.subTest(label):
                self.assertNotEqual(mutated, self.windows)
                self.assertTrue(any(expected in line for line in self.violations(mutated)), self.violations(mutated))

    def test_a_dropped_or_unquoted_cmake_binding_is_found(self):
        bash = '"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"'
        native = '"-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE"'
        self.assertIn(bash, self.windows)
        self.assertIn(native, self.windows)
        cases = {
            "bash binding dropped": self.windows.replace(" " + bash, "", 1),
            "bash binding unquoted": self.windows.replace(bash, "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE", 1),
            "bash binding to another interpreter": self.windows.replace(bash, '"-DPython3_EXECUTABLE=$OTHER_PYTHON"', 1),
            "pwsh binding dropped": self.windows.replace(" " + native, "", 1),
            "pwsh binding unquoted": self.windows.replace(native, "-DPython3_EXECUTABLE=$env:CI_PYTHON_EXECUTABLE", 1),
            "pwsh binding to the PATH interpreter": self.windows.replace(native, '"-DPython3_EXECUTABLE=python"', 1),
            "native smoke binding dropped": None,
            "ucrt64 binding dropped": self.windows.replace(" " + bash + " -C scratch/offline-init.cmake",
                                                          " -C scratch/offline-init.cmake", 1),
        }
        cases["native smoke binding dropped"] = self.workflows["native-smoke.yml"].replace(" " + native, "", 1)
        for label, mutated in cases.items():
            workflow = self.workflows["native-smoke.yml"] if label.startswith("native smoke") else self.windows
            with self.subTest(label):
                self.assertNotEqual(mutated, workflow)
                self.assertTrue(any("CMake configure" in line for line in self.violations(mutated)), self.violations(mutated))

    def test_the_conversion_runs_once_and_before_each_invocation(self):
        run = value(next(step for step in steps(jobs(self.windows)["windows-msvc"])
                         if value(step, "id", 8) == "local-contracts"), "run", 8)
        late = run.replace('CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n', "", 1) + \
            '\nCI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"'
        mutated = self.windows.replace(textwrap.indent(run, " " * 10), textwrap.indent(late, " " * 10), 1)
        self.assertNotEqual(mutated, self.windows)
        self.assertTrue(any("not the normalized" in line for line in self.violations(mutated)))

    def test_unquoted_expansion_scanner_understands_nested_quotes(self):
        name = "CI_PYTHON_EXECUTABLE"
        for line, expected in (
                ('CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"', 0),
                ('CI_PYTHON_BASH="$(cygpath -u "${CI_PYTHON_EXECUTABLE}")"', 0),
                ('cmake "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', 0),
                ("echo '$CI_PYTHON_EXECUTABLE'", 0),
                ('X="$(cygpath -u $CI_PYTHON_EXECUTABLE)"', 1),
                ("-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE", 1),
                ('echo $CI_PYTHON_EXECUTABLE_OTHER', 0),
                ('echo "a" $CI_PYTHON_EXECUTABLE "b"', 1)):
            with self.subTest(line=line):
                self.assertEqual(len(unquoted_bash_expansions(line, name)), expected)

    def write_selected_python(self, root):
        # The directory names contain spaces, as under C:\Program Files or a user profile.
        interpreter = root / "Program Files" / "Python 3.14.8 x64" / "python"
        interpreter.parent.mkdir(parents=True)
        interpreter.write_bytes(b'#!/bin/sh\nprintf "%s\\n" "$0" "$@" >> "$PYTHON_LOG"\n')
        interpreter.chmod(0o755)
        return interpreter

    def run_selected_python_step(self, script, root, interpreter, **env):
        work = root / "work dir"
        (work / "build/local-check-contracts").mkdir(parents=True, exist_ok=True)
        (root / "runner temp").mkdir(exist_ok=True)
        prelude = "cygpath() { printf '%s\\n' \"$2\"; }\ncmake() { :; }\nctest() { :; }\n"
        values = dict(os.environ, CI_PYTHON_EXECUTABLE=interpreter.as_posix(),
                      PYTHON_LOG=(root / "python calls.log").as_posix(),
                      RUNNER_TEMP=(root / "runner temp").as_posix(),
                      GITHUB_PATH=(root / "github path").as_posix(),
                      LOCAL_CHECK_JUNIT=(work / "ctest.junit.xml").as_posix(), **env)
        return run_bash_script(prelude + script, cwd=work, env=values, capture_output=True, text=True, encoding="utf-8")

    def test_normalized_interpreter_runs_from_a_path_with_spaces(self):
        consumers = [step for step in steps(jobs(self.windows)["windows-msvc"])
                     if value(step, "shell", 8) == "bash" and "CI_PYTHON_BASH" in (value(step, "run", 8) or "")]
        consumers += [step for step in steps(jobs(self.windows)["windows-ucrt64"])
                      if value(step, "shell", 8) == "msys2 {0}" and "CI_PYTHON_BASH" in (value(step, "run", 8) or "")]
        self.assertEqual(len(consumers), 4)
        for step in consumers:
            with self.subTest(step=value(step, "name", 6)), tempfile.TemporaryDirectory(prefix="selected python ") as directory:
                root = Path(directory)
                interpreter = self.write_selected_python(root)
                result = self.run_selected_python_step(value(step, "run", 8), root, interpreter)
                self.assertEqual(result.returncode, 0, result.stderr)
                calls = (root / "python calls.log").read_text(encoding="utf-8").splitlines()
                self.assertIn("Program Files", calls[0])
                self.assertEqual(Path(calls[0]).name, "python")
                self.assertEqual(calls[1:3], ["-I", "-B"])
                if "Capture windows-ucrt64 determinism" in step:
                    self.assertEqual(calls[3:7], ["tools/release/cross_platform_determinism.py",
                                                 "capture", "--toolchain", "windows-ucrt64"])
                    self.assertEqual(calls[7:9], ["--server", "build/release/bin/luminumbra_server_app.exe"])
                else:
                    self.assertTrue(calls[3].startswith("tools/ci/"))

    def test_python_shim_keeps_a_path_with_spaces_as_one_word(self):
        shims = [step for job in jobs(self.windows).values() for step in steps(job) if "python-shim-" in step]
        self.assertEqual(len(shims), 2)
        with tempfile.TemporaryDirectory(prefix="selected python ") as directory:
            root = Path(directory)
            interpreter = self.write_selected_python(root)
            result = self.run_selected_python_step(value(shims[0], "run", 8), root, interpreter)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(value(shims[0], "run", 8), value(shims[1], "run", 8))
            shim = Path((root / "github path").read_text(encoding="utf-8").strip()) / "python3"
            subprocess.run([BASH, "--noprofile", "--norc", shim.as_posix(), "-I", "-B", "probe.py"],
                           check=True, env=dict(os.environ, PYTHON_LOG=(root / "python calls.log").as_posix()))
            calls = (root / "python calls.log").read_text(encoding="utf-8").splitlines()
            self.assertIn("Program Files", calls[0])
            self.assertEqual(calls[1:], ["-I", "-B", "probe.py"])

    def test_an_unquoted_executable_really_splits_at_the_space(self):
        with tempfile.TemporaryDirectory(prefix="selected python ") as directory:
            root = Path(directory)
            interpreter = self.write_selected_python(root)
            quoted = self.run_selected_python_step(
                'CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n"$CI_PYTHON_BASH" -I probe.py\n', root, interpreter)
            self.assertEqual(quoted.returncode, 0, quoted.stderr)
            unquoted = self.run_selected_python_step(
                'CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n$CI_PYTHON_BASH -I probe.py\n', root, interpreter)
            self.assertNotEqual(unquoted.returncode, 0)

    def test_command_word_scanner_distinguishes_quoted_and_unquoted_variables(self):
        self.assertEqual(list(selected_python_command_variables('"$CI_PYTHON_BASH" -I -B x.py')), [("CI_PYTHON_BASH", True)])
        self.assertEqual(list(selected_python_command_variables("$CI_PYTHON_BASH -I -B x.py")), [("CI_PYTHON_BASH", False)])
        self.assertEqual(list(selected_python_command_variables("cmake -S . && $OTHER_PYTHON x.py")), [("OTHER_PYTHON", False)])
        self.assertEqual(list(selected_python_command_variables('printf "%s" "$CI_PYTHON_BASH"')), [])


ASAN_LABEL = "ci:asan"
ASAN_ADMISSION = ("github.event_name != 'pull_request' || (contains(github.event.pull_request.labels.*.name, 'ci:asan') && "
                  "(github.event.action != 'labeled' || github.event.label.name == 'ci:asan'))")
# Every check the devel ruleset requires; each must keep a producing job name.
REQUIRED_DEVEL_CHECKS = (
    "Linux / GCC", "Public tree / inventory honesty", "Format changed files", "Build Doxygen reference",
    "Runner contract / ubuntu-24.04", "Runner contract / windows-2025", "Runner contract / macos-15",
    "Preview frame / software OpenGL", "Static analysis / clang-tidy", "GNS transport / compile probe",
    "Diligent RHI / software GL", "Base retarget / fresh CI required",
)


def actions_eval(expression, context):
    """Evaluate an Actions expression against explicit context values.

    Unknown context names raise KeyError, so a test must name every input the
    expression reads. && and || keep Actions' operand-returning semantics.
    """
    expression = expression.strip()
    if expression.count("${{") > 1 or (expression.count("${{") == 1 and not
                                        (expression.startswith("${{") and expression.endswith("}}"))):
        # A template such as group: name-${{ expr }} interpolates each value as text.
        return re.sub(r"\$\{\{(.*?)\}\}", lambda match: str(actions_eval(match[1], context)), expression)
    if expression.startswith("${{") and expression.endswith("}}"):
        expression = expression[3:-2]
    functions = {
        "contains": lambda items, item: (item.lower() in [str(entry).lower() for entry in items]
                                         if isinstance(items, list) else str(item).lower() in str(items).lower()),
        "format": lambda text, *args: re.sub(r"\{(\d+)\}", lambda match: str(args[int(match[1])]), text),
        "toJSON": lambda item: json.dumps(item), "fromJSON": json.loads,
        "always": lambda: True, "cancelled": lambda: context.get("cancelled()", False),
        "success": lambda: not context.get("cancelled()", False), "failure": lambda: False,
    }
    output = []
    for token in re.finditer(r"'(?:[^']|'')*'|&&|\|\||==|!=|!|\(|\)|,|[A-Za-z_][\w.*-]*|\d+|\s+", expression):
        text = token[0]
        if text.startswith("'"):
            output.append(repr(text[1:-1].replace("''", "'")))
        elif text in ("&&", "||", "!"):
            output.append({"&&": " and ", "||": " or ", "!": " not "}[text])
        elif text in ("true", "false", "null"):
            output.append({"true": "True", "false": "False", "null": "None"}[text])
        elif re.match(r"[A-Za-z_]", text):
            following = expression[token.end():].lstrip()
            if following.startswith("(") and text in functions:
                output.append(f"__functions[{text!r}]")
            else:
                output.append(f"__context[{text!r}]")
        else:
            output.append(text)
    return eval("".join(output), {"__builtins__": {}},
                {"__functions": functions, "__context": context})


def workflow_triggers(workflow):
    return workflow.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]


class WorkflowRunnerEfficiencyPolicyTests(unittest.TestCase):
    """Pin the PR routing that keeps hosted runner minutes on useful work."""

    @classmethod
    def setUpClass(cls):
        cls.workflows = {path.name: path.read_text(encoding="utf-8") for path in workflow_files(ROOT)}

    queue_workflows = ("ci.yml", "docs.yml", "performance.yml", "base-retarget.yml")
    queue = {
        "github.event_name": "merge_group", "github.repository": "owner/repo",
        "github.event.merge_group.base_ref": "refs/heads/devel",
        "github.event.merge_group.base_sha": "b" * 40, "github.event.merge_group.head_sha": "c" * 40,
        "github.sha": "c" * 40, "github.ref": "refs/heads/gh-readonly-queue/devel/candidate",
        "needs.changes.outputs.needs_cpp": "true", "needs.changes.outputs.needs_native": "true",
    }

    def test_merge_group_reports_every_required_devel_check(self):
        producers = {}
        for filename in self.queue_workflows:
            workflow = load_yaml(self.workflows[filename])
            with self.subTest(workflow=filename):
                self.assertEqual(workflow["on"]["merge_group"], {"types": ["checks_requested"]})
                concurrency = workflow["concurrency"]
                context = {**self.queue, "github.workflow": workflow["name"]}
                group = actions_eval(concurrency["group"], context)
                self.assertIn(context["github.sha"], group)
                self.assertIn(workflow["name"], group)
                cancel = concurrency["cancel-in-progress"]
                self.assertFalse(actions_eval(cancel, context) if isinstance(cancel, str) else cancel)
            for job_id, job in workflow["jobs"].items():
                self.assertNotRegex(json.dumps(job.get("env", {})), r"\brunner\.", job_id)
                name = job.get("name", job_id)
                systems = job["strategy"]["matrix"]["os"] if "${{ matrix.os }}" in name else [""]
                for system in systems:
                    check = name.replace("${{ matrix.os }}", system)
                    if check in REQUIRED_DEVEL_CHECKS:
                        with self.subTest(check=check):
                            self.assertTrue(actions_eval(job.get("if", "success()"), self.queue))
                            self.assertNotIn(check, producers)
                        producers[check] = filename
        self.assertCountEqual(producers, REQUIRED_DEVEL_CHECKS)
        self.assertEqual(set(producers.values()), set(self.queue_workflows))

    def test_merge_group_skips_comparisons_and_captures_reserved_for_other_events(self):
        for filename, excluded in (
                ("performance.yml", ("server-smoke-comparison", "qualification-capture")),
                ("ci.yml", tuple(f"linux-gcc-build-{index}" for index in range(1, 5)))):
            blocks = jobs(self.workflows[filename])
            for job_id in excluded:
                with self.subTest(job=job_id):
                    self.assertFalse(actions_eval(value(blocks[job_id], "if", 4), self.queue))

    def test_merge_group_uses_queue_revisions_without_pull_request_metadata(self):
        for filename, extra in (("ci.yml", "native-paths"), ("performance.yml", "server-paths")):
            job = load_yaml(self.workflows[filename])["jobs"]["changes"]
            checkout, *classifiers = job["steps"]
            self.assertEqual(str(checkout["with"]["fetch-depth"]), "0")
            self.assertNotIn("ref", checkout["with"])
            self.assertEqual([step["id"] for step in classifiers], ["paths", extra])
            for step in classifiers:
                with self.subTest(workflow=filename, classifier=step["id"]):
                    env = {key: actions_eval(expr, self.queue) for key, expr in step["env"].items()}
                    self.assertEqual(env, {
                        "CI_EVENT": "merge_group", "CI_REPOSITORY": "owner/repo",
                        "CI_HEAD_REPOSITORY": "owner/repo", "CI_BASE_REF": "devel",
                        "CI_BASE_SHA": "b" * 40, "CI_HEAD_SHA": "c" * 40,
                    })
                    self.assertIn('git diff --quiet "$CI_BASE_SHA" "$CI_HEAD_SHA" --', step["run"])
                    self.assertIn('git show "$CI_BASE_SHA:tools/ci/ci_paths.py"', step["run"])
                    self.assertIn('[ "$CI_EVENT" != merge_group ]', step["run"])
        ci = load_yaml(self.workflows["ci.yml"])["jobs"]
        fast = {step.get("id"): step for step in ci["fast-compile"]["steps"]}
        base = self.queue["github.event.merge_group.base_sha"]
        self.assertEqual(actions_eval(fast["compare-base"]["env"]["CI_PAYLOAD_BASE"], self.queue), base)
        self.assertEqual(actions_eval(fast["shader-scenes"]["env"]["CI_HEAD_SHA"], self.queue),
                         self.queue["github.event.merge_group.head_sha"])
        baselines = [step for step in ci["public-tree"]["steps"] if "BASE" in step.get("env", {})]
        self.assertEqual(len(baselines), 5)
        self.assertIn('python3 -I -B tools/ci/check_public_api.py --base-ref "$BASE"',
                      [step["run"] for step in baselines])
        for step in baselines:
            with self.subTest(step=step["name"]):
                self.assertTrue(actions_eval(step.get("if", "success()"), self.queue))
                self.assertEqual(actions_eval(step["env"]["BASE"], self.queue), base)

    def test_merge_group_classifiers_diff_the_exact_pair(self):
        import ci_paths

        for classify in (ci_paths.classify, ci_paths.classify_native, ci_paths.classify_performance,
                         ci_paths.classify_shader_scenes):
            args = (() if classify is ci_paths.classify_shader_scenes
                    else ("owner/repo", "owner/repo", "devel"))
            history = [] if not args else ["false\n"]
            with self.subTest(classifier=classify.__name__), patch.object(
                    ci_paths.subprocess, "check_output", side_effect=[*history, b"README.md\0"]) as git:
                result = classify(ROOT, "merge_group", "base", "head", *args)
                self.assertFalse(result[0] if classify is ci_paths.classify else result)
                self.assertEqual(git.call_args.args[0], [
                    "git", "diff", "--name-only", "--no-renames", "-z", "base", "head", "--",
                ])

    def test_merge_group_cannot_write_caches_or_publish_pages(self):
        # Use a trusted ref and a successful cache miss so only the event gate can stop a save.
        context = {
            **self.queue, "github.ref": "refs/heads/main", "matrix.shard": 1,
            "env.CI_TOOLCHAIN_IMAGE": "", "steps.stage-deps.outputs.cacheable": "true",
            "steps.stage.outputs.oversize": "false", "steps.compiler-cache.outcome": "success",
            **{f"steps.{step}.outputs.cache-hit": "false" for step in (
                "compiler-cache", "fast-deps", "tidy-cache", "restore", "sources")},
        }
        groups = {}
        for filename in self.queue_workflows:
            for job_id, job in load_yaml(self.workflows[filename])["jobs"].items():
                groups[filename, job_id] = job
        for action in ("sources", "packages"):
            path = ROOT / "tools/ci" / action / "action.yml"
            groups[action, "composite"] = load_yaml(path.read_text(encoding="utf-8"))["runs"]
        writes = {"actions/cache/save", "actions/upload-pages-artifact", "actions/deploy-pages"}
        found = set()
        for location, group in groups.items():
            for step in group.get("steps", []):
                action = step.get("uses", "").split("@")[0]
                self.assertNotEqual(action, "actions/cache", location)
                if action not in writes:
                    continue
                found.add(action)
                with self.subTest(location=location, action=action):
                    condition = group["if"] if action == "actions/deploy-pages" else step["if"]
                    self.assertFalse(actions_eval(condition, context))
                    self.assertFalse(actions_eval(condition, {
                        **context, "github.event_name": "pull_request",
                        "github.event.pull_request.draft": False,
                    }))
                    self.assertTrue(actions_eval(condition, {**context, "github.event_name": "push"}))
        self.assertEqual(found, writes)

    def test_actions_eval_matches_actions_operators(self):
        context = {"github.event_name": "push", "github.ref": "refs/heads/devel", "github.run_id": 7,
                   "github.event.pull_request.labels.*.name": ["CI:ASAN"]}
        self.assertEqual(actions_eval("${{ github.event_name == 'push' && format('{0}-{1}', 'a', github.run_id) || 'b' }}",
                                      context), "a-7")
        self.assertEqual(actions_eval("x-${{ github.run_id }}-${{ github.event_name }}", context), "x-7-push")
        self.assertTrue(actions_eval("contains(github.event.pull_request.labels.*.name, 'ci:asan')", context))
        self.assertFalse(actions_eval("!(github.ref == 'refs/heads/devel')", context))
        with self.assertRaises(KeyError):
            actions_eval("github.event.action == 'labeled'", context)

    def asan_context(self, event, labels=(), action="synchronize", label="", ref=None):
        return {"github.event_name": event, "github.event.pull_request.labels.*.name": list(labels),
                "github.event.action": action if event == "pull_request" else "",
                "github.event.label.name": label, "github.workflow": "AddressSanitizer",
                "github.ref": ref or ("refs/pull/example/merge" if event == "pull_request" else "refs/heads/devel"),
                "github.sha": "a" * 40, "github.run_id": 123}

    def test_asan_pull_requests_run_only_with_the_opt_in_label(self):
        workflow = self.workflows["asan.yml"]
        triggers = workflow_triggers(workflow)
        self.assertEqual(re.findall(r"^  ([\w_]+):", triggers, re.MULTILINE),
                         ["push", "pull_request", "workflow_dispatch"])
        self.assertIn("  push:\n    branches: [main, devel]\n", triggers)
        pr = triggers.split("  pull_request:\n", 1)[1].split("  workflow_dispatch:", 1)[0]
        self.assertEqual(value(pr, "types", 4),
                         "[opened, synchronize, reopened, ready_for_review, converted_to_draft, labeled]")
        self.assertEqual(value(pr, "branches", 4), "[main, devel]")
        blocks = jobs(workflow)
        self.assertEqual(set(blocks), {"changes", "fast-lane", "asan-shard", "asan"})
        for job_id, job in blocks.items():
            condition = value(job, "if", 4)
            with self.subTest(job=job_id):
                self.assertTrue(condition.startswith("${{ (" + ASAN_ADMISSION + ") && ("), condition)
        for event, labels, action, label in product(
                ("push", "workflow_dispatch", "schedule", "pull_request"),
                ((), (ASAN_LABEL,), ("other", ASAN_LABEL), ("other",)),
                ("opened", "synchronize", "reopened", "ready_for_review", "converted_to_draft", "labeled"),
                (ASAN_LABEL, "other")):
            context = self.asan_context(event, labels, action, label if action == "labeled" else "")
            expected = event != "pull_request" or (ASAN_LABEL in labels and (action != "labeled" or label == ASAN_LABEL))
            with self.subTest(event=event, labels=labels, action=action, label=label):
                self.assertEqual(bool(actions_eval(ASAN_ADMISSION, context)), expected)

    def test_asan_unrelated_label_events_never_cancel_a_running_pr_run(self):
        workflow = self.workflows["asan.yml"]
        group, cancel = value(workflow, "group", 2), value(workflow, "cancel-in-progress", 2)
        pr = self.asan_context("pull_request", (ASAN_LABEL,))
        self.assertEqual(actions_eval(group, pr), "AddressSanitizer-refs/pull/example/merge")
        self.assertTrue(actions_eval(cancel, pr))
        labeled = self.asan_context("pull_request", (ASAN_LABEL,), "labeled", ASAN_LABEL)
        self.assertEqual(actions_eval(group, labeled), "AddressSanitizer-refs/pull/example/merge")
        for labels in ((ASAN_LABEL, "other"), ("other",)):
            unrelated = self.asan_context("pull_request", labels, "labeled", "other")
            self.assertEqual(actions_eval(group, unrelated), "AddressSanitizer-label-123")
        # Push, main and manual grouping stay exactly as before.
        self.assertEqual(actions_eval(group, self.asan_context("push")), "AddressSanitizer-refs/heads/devel-push")
        self.assertFalse(actions_eval(cancel, self.asan_context("push")))
        self.assertEqual(actions_eval(group, self.asan_context("push", ref="refs/heads/main")),
                         "AddressSanitizer-refs/heads/main-" + "a" * 40 + "-123")
        self.assertEqual(actions_eval(group, self.asan_context("workflow_dispatch")), "AddressSanitizer-manual-123")
        self.assertFalse(actions_eval(cancel, self.asan_context("workflow_dispatch")))

    def test_asan_native_route_feeds_the_existing_path_gate(self):
        changes = jobs(self.workflows["asan.yml"])["changes"]
        self.assertEqual(value(changes, "needs_cpp", 6),
                         "${{ steps.native-paths.outputs.needs_native == 'false' && 'false' || steps.paths.outputs.needs_cpp }}")
        self.assertIn("      - name: Classify native analysis paths\n        id: native-paths\n", changes)
        for native, cpp, expected in (("false", "true", "false"), ("true", "true", "true"), ("", "true", "true"),
                                      ("true", "false", "false"), ("false", "false", "false")):
            rendered = value(changes, "needs_cpp", 6)
            context = {"steps.native-paths.outputs.needs_native": native, "steps.paths.outputs.needs_cpp": cpp}
            with self.subTest(native=native, cpp=cpp):
                self.assertEqual(actions_eval(rendered, context), expected)

    def test_ci_pull_request_runs_ignore_label_changes(self):
        ci = self.workflows["ci.yml"]
        pr = ci.split("  pull_request:\n", 1)[1].split("  workflow_dispatch:", 1)[0]
        types = value(pr, "types", 4).strip("[]").split(", ")
        self.assertEqual(types, ["opened", "synchronize", "reopened", "ready_for_review", "converted_to_draft"])
        # Label events may only return once a job reads labels again.
        self.assertNotRegex(ci, r"github\.event\.label\b|pull_request\.labels")
        retarget = workflow_triggers(self.workflows["base-retarget.yml"])
        self.assertEqual(retarget.strip(), "merge_group:\n    types: [checks_requested]\n"
                         "  pull_request:\n    types: [" + ", ".join(types + ["edited"]) + "]")
        self.assertEqual(base_match.CI_EVENTS, frozenset(types))

    def test_heavy_jobs_skip_native_inert_prs_and_required_checks_still_report(self):
        ci = jobs(self.workflows["ci.yml"])
        changes = ci["changes"]
        self.assertEqual(value(changes, "needs_native", 6), "${{ steps.native-paths.outputs.needs_native }}")
        self.assertIn("      - name: Classify native analysis paths\n        id: native-paths\n", changes)
        names = set()
        for filename, workflow in self.workflows.items():
            for job in jobs(workflow).values():
                name = value(job, "name", 4) or ""
                for os_name in ("ubuntu-24.04", "windows-2025", "macos-15"):
                    names.add(name.replace("${{ matrix.os }}", os_name))
        self.assertEqual([check for check in REQUIRED_DEVEL_CHECKS if check not in names], [])
        for job_id in ("tidy-shard", "gns-compile-probe"):
            condition = value(ci[job_id], "if", 4)
            with self.subTest(job=job_id):
                self.assertIn("needs.changes.outputs.needs_native != 'false'", condition)
                self.assertNotIn("needs_cpp", condition)
                for event, native, draft, expected in (
                        ("pull_request", "false", False, False), ("pull_request", "true", False, True),
                        ("pull_request", "", False, True), ("push", "true", None, True),
                        ("pull_request", "false", True, False)):
                    context = {"github.event_name": event, "needs.changes.outputs.needs_native": native,
                               "github.event.pull_request.draft": draft}
                    self.assertEqual(bool(actions_eval(condition, context)), expected)
        # Linux / GCC keeps the broader needs_cpp step route.
        self.assertIn("needs.changes.outputs.needs_cpp != 'false'", ci["linux"])
        self.assertNotIn("needs_native", ci["linux"])
        aggregate = ci["tidy"]
        step = next(item for item in steps(aggregate) if "Require all clang-tidy shards to pass" in item)
        self.assertEqual(value(step, "NEEDS_CPP", 10), "${{ needs.changes.outputs.needs_native }}")
        context = {"cancelled()": False, "needs.changes.result": "success", "needs.tidy-shard.result": "skipped",
                   "github.event_name": "pull_request", "github.event.pull_request.draft": False}
        self.assertTrue(actions_eval(value(aggregate, "if", 4), context))
        with tempfile.TemporaryDirectory() as directory:
            summary = Path(directory) / "summary"
            result = subprocess.run([BASH, "-e", "-o", "pipefail", "-c", value(step, "run", 8)],
                                    env=dict(os.environ, TIDY_SHARD_RESULT="skipped", CI_PATHS_RESULT="success",
                                             NEEDS_CPP="false", GITHUB_STEP_SUMMARY=summary.as_posix()),
                                    capture_output=True, text=True, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("route: skipped", result.stdout)

    def daily_context(self, event, head_repo="owner/repo", labels=("windows-proof",), action="synchronize", label=""):
        return {"github.event_name": event, "github.event.pull_request.head.repo.full_name": head_repo,
                "github.repository": "owner/repo", "github.event.pull_request.labels.*.name": list(labels),
                "github.event.action": action if event == "pull_request" else "",
                "github.event.label.name": label, "github.event.pull_request.number": 42,
                "github.run_id": 99, "github.ref": "refs/heads/devel"}

    def test_windows_proof_runs_only_for_its_label_and_never_cancels_on_other_events(self):
        daily = self.workflows["windows-daily.yml"]
        group, cancel = value(daily, "group", 2), value(daily, "cancel-in-progress", 2)
        build, hosted = jobs(daily)["build"], jobs(daily)["hosted-msvc"]
        for event, head_repo, labels, action, label in product(
                ("schedule", "workflow_dispatch", "pull_request"), ("owner/repo", "fork/repo"),
                ((), ("windows-proof",), ("windows-proof", "other"), ("other",)),
                ("synchronize", "reopened", "ready_for_review", "labeled"), ("windows-proof", "other")):
            context = self.daily_context(event, head_repo, labels, action, label if action == "labeled" else "")
            proof = event == "pull_request" and head_repo == "owner/repo" and "windows-proof" in labels and (
                action != "labeled" or label == "windows-proof")
            with self.subTest(event=event, head=head_repo, labels=labels, action=action, label=label):
                self.assertEqual(actions_eval(group, context),
                                 "windows-daily-pr-42" if proof else "windows-daily-run-99")
                for job in (build, hosted):
                    self.assertEqual(bool(actions_eval(value(job, "if", 4), context)),
                                     event != "pull_request" or proof)
        self.assertEqual(cancel, "${{ github.event_name == 'pull_request' }}")

    def test_self_hosted_jobs_never_run_fork_pull_requests(self):
        loaded_workflows = {name: load_yaml(workflow) for name, workflow in self.workflows.items()}

        def events(loaded):
            declared = loaded.get("on", loaded.get(True))
            return [declared] if isinstance(declared, str) else list(declared or ())

        # A reusable workflow inherits the caller's pull_request context.
        pr_workflows = {name for name, loaded in loaded_workflows.items() if "pull_request" in events(loaded)}
        for name in sorted(pr_workflows):
            for job in (loaded_workflows[name].get("jobs") or {}).values():
                called = str(job.get("uses", ""))
                if called.startswith("./.github/workflows/"):
                    pr_workflows.add(called.rsplit("/", 1)[1])
        self.assertIn("windows-build.yml", pr_workflows)
        for filename in sorted(pr_workflows):
            loaded = loaded_workflows[filename]
            for job_id, job in (loaded.get("jobs") or {}).items():
                runner = json.dumps([job.get("runs-on"), (job.get("with") or {}).get("runner")])
                if "self-hosted" not in runner and "inputs.runner" not in runner:
                    continue
                condition = str(job.get("if", ""))
                context = {"github.event_name": "pull_request", "github.repository": "owner/repo",
                           "github.event.pull_request.head.repo.full_name": "fork/repo",
                           "github.event.pull_request.labels.*.name": ["windows-proof", ASAN_LABEL],
                           "github.event.action": "synchronize", "github.event.label.name": "",
                           "github.ref": "refs/heads/devel", "cancelled()": False}
                with self.subTest(workflow=filename, job=job_id):
                    expression = re.sub(r"needs\.[\w-]+\.(?:result|outputs\.[\w-]+)", "'success'", condition)
                    expression = re.sub(r"inputs\.[\w-]+", "true", expression)
                    self.assertFalse(actions_eval(expression, context))


# Keep launch-heavy cases separate without changing any case or subtest.
# Selection scans the finite unittest roster once; no subprocess is started here.
POLICY_ROUTE_CASE = "WorkflowDraftPolicyTests.test_native_aggregates_preserve_route_checks"
POLICY_CASE_PARTITIONS = {
    "WorkflowDraftPolicyTests.test_acceptance_execution_uses_verified_union_and_retains_networking_evidence": "33",
    "WorkflowDraftPolicyTests.test_actual_guard_script_rejects_drafts_but_allows_ready_and_non_pr_events": "34",
    "WorkflowDraftPolicyTests.test_asan_aggregate_refuses_failed_fast_lane_even_with_skipped_shards": "35",
    "WorkflowDraftPolicyTests.test_base_controlled_workflow_trust_failure_paths": "36",
    "WorkflowDraftPolicyTests.test_daily_windows_checkout_prerequisites_and_local_caches": "37",
    "WorkflowDraftPolicyTests.test_inventory_floors_only_defer_the_reviewed_two_cases_in_every_profile": "38",
    "WorkflowDraftPolicyTests.test_privileged_checkout_checker_selection_and_failures": "39",
    "WorkflowDraftPolicyTests.test_windows_aggregates_expose_selected_python_to_bash_and_preserve_failures": "40",
    "WorkflowDraftPolicyTests.test_windows_bash_configure_preserves_python_path_as_one_literal_argument": "41",
    "WorkflowDraftPolicyTests.test_profile_source_checker_requires_complete_ordered_configuration": "42",
    "WorkflowDraftPolicyTests.test_xvfb_owned_python_servers_do_not_reset_between_clients": "43",
    "ReleaseCutRecoveryTests.test_active_and_successful_runs_are_reused": "13",
    "ReleaseCutRecoveryTests.test_cut_accepts_only_the_closed_set_of_resume_decisions": "14",
    "ReleaseCutRecoveryTests.test_failed_and_cancelled_runs_dispatch_and_watch_the_returned_id": "15",
    "ReleaseCutRecoveryTests.test_helper_download_failure_refuses_before_any_decision": "16",
    "ReleaseCutRecoveryTests.test_incomplete_release_lookup_refuses_to_dispatch": "17",
    "ReleaseCutRecoveryTests.test_missing_run_dispatches_and_two_failures_then_success_recovers": "18",
    "ReleaseCutRecoveryTests.test_partial_unknown_and_failed_api_data_never_publish": "19",
    "ReleaseCutRecoveryTests.test_published_release_ignores_failed_runs": "20",
    "ReleaseCutRecoveryTests.test_resume_is_deferred_once_so_devel_progress_cannot_starve": "21",
    "ReleaseCutRecoveryTests.test_resume_sees_a_target_release_beyond_any_capped_listing": "22",
    "ReleaseCutRecoveryTests.test_ubuntu_helper_uses_selected_interpreter_and_lf_output": "23",
    "WorkflowReleaseRecordsPolicyTests.test_retry_reuses_pushed_records_branch": "24",
    "WorkflowReleaseRecordsPolicyTests.test_smoke_evidence_requires_success_pass_and_valid_record": "25",

    "WorkflowDraftPolicyTests.test_aggregates_cancel_at_each_phase_and_fail_invalid_dependencies": "1",
    "WorkflowDraftPolicyTests.test_asan_aggregate_accepts_only_success_or_the_original_path_skip": "2",
    "WorkflowDraftPolicyTests.test_ci_and_asan_bash_scripts_parse_without_executing_native_commands": "3",
    "WorkflowShellDiagnosticTests.test_actual_windows_probe_accepts_legacy_msys_and_documented_cygwin": "6",
    "WorkflowShellDiagnosticTests.test_actual_windows_probe_refuses_other_identities_despite_msystem": "7",
    "WorkflowDraftPolicyTests.test_bootstrap_pins_full_events_main_prs_and_missing_or_invalid_outputs": "8",
    POLICY_ROUTE_CASE: "9",
    "WorkflowUcrtClassifierPolicyTests.test_windows_intentional_skip_gate_uses_real_workflow_inputs_and_refuses_uncertainty": "12",
}
POLICY_CLASS_PARTITIONS = {
    "WorkflowAptPolicyTests": "0",
    "WorkflowNativeSmokePolicyTests": "0",
    "WorkflowCTestHeadroomPolicyTests": "0",
    "WorkflowPublishedReleasePolicyTests": "29",
    "WorkflowBaseEditPolicyTests": "26",
    "WorkflowDraftPolicyTests": "28",
    "WorkflowRequiredAggregatePolicyTests": "10",
    "WorkflowUcrtClassifierPolicyTests": "11",
    "WorkflowExpressionPolicyTests": "0",
    "WorkflowCacheCleanupPolicyTests": "0",
    "WorkflowDevelCompilePolicyTests": "0",
    "WorkflowGameInputPolicyTests": "0",
    "WorkflowChecklistXrefPolicyTests": "0",
    "WorkflowAttributionPolicyTests": "30",
    "WorkflowReleaseRecordsPolicyTests": "31",
    "WorkflowReleaseBinaryIdentityPolicyTests": "0",
    "WorkflowWindowsPythonBoundaryPolicyTests": "32",
    "WorkflowNativeRecordAttestationPolicyTests": "0",
    "ReleaseCutRecoveryTests": "0",
    "ReleaseBinaryPackagesFailClosedTests": "0",
    "MutableHelperIsolationTests": "0",
    "WorkflowTestingConfigurePolicyTests": "0",
    "WorkflowPartitionSelectionTests": "27",
    "WorkflowShellTests": "4",
    "WorkflowShellDiagnosticTests": "5",
    "WorkflowRunnerEfficiencyPolicyTests": "0",
}


POLICY_PARTITIONS = tuple(sorted(set(POLICY_CLASS_PARTITIONS.values()) |
                                 set(POLICY_CASE_PARTITIONS.values()), key=int))


def policy_cases(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from policy_cases(item)
        else:
            yield item


def policy_partition_suite(loader, module, partition):
    if partition not in POLICY_PARTITIONS:
        raise ValueError("unknown policy partition")
    if any(value not in POLICY_PARTITIONS for value in (
            *POLICY_CLASS_PARTITIONS.values(), *POLICY_CASE_PARTITIONS.values())):
        raise ValueError("invalid policy partition mapping")
    cases = list(policy_cases(loader.loadTestsFromModule(module)))
    seen = set()
    selected = []
    for case in cases:
        key = f"{type(case).__name__}.{case._testMethodName}"
        if key in seen:
            raise ValueError("duplicate policy case: " + key)
        seen.add(key)
        class_partition = POLICY_CLASS_PARTITIONS.get(type(case).__name__)
        if class_partition is None:
            raise ValueError("unregistered policy class: " + type(case).__name__)
        if POLICY_CASE_PARTITIONS.get(key, class_partition) == partition:
            selected.append(case)
    if not POLICY_CASE_PARTITIONS.keys() <= seen:
        raise ValueError("missing dedicated policy case")
    if not selected:
        raise ValueError("empty policy partition")
    return unittest.TestSuite(selected)


DEVEL_COMPILE_WORKFLOW = ROOT / ".github/workflows/devel-compile.yml"
DEVEL_COMPILE_TIMEOUT_CAP = 60


def uncommented(text):
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def check_devel_compile(workflow):
    """Raise AssertionError unless the devel sentinel keeps its 2604 contract."""
    head, tail = workflow.split("\non:\n", 1)
    triggers, rest = tail.split("\npermissions:\n", 1)
    permissions, rest = rest.split("\nconcurrency:\n", 1)
    concurrency, _ = rest.split("\njobs:\n", 1)
    # Only devel pushes: no PR, manual, scheduled or workflow_run trigger, no main.
    assert uncommented(triggers).strip() == "push:\n    branches: [devel]", triggers
    # Read-only token everywhere; no job may widen it.
    assert uncommented(permissions).strip() == "contents: read", permissions
    assert "\n    permissions:" not in workflow and "write" not in uncommented(workflow), "write permission"
    # One group per commit and no cancellation: a shared group keeps one waiting run.
    assert value(concurrency, "group", 2) == "${{ github.workflow }}-${{ github.sha }}", concurrency
    assert value(concurrency, "cancel-in-progress", 2) == "false", concurrency
    job = jobs(workflow)["compile"]
    assert set(jobs(workflow)) == {"compile"}
    assert value(job, "needs", 4) is None
    timeout = int(value(job, "timeout-minutes", 4))
    assert 21 <= timeout <= DEVEL_COMPILE_TIMEOUT_CAP, timeout
    # Restore the compiler cache and never save one; the cache budget is spent.
    body = uncommented(workflow)
    assert re.findall(r"uses: (actions/cache\S*)@", body) == ["actions/cache/restore"], "cache action"
    assert "actions/cache/save" not in body and "ccache --cleanup" not in body
    # Cover both 2604 failure modes: the generated header (luminumbra_common) and a
    # test translation unit (common_tests).
    builds = [step for step in steps(job) if "cmake --build" in step]
    assert len(builds) == 1, builds
    command = value(builds[0], "run", 8)
    assert re.search(r"--target luminumbra_common common_tests(?: |$)", command), command
    assert "ctest" not in body
    # Same offline conventions as ci.yml's Linux job.
    for token in ("uses: ./tools/ci/packages", "uses: ./tools/ci/sources",
                  "rmlui_source.py init --root build/release", "-C scratch/offline-init.cmake",
                  "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1",
                  "actions/cache/restore@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0"):
        assert token in body, token


class WorkflowDevelCompilePolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = DEVEL_COMPILE_WORKFLOW.read_text(encoding="utf-8")

    def test_workflow_keeps_the_devel_sentinel_contract(self):
        check_devel_compile(self.workflow)

    def test_each_regression_of_the_contract_is_refused(self):
        w = self.workflow
        mutations = {
            "pull request trigger": w.replace("  push:\n    branches: [devel]", "  push:\n    branches: [devel]\n  pull_request:", 1),
            "main push": w.replace("branches: [devel]", "branches: [main, devel]", 1),
            "manual trigger": w.replace("  push:\n", "  workflow_dispatch:\n  push:\n", 1),
            "write token": w.replace("contents: read", "contents: write", 1),
            "job write token": w.replace("    timeout-minutes", "    permissions:\n      checks: write\n    timeout-minutes", 1),
            "cancelling": w.replace("cancel-in-progress: false", "cancel-in-progress: true", 1),
            "shared group": w.replace("${{ github.workflow }}-${{ github.sha }}", "${{ github.workflow }}-${{ github.ref }}", 1),
            "workflow-only group": w.replace("${{ github.workflow }}-${{ github.sha }}", "${{ github.workflow }}", 1),
            "ccache save": w.replace("      - name: Report compiler cache statistics",
                                     "      - name: Save\n        uses: actions/cache/save@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0\n"
                                     "      - name: Report compiler cache statistics", 1),
            "combined cache action": w.replace("actions/cache/restore@", "actions/cache@", 1),
            "no header target": w.replace("--target luminumbra_common common_tests", "--target common_tests", 1),
            "no test target": w.replace("--target luminumbra_common common_tests", "--target luminumbra_common", 1),
            "default build": w.replace("--target luminumbra_common common_tests -- -k 0", "", 1),
            "longer timeout": w.replace("timeout-minutes: 60", "timeout-minutes: 90", 1),
            "no timeout": w.replace("timeout-minutes: 60", "", 1),
            "runs tests": w.replace("      - name: Report compiler cache statistics",
                                    "      - name: Test\n        run: ctest --preset release\n      - name: Report compiler cache statistics", 1),
        }
        for label, mutated in mutations.items():
            with self.subTest(mutation=label):
                self.assertNotEqual(mutated, w)
                with self.assertRaises((AssertionError, ValueError, TypeError)):
                    check_devel_compile(mutated)

    def test_built_targets_contain_both_2604_failure_modes(self):
        # The header is compiled by luminumbra_common; the removed designated
        # initializer lived in a source that is part of common_tests.
        sources = (ROOT / "src/luminumbra_common/sources.cmake").read_text(encoding="utf-8")
        self.assertIn("core/EngineVersion.cpp", sources)
        self.assertIn('#include "core/EngineVersion.h"',
                      (ROOT / "src/luminumbra_common/core/EngineVersion.cpp").read_text(encoding="utf-8"))
        self.assertTrue((ROOT / "src/luminumbra_common/core/EngineVersion.h.in").is_file())
        tests = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        common_tests = tests.split("add_executable(common_tests", 1)[1].split("\n)\n", 1)[0]
        self.assertIn("physics/BodyCollisionAdmission_test.cpp", common_tests)
        self.assertTrue((ROOT / "test/physics/BodyCollisionAdmission_test.cpp").is_file())

    def test_no_other_workflow_depends_on_the_sentinel(self):
        # Advisory only: it cannot gate ci.yml aggregates or required contexts.
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            if path == DEVEL_COMPILE_WORKFLOW:
                continue
            text = path.read_text(encoding="utf-8")
            self.assertNotIn("devel-compile", text, path.name)
            self.assertNotIn("Devel compile", text, path.name)
        for contexts in REQUIRED_CONTEXT_JOBS.values():
            self.assertNotIn("compile", contexts)
        self.assertNotIn("devel-compile.yml", " ".join(GUARDED))

    def test_sentinel_does_not_join_the_cache_writer_roster(self):
        # cache-cleanup.yml lists the workflows that write rolling caches. This one
        # only restores, so it must not need to be listed there.
        self.assertIsNone(re.search(r"^\s+(?:- )?uses: actions/cache(?:/save)?@", self.workflow, re.MULTILINE))
        cleanup = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        self.assertNotIn("Devel compile", cleanup)


class WorkflowGameInputPolicyTests(unittest.TestCase):
    """The GameInput job is an opt-in Windows check and never a required one."""

    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/gameinput-windows.yml").read_text(encoding="utf-8")
        cls.job = jobs(cls.workflow)["gameinput"]

    def test_triggers_are_manual_or_narrow_pull_requests_only(self):
        triggers = self.workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        self.assertEqual(re.findall(r"^  (\w+):", triggers, re.MULTILINE), ["workflow_dispatch", "pull_request"])
        paths = re.findall(r"^      - '(.+)'$", triggers, re.MULTILINE)
        self.assertIn(".github/workflows/gameinput-windows.yml", paths)
        self.assertIn("cmake/gameinput.cmake", paths)
        self.assertTrue(all(path.startswith(("src/luminumbra_client/input/", "test/client/gamepad_", "cmake/gameinput",
                                             ".github/workflows/gameinput-windows")) for path in paths), paths)

    def test_job_is_not_a_required_check_or_a_dependency_of_one(self):
        name = value(self.job, "name", 4)
        required = {required_name for names in REQUIRED_CONTEXT_JOBS.values() for required_name in names.values()}
        self.assertNotIn(name, required)
        self.assertIsNone(value(self.job, "continue-on-error", 4))
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            if path.name == "gameinput-windows.yml":
                continue
            with self.subTest(workflow=path.name):
                text = path.read_text(encoding="utf-8")
                self.assertNotIn("gameinput-windows", text)
                self.assertNotIn(name, text)
        for path in sorted((ROOT / "tools/ci").glob("*.py")):
            if path.name != "test_workflow_policy.py":
                self.assertNotIn(name, path.read_text(encoding="utf-8"), path.name)

    def test_job_is_hosted_unprivileged_and_bounded_by_existing_windows_jobs(self):
        self.assertEqual(value(self.workflow, "contents", 2), "read")
        self.assertEqual(value(self.job, "runs-on", 4), "windows-2025")
        timeout = int(value(self.job, "timeout-minutes", 4))
        existing = [int(value(jobs(path.read_text(encoding="utf-8"))[job], "timeout-minutes", 4))
                    for path, job in ((ROOT / ".github/workflows/windows-daily.yml", "hosted-msvc"),
                                      (ROOT / ".github/workflows/ucrt-attribution.yml", "attribution"))]
        self.assertLessEqual(timeout, min(existing))
        self.assertIn("concurrency:", self.workflow)
        self.assertIsNone(re.search(r"\bsecrets\.", self.workflow))
        for action in re.findall(r"^\s+(?:- )?uses: (\S+@\S+)", self.workflow, re.MULTILINE):
            self.assertRegex(action, r"@[0-9a-f]{40}$")

    def test_job_keeps_the_option_on_and_verifies_the_package_hash_before_extraction(self):
        for fragment in ("-DBUILD_TESTING=ON", "-DLUMINUMBRA_ENABLE_GAMEINPUT=ON",
                         "-DLUMINUMBRA_GAMEINPUT_ROOT=", "luminumbra_client_app", "gamepad_input_test",
                         "gamepad_player_controller_test", "bin/gamepad_input_test.exe",
                         "bin/gamepad_player_controller_test.exe"):
            self.assertIn(fragment, self.job)
        self.assertEqual(value(self.job, "GAMEINPUT_VERSION", 6), "'4.1.327'")
        self.assertRegex(value(self.job, "GAMEINPUT_NUPKG_SHA256", 6), r"^'[0-9a-f]{64}'$")
        self.assertIn("https://api.nuget.org/v3-flatcontainer/microsoft.gameinput/", self.job)
        self.assertEqual(re.findall(r"https?://[^/\s\"']+", self.job), ["https://api.nuget.org"])
        self.assertLess(self.job.index("Get-FileHash -Algorithm SHA256"), self.job.index("Expand-Archive"))
        self.assertLess(self.job.index("throw \"Microsoft.GameInput"), self.job.index("Expand-Archive"))
        self.assertLess(self.job.index("Expand-Archive"), self.job.index("cmake --preset release"))
        self.assertIn("4.1.327", (ROOT / "cmake/gameinput.cmake").read_text(encoding="utf-8"))


class PolicyTimingResult(unittest.TextTestResult):
    def startTest(self, test):
        self.case_started = time.perf_counter()
        super().startTest(test)

    def stopTest(self, test):
        super().stopTest(test)
        self.stream.writeln(f"  {test.id()}: {time.perf_counter() - self.case_started:.3f}s")


def policy_main(argv=None):
    # With no partition, retain unittest's complete CLI and discovery semantics.
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--partition", choices=POLICY_PARTITIONS, action="append")
    parser.add_argument("--list-tests", action="store_true")
    parser.add_argument("--case-workers", choices=("1", "2"), action="append")
    args, remaining = parser.parse_known_args(argv)
    if args.case_workers is not None:
        route_partition = POLICY_CASE_PARTITIONS.get(
            POLICY_ROUTE_CASE, POLICY_CLASS_PARTITIONS["WorkflowDraftPolicyTests"])
        if len(args.case_workers) != 1 or args.partition != [route_partition]:
            parser.error("one --case-workers option requires the route-grid partition " + route_partition)
    if args.partition is None:
        if args.list_tests:
            parser.error("--list-tests requires --partition")
        unittest.main(argv=[sys.argv[0], *remaining])
        return 0
    if len(args.partition) != 1 or remaining:
        parser.error("one partition is required, without unittest selectors")
    try:
        suite = policy_partition_suite(unittest.TestLoader(), sys.modules[__name__], args.partition[0])
    except ValueError as error:
        parser.error(str(error))
    if args.list_tests:
        for case in policy_cases(suite):
            print(case.id())
        return 0
    for case in policy_cases(suite):
        if f"{type(case).__name__}.{case._testMethodName}" == POLICY_ROUTE_CASE:
            case.route_case_workers = int(args.case_workers[0]) if args.case_workers else 1
    result = unittest.TextTestRunner(verbosity=2, resultclass=PolicyTimingResult).run(suite)
    return int(not result.wasSuccessful())


class WorkflowPartitionSelectionTests(unittest.TestCase):
    def test_cli_partition_listing_ignores_shared_unittest_filters(self):
        module = sys.modules[__name__]
        with patch.object(unittest.defaultTestLoader, "testNamePatterns", ["*does_not_exist*"]):
            for partition in POLICY_PARTITIONS:
                with self.subTest(partition=partition), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                    self.assertEqual(policy_main(["--partition", partition, "--list-tests"]), 0)
                    expected = policy_partition_suite(unittest.TestLoader(), module, partition)
                    self.assertEqual(output.getvalue().splitlines(), [case.id() for case in policy_cases(expected)])

    @staticmethod
    def route_fixture(directory, index, script="print('complete')"):
        summary = (Path(directory) / f"summary-{index}").as_posix()
        return PolicyRouteCase((str(index),), True,
                               (sys.executable, "-I", "-B", "-c", script, str(index), directory),
                               directory, tuple(dict(os.environ, GITHUB_STEP_SUMMARY=summary,
                                                     POLICY_CASE=str(index)).items()))

    def test_route_window_overlaps_owned_children_with_bounded_ordered_consumption(self):
        script = textwrap.dedent('''
            import os, sys, time
            from pathlib import Path
            index, root = sys.argv[1], Path(sys.argv[2])
            def await_file(name):
                deadline = time.monotonic() + 5
                while not (root / name).exists():
                    if time.monotonic() >= deadline:
                        raise TimeoutError(name)
                    time.sleep(.005)
            summary = Path(os.environ['GITHUB_STEP_SUMMARY'])
            assert not summary.exists()
            summary.write_text(os.environ['POLICY_CASE'], encoding='utf-8')
            if index == '0':
                (root / 'first-ready').write_text('ready', encoding='utf-8')
                await_file('second-done')
            elif index == '1':
                await_file('first-ready')
                (root / 'second-done').write_text('done', encoding='utf-8')
            print(index)
        ''')
        generated = []
        with tempfile.TemporaryDirectory() as directory:
            def cases():
                for index in range(4):
                    generated.append(index)
                    yield self.route_fixture(directory, index, script)
            with closing(policy_route_results(cases(), 2)) as results:
                first, future = next(results)
                self.assertEqual(generated, [0, 1])
                self.assertEqual(first.parameters, ("0",))
                process = future.result()
                self.assertEqual(process.returncode, 0, process.stderr)
                self.assertTrue((Path(directory) / 'second-done').is_file())
                outputs = [process.stdout.strip()]
                for index, (case, future) in enumerate(results, 1):
                    self.assertEqual(len(generated), min(index + 2, 4))
                    self.assertEqual(case.parameters, (str(index),))
                    process = future.result()
                    self.assertEqual(process.returncode, 0, process.stderr)
                    outputs.append(process.stdout.strip())
            self.assertEqual(outputs, ["0", "1", "2", "3"])
            self.assertEqual([(Path(directory) / f"summary-{index}").read_text(encoding="utf-8") for index in range(4)],
                             ["0", "1", "2", "3"])
            self.assertEqual(len({dict(self.route_fixture(directory, index).environment)["GITHUB_STEP_SUMMARY"]
                                  for index in range(4)}), 4)

    def test_actual_route_descriptors_isolate_summary_environment_and_working_directory(self):
        descriptors = []
        collect = policy_route_results
        def sample(cases, workers):
            current = list(islice(cases, 2))
            descriptors.extend(current)
            yield from collect(current, workers)
        case = WorkflowDraftPolicyTests("test_native_aggregates_preserve_route_checks")
        case.workflows = {filename: (ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
                          for filename in (*GUARDED, "windows-build.yml")}
        case.route_case_workers = 2
        environment = dict(os.environ)
        cwd = Path.cwd()
        result = unittest.TestResult()
        with patch.object(sys.modules[__name__], "policy_route_results", side_effect=sample):
            case.run(result)
        self.assertEqual(result.errors, [], result.errors)
        self.assertEqual(result.failures, [], result.failures)
        self.assertEqual(len(descriptors), 6)
        summaries = [Path(dict(item.environment)["GITHUB_STEP_SUMMARY"]) for item in descriptors]
        self.assertEqual(len(set(summaries)), 6)
        self.assertEqual(len({path.parent for path in summaries}), 1)
        self.assertTrue(all(path.is_absolute() for path in summaries))
        self.assertFalse(summaries[0].parent.exists())
        self.assertTrue(all(item.cwd == str(ROOT) for item in descriptors))
        self.assertEqual(dict(os.environ), environment)
        self.assertEqual(Path.cwd(), cwd)
        for item in descriptors:
            self.assertIsInstance(item.environment, tuple)
            self.assertIsInstance(item.command, tuple)
            with self.assertRaises(AttributeError):
                item.cwd = "changed"

    def test_route_serial_path_empty_rosters_and_invalid_bounds(self):
        for workers in (1, 2):
            self.assertEqual(list(policy_route_results((), workers)), [])
        for workers in (0, -1, 3, 504, True, None, "2", 2.0):
            with self.subTest(workers=workers), self.assertRaises(ValueError):
                list(policy_route_results((), workers))
        generated = []
        with tempfile.TemporaryDirectory() as directory:
            def cases():
                for index in range(3):
                    generated.append(index)
                    yield self.route_fixture(directory, index)
            with patch.object(sys.modules[__name__], "ThreadPoolExecutor", side_effect=AssertionError("serial executor")):
                with closing(policy_route_results(cases(), 1)) as results:
                    for index, (case, future) in enumerate(results):
                        self.assertEqual(generated, list(range(index + 1)))
                        self.assertEqual(case.parameters, (str(index),))
                        self.assertEqual(future.result().returncode, 0)

    def test_route_subtests_keep_exit_exception_identity_and_later_case_coverage(self):
        import threading
        reporting_thread = threading.get_ident()
        seen = []
        errors = []
        def launch(case):
            return subprocess.run(
                case.command, cwd=case.cwd, env=dict(case.environment),
                capture_output=True, text=True, encoding="utf-8",
                # short-wait: the sleeping child must raise TimeoutExpired for the reporter
                timeout=.2 if case.parameters == ("2",) else HANG_GUARD_SECONDS)
        for workers in (1, 2):
            with self.subTest(workers=workers), tempfile.TemporaryDirectory() as directory:
                cases = [self.route_fixture(directory, 0, "import sys; print('refused'); sys.exit(7)"),
                         self.route_fixture(directory, 1),
                         self.route_fixture(directory, 2, "import time; time.sleep(30)"),
                         self.route_fixture(directory, 3)]
                cases[1] = cases[1]._replace(command=(str(Path(directory) / "missing-executable"),))
                seen.clear()
                errors.clear()
                class ExercisesSubtests(unittest.TestCase):
                    def runTest(inner):
                        with closing(policy_route_results(cases, workers)) as results:
                            for case, future in results:
                                with inner.subTest(case=case.parameters):
                                    seen.append((case.parameters[0], threading.get_ident()))
                                    try:
                                        process = future.result()
                                    except Exception as error:
                                        errors.append((error, future.exception()))
                                        raise
                                    inner.assertEqual(process.returncode, 0, process.stdout + process.stderr)
                result = unittest.TestResult()
                with patch.object(sys.modules[__name__], "policy_run_route_case", side_effect=launch):
                    ExercisesSubtests().run(result)
                self.assertEqual(seen, [(str(index), reporting_thread) for index in range(4)])
                self.assertEqual(len(result.failures), 1, result.failures)
                self.assertEqual(len(result.errors), 2, result.errors)
                self.assertIsInstance(errors[0][0], FileNotFoundError)
                self.assertIsInstance(errors[1][0], subprocess.TimeoutExpired)
                self.assertEqual(errors[1][0].cmd, cases[2].command)
                for original, transported in errors:
                    self.assertIs(original, transported)

    def test_route_close_and_descriptor_failure_drain_owned_children(self):
        from queue import Queue
        completed = Queue()
        launch = policy_run_route_case
        def record(case):
            process = launch(case)
            completed.put((case.parameters, process.returncode))
            return process
        for broken in (False, True):
            with self.subTest(broken=broken), tempfile.TemporaryDirectory() as directory:
                def cases():
                    yield self.route_fixture(directory, 0)
                    yield self.route_fixture(directory, 1)
                    if broken:
                        raise OSError("descriptor input unavailable")
                with patch.object(sys.modules[__name__], "policy_run_route_case", side_effect=record):
                    with closing(policy_route_results(cases(), 2)) as results:
                        _, future = next(results)
                        self.assertEqual(future.result().returncode, 0)
                        if broken:
                            with self.assertRaisesRegex(OSError, "descriptor input unavailable"):
                                next(results)
                self.assertCountEqual([completed.get_nowait(), completed.get_nowait()],
                                      [(("0",), 0), (("1",), 0)])
                self.assertTrue(completed.empty())

    def test_case_workers_are_local_to_selected_route_case_and_listing_is_inert(self):
        partition = POLICY_CASE_PARTITIONS[POLICY_ROUTE_CASE]
        for option, expected in (([], 1), (["--case-workers", "1"], 1), (["--case-workers", "2"], 2)):
            case = WorkflowDraftPolicyTests("test_native_aggregates_preserve_route_checks")
            other = WorkflowDraftPolicyTests("test_ready_and_draft_transitions_trigger_existing_pr_routes")
            suite = unittest.TestSuite([case, other])
            with patch.object(sys.modules[__name__], "policy_partition_suite", return_value=suite), patch.object(
                    unittest, "TextTestRunner") as runner:
                runner.return_value.run.return_value.wasSuccessful.return_value = True
                self.assertEqual(policy_main(["--partition", partition, *option]), 0)
                self.assertEqual(case.route_case_workers, expected)
                self.assertFalse(hasattr(other, "route_case_workers"))
                runner.return_value.run.assert_called_once_with(suite)
        self.assertFalse(hasattr(WorkflowDraftPolicyTests("test_native_aggregates_preserve_route_checks"),
                                 "route_case_workers"))
        with patch.object(unittest, "TextTestRunner") as runner, patch.object(
                sys.modules[__name__], "policy_run_route_case") as launch, patch.object(
                sys, "stdout", new_callable=io.StringIO) as output:
            self.assertEqual(policy_main(["--partition", partition, "--case-workers", "2", "--list-tests"]), 0)
            self.assertIn("test_native_aggregates_preserve_route_checks", output.getvalue())
            runner.assert_not_called()
            launch.assert_not_called()

    def test_case_workers_follow_route_case_partition_including_class_default(self):
        class_partition = POLICY_CLASS_PARTITIONS["WorkflowDraftPolicyTests"]
        for partition in (class_partition, "8", "9"):
            dedicated = dict(POLICY_CASE_PARTITIONS)
            if partition == class_partition:
                dedicated.pop(POLICY_ROUTE_CASE)
            else:
                dedicated[POLICY_ROUTE_CASE] = partition
            with self.subTest(partition=partition), patch.dict(POLICY_CASE_PARTITIONS, dedicated, clear=True):
                case = WorkflowDraftPolicyTests("test_native_aggregates_preserve_route_checks")
                suite = unittest.TestSuite([case])
                with patch.object(sys.modules[__name__], "policy_partition_suite", return_value=suite), patch.object(
                        unittest, "TextTestRunner") as runner:
                    runner.return_value.run.return_value.wasSuccessful.return_value = True
                    self.assertEqual(policy_main(["--partition", partition, "--case-workers", "2"]), 0)
                    self.assertEqual(case.route_case_workers, 2)
                    runner.return_value.run.assert_called_once_with(suite)
                for other in POLICY_PARTITIONS:
                    if other == partition:
                        continue
                    with self.subTest(other=other), patch.object(
                            sys.modules[__name__], "policy_partition_suite") as select, patch.object(
                            sys, "stderr", new_callable=io.StringIO) as output, self.assertRaises(SystemExit) as error:
                        policy_main(["--partition", other, "--case-workers", "2"])
                    self.assertEqual(error.exception.code, 2)
                    self.assertIn("requires the route-grid partition " + partition, output.getvalue())
                    select.assert_not_called()

    def test_case_worker_cli_refuses_invalid_duplicate_and_unreserved_options(self):
        partition = POLICY_CASE_PARTITIONS[POLICY_ROUTE_CASE]
        invalid = [["--partition", partition, "--case-workers", value]
                   for value in ("0", "3", "-1", "1.0", "nan", "inf", "01", "02", "", "2" * 5000)]
        invalid += [["--partition", partition, "--case-workers"],
                    ["--partition", partition, "--case-workers", "2", "--case-workers", "2"],
                    ["--partition", partition, "--case-workers", "1", "--case-workers", "2"],
                    ["--case-workers", "2"], ["--case-workers", "1"],
                    ["--partition", partition, "--partition", partition, "--case-workers", "2"],
                    ["--partition", partition, "--case-workers", "2", "WorkflowDraftPolicyTests"]]
        invalid += [["--partition", other, "--case-workers", workers]
                    for other in POLICY_PARTITIONS if other != partition for workers in ("1", "2")]
        with patch.object(unittest, "main") as direct, patch.object(
                sys.modules[__name__], "policy_partition_suite") as select:
            for argv in invalid:
                with self.subTest(argv=argv), patch.object(sys, "stderr", new_callable=io.StringIO), self.assertRaises(SystemExit) as error:
                    policy_main(argv)
                self.assertEqual(error.exception.code, 2)
            direct.assert_not_called()
            select.assert_not_called()

    def test_existing_roster_is_retained(self):
        expected = {
            "WorkflowPublishedReleasePolicyTests": (
                "test_verification_runs_only_after_publication",
                "test_runner_admission_is_trusted_and_resolved",
                "test_permissions_pins_and_shell_input_boundaries",
                "test_failed_verification_retains_report_and_release_mode",
                "test_admission_truth_table_refuses_untrusted_or_empty_targets",
                "test_embedded_scripts_parse_without_executing_commands",
                "test_verifier_mode_and_failures_follow_the_actual_shell_step",
            ),
            "WorkflowShellTests": (
                "test_windows_candidates_prefer_git_over_wsl_for_all_git_layouts",
                "test_active_msys_keeps_its_path_shell_and_deduplicates_git_siblings",
                "test_lookup_excludes_empty_and_relative_path_entries_and_cwd_results",
                "test_native_windows_resolution_uses_absolute_git_path_as_one_argument",
                "test_windows_rejects_wsl_collision_and_tries_git_siblings",
                "test_posix_lookup_preserves_path_selection_and_does_not_query_git",
                "test_overrides_require_absolute_regular_executable_files_without_fallback",
                "test_probe_refuses_partial_output_wsl_errors_deadline_and_unusable_binaries",
                "test_probe_does_not_run_inherited_shell_startup_hooks",
                "test_resolved_bash_executes_literal_arguments_cwd_crlf_and_exit_status",
            ),
            "WorkflowShellDiagnosticTests": (
                "test_failure_reports_actual_absolute_discovery_and_allowlisted_platform_context",
                "test_nested_discovery_keeps_failure_observations_isolated",
                "test_windows_failure_retains_discovery_order_drive_paths_and_probe_budget",
                "test_validation_failures_name_the_last_stage_without_extra_checks_or_fallback",
                "test_validation_exceptions_report_stage_and_codes_without_exception_payload",
                "test_probe_refusals_preserve_raw_bytes_returncode_and_resolved_path",
                "test_launch_and_deadline_failures_report_codes_and_available_partial_bytes",
                "test_failure_bounds_apply_before_formatting_all_context_candidates_and_output",
                "test_success_stays_silent_after_failed_probe_and_keeps_exact_success_contract",
                "test_actual_probe_distinguishes_empty_bash_version_on_both_platform_branches",
                "test_actual_windows_guard_reports_empty_and_non_msys_intrinsics",
                "test_actual_refusal_observes_changed_decoded_quotes_without_evaluating_command",
                "test_actual_probe_success_retains_only_exact_magic_on_both_platform_branches",
                "test_actual_windows_probe_accepts_legacy_msys_and_documented_cygwin",
                "test_actual_windows_probe_refuses_other_identities_despite_msystem",
                "test_actual_documented_cygwin_identity_still_refuses_empty_bash_version",
                "test_actual_abort_without_guard_observations_leaves_body_stage_unknown",
                "test_actual_guard_observation_write_failures_never_reach_success_magic",
                "test_actual_guard_observations_filter_hooks_and_do_not_dump_environment",
                "test_actual_guard_observations_bound_intrinsics_and_decoded_command_and_escape_controls",
                "test_byte_observation_keeps_display_bound_before_formatting_and_retains_command_tail",
                "test_refusal_observations_cannot_make_unknown_output_or_guard_status_successful",
            ),
            "WorkflowExpressionPolicyTests": (
                "test_status_functions_are_only_used_in_if_values",
                "test_status_expression_contexts",
            ),
            "WorkflowDraftPolicyTests": (
                "test_ready_and_draft_transitions_trigger_existing_pr_routes",
                "test_guard_runs_first_under_existing_check_name_without_draft_job_skip",
                "test_actual_guard_script_rejects_drafts_but_allows_ready_and_non_pr_events",
                "test_failed_guard_cannot_be_bypassed_by_build_or_evidence_steps",
                "test_unconditional_always_on_shard_build_fails_draft_policy",
                "test_other_heavy_jobs_still_skip_drafts_and_keep_routed_skips",
                "test_asan_matrix_and_aggregate_preserve_limits_coverage_and_evidence",
                "test_native_matrices_aggregates_limits_and_full_qualification_route",
                "test_native_cache_writers_and_attempt_specific_retained_evidence",
                "test_gcc_preserves_prefab_netsoak_packaging_and_diagnostics",
                "test_acceptance_execution_uses_verified_union_and_retains_networking_evidence",
                "test_ci_and_asan_bash_scripts_parse_without_executing_native_commands",
                "test_asan_aggregate_requires_inventory_floor_after_merge",
                "test_asan_aggregate_accepts_stronger_inventory_checks_after_merge",
                "test_asan_aggregate_rejects_removed_or_replaced_required_tests",
                "test_asan_aggregate_rejects_invalid_inventory_and_coverage_commands",
                "test_asan_aggregate_only_rerun_downloads_all_original_shards",
                "test_asan_single_shard_rerun_downloads_latest_and_unchanged_shards",
                "test_asan_rerun_evidence_retained_for_full_30_day_window",
                "test_aggregate_status_conditions_use_valid_contexts",
                "test_aggregates_cancel_at_each_phase_and_fail_invalid_dependencies",
                "test_asan_aggregate_accepts_only_success_or_the_original_path_skip",
                "test_native_aggregates_refuse_invalid_dependencies_before_the_route_gate",
                "test_ucrt_cache_guards_keep_saves_on_trusted_pushes_and_bypass_captures",
                "test_concurrency_keeps_pr_cancellation_and_batches_only_devel_pushes",
                "test_policy_suite_is_part_of_cheap_inventory_check",
                "test_freeze_audit_comment_is_identical_in_every_workflow",
            ),
            "WorkflowRequiredAggregatePolicyTests": (
                "test_required_aggregates_cancel_running_jobs_but_fail_cancelled_dependencies",
                "test_required_aggregate_graph_rejects_cancellation_regressions",
            ),
            "WorkflowUcrtClassifierPolicyTests": (
                "test_ucrt_route_seeds_devel_and_preserves_other_event_and_path_guards",
            ),
            "WorkflowBaseEditPolicyTests": (
                "test_pull_request_types_exclude_edited",
                "test_required_context_job_names_are_literal_and_produced_on_pull_requests",
                "test_metadata_edit_concurrency_is_unique_and_cannot_cancel_validation",
            ),
            "WorkflowCacheCleanupPolicyTests": (
                "test_only_cache_writer_completions_trigger_serialized_cleanup",
                "test_completion_list_covers_every_cache_saving_workflow",
                "test_cleanup_filter_accepts_only_main_and_devel_push_completions",
            ),
            "WorkflowAttributionPolicyTests": (
                "test_only_input_changes_trigger_devel_pull_requests",
                "test_devel_pushes_also_cover_probe_build_definitions",
                "test_weekly_schedule_and_manual_dispatch_remain_available",
                "test_concurrency_separates_schedules_pushes_and_manual_runs",
                "test_revision_recording_handles_missing_pull_request_metadata",
            ),
        }
        module = sys.modules[__name__]
        for name, methods in expected.items():
            with self.subTest(test_class=name):
                self.assertLessEqual(set(methods), set(unittest.defaultTestLoader.getTestCaseNames(getattr(module, name))))
        # Historical baseline: future cases are covered by discovery below.
        self.assertEqual(sum(map(len, expected.values())), 82)

    def test_partitions_cover_discovered_old_and_new_cases_exactly_once(self):
        module = sys.modules[__name__]
        loader = unittest.TestLoader()
        complete = [case.id() for case in policy_cases(loader.loadTestsFromModule(module))]
        selected = []
        for partition in POLICY_PARTITIONS:
            cases = list(policy_cases(policy_partition_suite(loader, module, partition)))
            self.assertTrue(cases)
            selected.extend(case.id() for case in cases)
        self.assertEqual(len(selected), len(set(selected)))
        self.assertCountEqual(selected, complete)
        self.assertTrue(any("WorkflowPartitionSelectionTests." in name for name in selected))
        self.assertEqual(set(POLICY_CLASS_PARTITIONS),
                         {type(case).__name__ for case in policy_cases(loader.loadTestsFromModule(module))})
        # New methods in known classes enter the same exhaustive selection.
        class Extended(WorkflowShellTests):
            def test_added_case(self):
                pass
        Extended.__name__ = "WorkflowShellTests"
        extra = Extended("test_added_case")
        augmented = unittest.TestSuite([loader.loadTestsFromModule(module), extra])
        with patch.object(loader, "loadTestsFromModule", return_value=augmented):
            cases = list(policy_cases(policy_partition_suite(loader, module, "4")))
        self.assertIn(extra, cases)

    def test_selection_refuses_invalid_empty_duplicate_missing_and_unknown_rosters(self):
        module = sys.modules[__name__]
        loader = unittest.TestLoader()
        for invalid in ("", "-1", str(max(map(int, POLICY_PARTITIONS)) + 1), "01", f"0/{len(POLICY_PARTITIONS)}", None, 0):
            with self.subTest(partition=invalid), self.assertRaises(ValueError):
                policy_partition_suite(loader, module, invalid)
        complete = list(policy_cases(loader.loadTestsFromModule(module)))
        dedicated = next(case for case in complete if type(case).__name__ + "." + case._testMethodName in POLICY_CASE_PARTITIONS)
        class Unknown(unittest.TestCase):
            def test_unknown(self):
                pass
        for cases, partition, message in (
            ([], "0", "missing dedicated"),
            ([*complete, complete[0]], "0", "duplicate"),
            ([case for case in complete if case is not dedicated], "0", "missing dedicated"),
            ([*complete, Unknown("test_unknown")], "0", "unregistered"),
            ([case for case in complete if type(case).__name__ != "WorkflowShellTests"], "4", "empty"),
        ):
            with self.subTest(message=message), patch.object(loader, "loadTestsFromModule", return_value=unittest.TestSuite(cases)):
                with self.assertRaisesRegex(ValueError, message):
                    policy_partition_suite(loader, module, partition)

    def test_selection_refuses_unassigned_classes_and_invalid_mapping_targets(self):
        module = sys.modules[__name__]
        for mapping in (POLICY_CLASS_PARTITIONS, POLICY_CASE_PARTITIONS):
            for invalid in ("", str(max(map(int, POLICY_PARTITIONS)) + 1), "unknown", None, 0):
                with self.subTest(mapping=list(mapping), invalid=invalid), patch.dict(
                        mapping, {next(iter(mapping)): invalid}):
                    with self.assertRaisesRegex(ValueError, "invalid policy partition mapping"):
                        policy_partition_suite(unittest.TestLoader(), module, "0")
        for name in POLICY_CLASS_PARTITIONS:
            remaining = {key: value for key, value in POLICY_CLASS_PARTITIONS.items() if key != name}
            with self.subTest(missing_class=name), patch.dict(POLICY_CLASS_PARTITIONS, remaining, clear=True):
                with self.assertRaisesRegex(ValueError, "unregistered policy class: " + name):
                    policy_partition_suite(unittest.TestLoader(), module, "0")

    def test_remaining_behavioural_groups_have_separate_complete_partitions(self):
        module = sys.modules[__name__]
        groups = {
            "10": ("WorkflowRequiredAggregatePolicyTests", {
                "test_required_aggregates_cancel_running_jobs_but_fail_cancelled_dependencies",
                "test_required_aggregate_graph_rejects_cancellation_regressions",
                "test_required_aggregate_verdicts_run_after_failure_and_cancellation",
                "test_required_aggregate_verdict_policy_rejects_weakened_conditions",
                "test_required_aggregate_verdict_grid_keeps_bounded_launches_and_step_isolation",
            }),
            "11": ("WorkflowUcrtClassifierPolicyTests", {
                "test_ucrt_route_seeds_devel_and_preserves_other_event_and_path_guards",
                "test_routine_msvc_contracts_use_required_companion_with_shared_gating",
                "test_msvc_qualification_splits_native_and_python_under_unchanged_deadlines",
            }),
            "12": ("WorkflowUcrtClassifierPolicyTests", {
                "test_windows_intentional_skip_gate_uses_real_workflow_inputs_and_refuses_uncertainty",
            }),
        }
        for partition, (name, methods) in groups.items():
            with self.subTest(partition=partition):
                cases = list(policy_cases(policy_partition_suite(unittest.TestLoader(), module, partition)))
                self.assertEqual({type(case).__name__ for case in cases}, {name})
                self.assertLessEqual(methods, {case._testMethodName for case in cases})
                discovered = unittest.TestLoader().getTestCaseNames(getattr(module, name))
                expected = {method for method in discovered
                            if POLICY_CASE_PARTITIONS.get(name + "." + method,
                                                          POLICY_CLASS_PARTITIONS[name]) == partition}
                self.assertEqual({case._testMethodName for case in cases}, expected)

    def test_launch_heavy_cases_keep_individual_partitions(self):
        module = sys.modules[__name__]
        for partition, method in (
            ("1", "test_aggregates_cancel_at_each_phase_and_fail_invalid_dependencies"),
            ("2", "test_asan_aggregate_accepts_only_success_or_the_original_path_skip"),
            ("3", "test_ci_and_asan_bash_scripts_parse_without_executing_native_commands"),
            ("6", "test_actual_windows_probe_accepts_legacy_msys_and_documented_cygwin"),
            ("7", "test_actual_windows_probe_refuses_other_identities_despite_msystem"),
            ("8", "test_bootstrap_pins_full_events_main_prs_and_missing_or_invalid_outputs"),
            ("9", "test_native_aggregates_preserve_route_checks"),
            ("12", "test_windows_intentional_skip_gate_uses_real_workflow_inputs_and_refuses_uncertainty"),
            ("13", "test_active_and_successful_runs_are_reused"),
            ("14", "test_cut_accepts_only_the_closed_set_of_resume_decisions"),
            ("15", "test_failed_and_cancelled_runs_dispatch_and_watch_the_returned_id"),
            ("16", "test_helper_download_failure_refuses_before_any_decision"),
            ("17", "test_incomplete_release_lookup_refuses_to_dispatch"),
            ("18", "test_missing_run_dispatches_and_two_failures_then_success_recovers"),
            ("19", "test_partial_unknown_and_failed_api_data_never_publish"),
            ("20", "test_published_release_ignores_failed_runs"),
            ("21", "test_resume_is_deferred_once_so_devel_progress_cannot_starve"),
            ("22", "test_resume_sees_a_target_release_beyond_any_capped_listing"),
            ("23", "test_ubuntu_helper_uses_selected_interpreter_and_lf_output"),
            ("24", "test_retry_reuses_pushed_records_branch"),
            ("25", "test_smoke_evidence_requires_success_pass_and_valid_record"),
            ("33", "test_acceptance_execution_uses_verified_union_and_retains_networking_evidence"),
            ("34", "test_actual_guard_script_rejects_drafts_but_allows_ready_and_non_pr_events"),
            ("35", "test_asan_aggregate_refuses_failed_fast_lane_even_with_skipped_shards"),
            ("36", "test_base_controlled_workflow_trust_failure_paths"),
            ("37", "test_daily_windows_checkout_prerequisites_and_local_caches"),
            ("38", "test_inventory_floors_only_defer_the_reviewed_two_cases_in_every_profile"),
            ("39", "test_privileged_checkout_checker_selection_and_failures"),
            ("40", "test_windows_aggregates_expose_selected_python_to_bash_and_preserve_failures"),
            ("41", "test_windows_bash_configure_preserves_python_path_as_one_literal_argument"),
            ("42", "test_profile_source_checker_requires_complete_ordered_configuration"),
            ("43", "test_xvfb_owned_python_servers_do_not_reset_between_clients"),


        ):
            with self.subTest(partition=partition):
                cases = list(policy_cases(policy_partition_suite(unittest.TestLoader(), module, partition)))
                self.assertEqual([case._testMethodName for case in cases], [method])

    def test_cmake_registers_every_partition_once_with_unchanged_deadlines(self):
        self.assert_policy_registrations((ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8"))

    def assert_policy_registrations(self, cmake):
        registrations = re.findall(r"add_test\(\s*NAME ([\w]+)\s+COMMAND ([^)]*)\)", cmake)
        actual = [(name, " ".join(command.split())) for name, command in registrations
                  if "ci/test_workflow_policy.py" in command]
        expected = []
        for partition in POLICY_PARTITIONS:
            name = "WorkflowPolicyContract" + ("" if partition == "0" else "Part" + partition)
            expected.append((name, '\"${Python3_EXECUTABLE}\" -I -B '
                             '\"${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py\" --partition ' + partition
                             + (' --case-workers 2' if partition == POLICY_CASE_PARTITIONS[POLICY_ROUTE_CASE] else '')))
            properties = re.findall(r"set_tests_properties\(" + name + r"\s+PROPERTIES ([^)]*)\)", cmake)
            self.assertEqual([" ".join(item.split()) for item in properties], ['LABELS "ci;tools" TIMEOUT 30'
                             + (' PROCESSORS 2' if partition == POLICY_CASE_PARTITIONS[POLICY_ROUTE_CASE] else '')])
        self.assertCountEqual(actual, expected)
        self.assertEqual(len(actual), len(set(actual)))

    def test_registration_growth_and_removed_duplicate_or_misrouted_parts(self):
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        part = str(max(map(int, POLICY_PARTITIONS)) + 1)
        name = "WorkflowPolicyContractPart" + part
        extra = ('add_test(NAME ' + name + ' COMMAND "${Python3_EXECUTABLE}" -I -B '
                 '"${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition ' + part + ')\n'
                 'set_tests_properties(' + name + ' PROPERTIES LABELS "ci;tools" TIMEOUT 30)\n')
        # Evaluate the real routing declarations with one more dedicated case.
        # This fails if the partition universe is replaced by a fixed range.
        source = Path(__file__).read_text(encoding="utf-8")
        routing = source.split("POLICY_ROUTE_CASE =", 1)[1].split("def policy_cases", 1)[0]
        method = "test_added_partition_case"
        key = "WorkflowShellTests." + method
        routing = ("POLICY_ROUTE_CASE =" + routing).replace(
            "POLICY_CASE_PARTITIONS = {", "POLICY_CASE_PARTITIONS = {" + repr(key) + ": " + repr(part) + ",")
        namespace = {}
        exec(compile(routing, "policy routing", "exec"), namespace)
        self.assertEqual(set(namespace["POLICY_PARTITIONS"]), {*POLICY_PARTITIONS, part})
        with patch.object(WorkflowShellTests, method, lambda self: None, create=True), \
                patch.object(sys.modules[__name__], "POLICY_PARTITIONS", namespace["POLICY_PARTITIONS"]), \
                patch.dict(POLICY_CASE_PARTITIONS, {key: part}):
            cases = list(policy_cases(policy_partition_suite(unittest.TestLoader(), sys.modules[__name__], part)))
            self.assertEqual([case._testMethodName for case in cases], [method])
            self.assert_policy_registrations(cmake + extra)
            for changed in (cmake, cmake + extra + extra,
                            cmake + extra.replace("--partition " + part, "--partition 0")):
                with self.subTest(changed=changed[-len(extra):]), self.assertRaises(AssertionError):
                    self.assert_policy_registrations(changed)
        with patch.object(WorkflowRequiredAggregatePolicyTests, "test_added_case", lambda self: None, create=True):
            self.test_remaining_behavioural_groups_have_separate_complete_partitions()
        # Existing partitions may not disappear even if the total is unchanged.
        block = re.search(r'add_test\(\s*NAME WorkflowPolicyContractPart1\s+COMMAND [^)]*\)', cmake)[0]
        with self.assertRaises(AssertionError):
            self.assert_policy_registrations(cmake.replace(block, ""))

    def test_direct_workflow_discovery_and_path_routes_keep_complete_suite(self):
        import ci_paths
        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/ci/test_workflow_policy.py"), 1)
        commands = ci_paths.python_test_commands(ROOT)
        self.assertEqual(commands.count(("tools/ci/test_workflow_policy.py",)), 1)
        self.assertIn(("tools/ci/test_replay_source_contract.py",), commands)
        for path in ("tools/ci/test_workflow_policy.py", "tools/CMakeLists.txt"):
            self.assertTrue(ci_paths.needs_cpp(path))
        self.assertTrue(ci_paths.needs_python("tools/ci/test_workflow_policy.py"))
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        inventory = jobs(workflow)["public-tree"]
        self.assertRegex(inventory, r"(?m)^          python3 tools/ci/test_workflow_policy.py$")
        self.assertNotRegex(inventory, r"test_workflow_policy.py[^\n]*--partition")
        discovered = unittest.TestLoader().discover(str(ROOT / "tools/ci"), pattern="test_workflow_policy.py")
        expected = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
        discovered_cases = list(policy_cases(discovered))
        expected_cases = list(policy_cases(expected))
        def roster(cases):
            return [(type(case).__name__, case._testMethodName) for case in cases]
        self.assertCountEqual(roster(discovered_cases), roster(expected_cases))
        # Package imports can add several module components to unittest IDs.
        with patch.object(expected_cases[0], "id", return_value="qualified." + expected_cases[0].id()):
            self.assertCountEqual(roster(discovered_cases), roster(expected_cases))

    def test_cli_listing_and_refusals_use_actual_selection(self):
        for partition in POLICY_PARTITIONS:
            with self.subTest(partition=partition), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(policy_main(["--partition", partition, "--list-tests"]), 0)
                expected = policy_partition_suite(unittest.TestLoader(), sys.modules[__name__], partition)
                self.assertEqual(output.getvalue().splitlines(), [case.id() for case in policy_cases(expected)])
        for argv in (["--partition"], ["--partition", str(max(map(int, POLICY_PARTITIONS)) + 1)], ["--partition", "01"],
                     ["--partition", "0", "--partition", "1"], ["--list-tests"],
                     ["--partition", "0", "WorkflowShellTests"], ["--partition", "0", "--unknown"]):
            with self.subTest(argv=argv), patch.object(sys, "stderr", new_callable=io.StringIO), self.assertRaises(SystemExit) as error:
                policy_main(argv)
            self.assertEqual(error.exception.code, 2)
        with patch.object(unittest, "main") as run:
            self.assertEqual(policy_main([]), 0)
            run.assert_called_once_with(argv=[sys.argv[0]])

    def test_partition_runner_propagates_case_failure_and_reports_duration(self):
        class Fails(unittest.TestCase):
            def test_failure(self):
                self.fail("partition failure")
        suite = unittest.TestSuite([Fails("test_failure")])
        with patch.dict(os.environ, {}), patch.object(sys, "stderr", new_callable=io.StringIO) as output, patch.object(
                sys.modules[__name__], "policy_partition_suite", return_value=suite):
            self.assertEqual(policy_main(["--partition", "0"]), 1)
        self.assertIn("partition failure", output.getvalue())
        self.assertRegex(output.getvalue(), r"test_failure: [0-9]+\.[0-9]{3}s")
        timing = PolicyTimingResult(io.StringIO(), True, 2)
        with patch.object(time, "perf_counter", side_effect=OSError("timer unavailable")):
            with self.assertRaisesRegex(OSError, "timer unavailable"):
                timing.startTest(Fails("test_failure"))
        self.assertEqual(timing.testsRun, 0)

    def test_qualified_import_keeps_complete_partition_roster_and_listing(self):
        import importlib.util
        name = "policy_selection.qualified"
        spec = importlib.util.spec_from_file_location(name, Path(__file__))
        module = importlib.util.module_from_spec(spec)
        # Reuse the already vetted shell; this checks module/selection semantics.
        with patch.dict(sys.modules, {name: module}), patch.object(shell, "bash_executable", return_value=BASH):
            spec.loader.exec_module(module)
            complete = list(module.policy_cases(unittest.TestLoader().loadTestsFromModule(module)))
            selected = []
            for partition in module.POLICY_PARTITIONS:
                selected.extend(module.policy_cases(module.policy_partition_suite(unittest.TestLoader(), module, partition)))
            self.assertEqual(len(selected), len({case.id() for case in selected}))
            self.assertCountEqual([case.id() for case in selected], [case.id() for case in complete])
            expected = policy_cases(unittest.TestLoader().loadTestsFromModule(sys.modules[__name__]))
            self.assertCountEqual([(type(case).__name__, case._testMethodName) for case in complete],
                                  [(type(case).__name__, case._testMethodName) for case in expected])
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(module.policy_main(["--partition", "0", "--list-tests"]), 0)
            part_zero = module.policy_partition_suite(unittest.TestLoader(), module, "0")
            self.assertEqual(output.getvalue().splitlines(), [case.id() for case in module.policy_cases(part_zero)])


if __name__ == "__main__":
    raise SystemExit(policy_main())
