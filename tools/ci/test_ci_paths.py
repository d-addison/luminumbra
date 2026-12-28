"""Path gate coverage, rename safety, and standalone Python runner contracts."""

from pathlib import Path
from itertools import product
from concurrent.futures import Future
import ast
import contextlib
import io
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time
import tracemalloc
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import importlib.util

SPEC = importlib.util.spec_from_file_location("ci_paths", Path(__file__).with_name("ci_paths.py"))
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)
from ci_shell import bash_executable
import ctest_shards as shards

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS


ROOT = Path(__file__).resolve().parents[2]


BASH = bash_executable()


def run_block(workflow: str, step: str) -> str:
    section = workflow.split(f"      - name: {step}\n", 1)[1]
    lines = section.split("        run: |\n", 1)[1].splitlines()
    body = []
    for line in lines:
        if line and not line.startswith("          "):
            break
        body.append(line[10:])
    return "\n".join(body)


class PathGateTests(unittest.TestCase):
    def test_runner_regressions_are_registered_in_shared_lanes(self):
        suite = "tools/ci/test_ci_paths.py"
        self.assertEqual(gate.PYTHON_TESTS.count(suite), 1)
        self.assertIn((suite,), gate.python_test_commands(ROOT))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        methods = re.search(r"foreach\(test_method IN ITEMS\s+"
                            r"(interrupt_at_report_flush_publishes_each_result_once.*?)\)",
                            cmake, re.S)
        self.assertIsNotNone(methods)
        self.assertCountEqual(methods.group(1).split(), (
            "interrupt_at_report_flush_publishes_each_result_once",
            "report_write_failure_restores_interrupt_handler",
            "buffer_conversion_holds_at_most_two_payload_copies",
            "buffer_conversion_preserves_utf8_and_replaces_partial_data"))
        self.assertIn('"${CMAKE_SOURCE_DIR}/' + suite + '" PythonTestsRunnerTests.test_${test_method}', cmake)
        self.assertIn("set_tests_properties(CiPythonRunner_${test_method} PROPERTIES TIMEOUT 30)", cmake)

    def test_native_contract_suites_scheduled_once(self):
        roster = gate.NATIVE_CONTRACT_TESTS
        self.assertEqual(len(roster), 18)
        self.assertEqual(len(set(roster)), len(roster))
        self.assertTrue(all(re.fullmatch(r"tools/qualify/test_native_[a-z_]+\.py", name) for name in roster))
        # Every present suite is its own command, exactly once, on the one shared path.
        commands = gate.python_test_commands(ROOT)
        scheduled = [command[0] for command in commands]
        for name in roster:
            if (ROOT / name).is_file():
                self.assertEqual(scheduled.count(name), 1, name)
                self.assertIn((name,), commands)
            else:
                self.assertNotIn(name, scheduled)
        self.assertEqual(gate.native_contract_roster(ROOT)["duplicated"], [])
        self.assertEqual(gate.native_contract_roster(ROOT)["unlisted"], [])
        # Both workflow lanes reach the roster only through the shared command.
        for workflow, needle in ((".github/workflows/ci.yml", "tools/ci/ci_paths.py python-tests"),
                                 (".github/workflows/windows-build.yml", "tools/ci/ci_paths.py python-tests")):
            text = (ROOT / workflow).read_text(encoding="utf-8")
            self.assertIn(needle, text, workflow)
            self.assertNotIn("test_native_", text, workflow)
        # An omitted, a twice-scheduled and an unlisted file are each detected.
        full = [(name,) for name in roster]
        self.assertEqual(gate.native_contract_roster(ROOT, full), {"missing": [], "duplicated": [], "unlisted": []})
        omitted = [command for command in full if command != (roster[0],)]
        self.assertEqual(gate.native_contract_roster(ROOT, omitted)["missing"], [roster[0]])
        twice = full + [(roster[1],)]
        self.assertEqual(gate.native_contract_roster(ROOT, twice)["duplicated"], [roster[1]])
        stray = full + [("tools/qualify/test_native_extra.py",)]
        self.assertEqual(gate.native_contract_roster(ROOT, stray)["unlisted"],
                         ["tools/qualify/test_native_extra.py"])
        # The finite list does not widen: an unknown native-looking file is still unrunnable.
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            (root / "tools/qualify").mkdir(parents=True)
            for name in (roster[0], "tools/qualify/test_native_unlisted.py"):
                (root / name).write_text("pass\n", encoding="utf-8")
            self.assertEqual(gate.unrunnable_python_tests(root), ["tools/qualify/test_native_unlisted.py"])
            self.assertEqual(gate.native_contract_commands(root), [(roster[0],)])

    def test_glad_reproducible_contract_is_registered_and_routed(self):
        suite = "tools/ci/test_glad_reproducible.py"
        self.assertEqual(gate.PYTHON_TESTS.count(suite), 1)
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "vendor/CMakeLists.txt"):
            self.assertTrue(gate.needs_python(path), path)
            self.assertTrue(gate.needs_cpp(path), path)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME GladReproducibleContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/' + suite + ')', cmake)
        self.assertIn('set_tests_properties(GladReproducibleContract PROPERTIES TIMEOUT 30)', cmake)

    def test_packaging_policy_inputs_select_the_contract(self):
        suite = "tools/release/test_packaging_policy.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "tools/release/packaging_policy.json", "CMakeLists.txt",
                     "docs/v1-compatibility-charter.md", "docs/v1-release-candidate-process.md",
                     "docs/index.md", ".github/workflows/release.yml",
                     ".github/workflows/verify-release.yml", "tools/release/verify_release.py",
                     "src/luminumbra_common/core/SystemConfig.cpp",
                     "src/luminumbra_common/world/GameSession.cpp",
                     "src/luminumbra_client/rendering/ProgramBinaryCache.cpp"):
            self.assertTrue(gate.needs_python(path), path)
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME PackagingPolicyContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      '"${CMAKE_CURRENT_SOURCE_DIR}/release/test_packaging_policy.py")',
                      " ".join(cmake.split()))

    def test_previously_unregistered_suites_have_standalone_commands(self):
        for path in ("test/static_preview/test_runtime_closure.py",
                     "test/tools/test_region_authority_wiring.py",
                     "tools/blender/authoring/probes/test_probes.py"):
            with self.subTest(path=path):
                self.assertIn((path,), gate.python_test_commands(ROOT))

    def test_every_tracked_python_test_has_a_runner(self):
        self.assertEqual(gate.unrunnable_python_tests(ROOT), [])

    def test_runner_inventory_rejects_comments_and_unrelated_basenames(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "test").mkdir()
            (root / "test/CMakeLists.txt").write_text(
                '# test/new/test_missing.py\nadd_test(NAME Other COMMAND python '
                '${CMAKE_SOURCE_DIR}/other/test_missing.py)\n', encoding="utf-8")
            (root / ".github/workflows").mkdir(parents=True)
            workflow = root / ".github/workflows/check.yml"
            workflow.write_text('jobs:\n  tests:\n    steps:\n      - run: echo test/new/test_missing.py\n',
                                encoding="utf-8")
            paths = ["test/new/test_missing.py", "test/empty/test_none.py"]
            with patch.object(gate, "tracked_paths", return_value=paths), \
                    patch.object(gate, "PYTHON_TESTS", ()), \
                    patch.object(gate, "PYTHON_SELF_CHECKS", {}):
                self.assertEqual(gate.unrunnable_python_tests(root), paths)
                workflow.write_text('jobs:\n  tests:\n    steps:\n'
                                    '      - run: python -B -m unittest discover -s test/new -v\n',
                                    encoding="utf-8")
                self.assertEqual(gate.unrunnable_python_tests(root), paths[1:])
                (root / "test/CMakeLists.txt").write_text(
                    'add_test(NAME Real COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                    ' "${CMAKE_SOURCE_DIR}/test/empty/test_none.py")\n', encoding="utf-8")
                self.assertEqual(gate.unrunnable_python_tests(root), [])

    def test_runner_inventory_only_counts_executed_scripts_and_discovered_packages(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "test").mkdir()
            (root / ".github/workflows").mkdir(parents=True)
            workflow = root / ".github/workflows/check.yaml"
            paths = ["test/test_missing.py", "test/nested/test_missing.py"]
            with patch.object(gate, "tracked_paths", return_value=paths), \
                    patch.object(gate, "PYTHON_TESTS", ()), \
                    patch.object(gate, "PYTHON_SELF_CHECKS", {}):
                for command in ("echo test/test_missing.py", "python tool.py test/test_missing.py",
                                "python -m unrelated test/test_missing.py",
                                "python -m unittest discover -s test -p check_*.py",
                                "python 'unterminated"):
                    workflow.write_text("jobs:\n  tests:\n    steps:\n      - run: " + command + "\n",
                                        encoding="utf-8")
                    self.assertEqual(gate.unrunnable_python_tests(root), paths, command)
                workflow.write_text("jobs:\n  tests:\n    steps:\n"
                                    "      - run: |\n          python -I -B test/test_missing.py\n",
                                    encoding="utf-8")
                self.assertEqual(gate.unrunnable_python_tests(root), paths[1:])
                workflow.write_text("jobs:\n  tests:\n    steps:\n"
                                    "      - run: python -m unittest discover -s test\n", encoding="utf-8")
                self.assertEqual(gate.unrunnable_python_tests(root), paths[1:])
                paths.append("test/nested/__init__.py")
                self.assertEqual(gate.unrunnable_python_tests(root), [])
                workflow.unlink()
                (root / "test/CMakeLists.txt").write_text(
                    "add_test(NAME Other COMMAND python tool.py test/test_missing.py)\n", encoding="utf-8")
                self.assertEqual(gate.unrunnable_python_tests(root), paths[:2])

    def test_runner_command_options_and_incomplete_commands(self):
        for argv in ([], ["echo", "test/test_missing.py"], ["python"],
                     ["python", "-c", "test/test_missing.py"],
                     ["python", "-m", "unittest", "discover", "-s"],
                     ["python", "-m", "unittest", "discover", "-p"],
                     ["python", "-X"], ["python", "--"],
                     ["python", "--help", "test/test_missing.py"],
                     ["python", "--version", "test/test_missing.py"],
                     ["python", "--unknown", "test/test_missing.py"],
                     ["python", "-m", "unittest", "discover", "--help"]):
            self.assertEqual(gate._python_runner(argv), (set(), []), argv)
        self.assertEqual(gate._python_runner(
            ["python3.10", "-I", "-B", "-W", "error", "-X", "utf8", "test/test_present.py"]),
            ({"test/test_present.py"}, []))
        self.assertEqual(gate._workflow_run_lines(
            "steps:\n  - run: |-\n      python test/test_present.py\n"
            "    env:\n      VALUE: python test/test_missing.py\n"), ["python test/test_present.py"])

    def test_runner_inventory_honors_workflow_scalars_and_cmake_block_comments(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "test").mkdir()
            (root / ".github/workflows").mkdir(parents=True)
            workflow = root / ".github/workflows/check.yml"
            paths = ["test/test_present.py"]
            with patch.object(gate, "tracked_paths", return_value=paths), \
                    patch.object(gate, "PYTHON_TESTS", ()), \
                    patch.object(gate, "PYTHON_SELF_CHECKS", {}):
                for scalar in ("'python -I -B test/test_present.py'", '"python -B test/test_present.py"',
                               ">-\n          python -I\n          -B test/test_present.py",
                               "|+\n          python -B test/test_present.py"):
                    with self.subTest(scalar=scalar):
                        workflow.write_text("jobs:\n  tests:\n    steps:\n      - run: " + scalar + "\n",
                                            encoding="utf-8")
                        self.assertEqual(gate.unrunnable_python_tests(root), [])
                workflow.unlink()
                for delimiter in ("", "="):
                    (root / "test/CMakeLists.txt").write_text(
                        "#[" + delimiter + "[\nadd_test(NAME Comment COMMAND python test/test_present.py)\n]" +
                        delimiter + "]\n", encoding="utf-8")
                    self.assertEqual(gate.unrunnable_python_tests(root), paths)

    def test_relative_include_check_is_registered_and_routed(self):
        suite = "tools/ci/test_check_relative_includes.py"
        checker = "tools/ci/check_relative_includes.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        self.assertIn(checker, gate.PYTHON_MODULES)
        for path in (suite, checker):
            self.assertTrue(gate.needs_python(path))
            self.assertTrue(gate.needs_cpp(path))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME RelativeIncludeContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/' + suite + ')', cmake)
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn(f"run: python3 -I -B {checker} --root .", workflow)

    def test_python_text_encoding_ratchet_is_registered_and_routed(self):
        suite = "tools/ci/test_check_python_text_encoding.py"
        self.assertEqual(gate.PYTHON_TESTS.count(suite), 1)
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "tools/ci/check_python_text_encoding.py",
                     "tools/ci/python_text_encoding_baseline.json"):
            self.assertTrue(gate.needs_python(path))
            self.assertTrue(gate.needs_cpp(path))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME PythonTextEncodingContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/' + suite + ')', cmake)
        self.assertIn('set_tests_properties(PythonTextEncodingContract PROPERTIES TIMEOUT 120)', cmake)
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn('python3 -B tools/ci/ci_paths.py python-tests', workflow)

    def test_visual_critique_suites_are_registered_as_separate_commands(self):
        paths = ("tools/test_visual_critique.py", "tools/test_visual_critique_gate.py",
                 "tools/test_capture_repetition.py")
        self.assertEqual(gate.PYTHON_SELF_CHECKS["tools/visual_critique.py"], paths)
        self.assertEqual(gate.PYTHON_SELF_CHECKS[paths[1]], (paths[1],))
        commands = gate.python_test_commands(ROOT)
        for path in paths:
            self.assertEqual(gate.PYTHON_TESTS.count(path), 1)
            self.assertEqual(commands.count((path,)), 1)
            self.assertIn(path, gate.CI_ENTRYPOINTS)
        self.assertNotIn(paths, commands)
        with patch.object(gate, "PYTHON_TESTS", ()):
            commands = gate.python_test_commands(ROOT)
            for path in paths:
                self.assertEqual(commands.count((path,)), 1)
            self.assertNotIn(paths, commands)
            self.assertIn(("tools/timelapse.py", "--selftest"), commands)

    def test_repetition_detectors_are_registered(self):
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        for module, name, fixture in (
            ("placement_repetition", "PlacementRepetition",
             "test/fixtures/world_content/placements.json"),
            ("capture_repetition", "CaptureRepetition",
             "tools/rendering/acceptance/world_content_routes.v1.json"),
        ):
            suite = f"tools/test_{module}.py"
            with self.subTest(suite=suite):
                for path in (f"tools/{module}.py", suite):
                    self.assertEqual(gate.PYTHON_SELF_CHECKS[path], (suite,))
                    self.assertTrue(gate.needs_python(path))
                self.assertTrue(gate.needs_python(fixture))
                self.assertEqual(gate.PYTHON_TESTS.count(suite), 1)
                self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
                self.assertIn("add_test(NAME " + name + "\n", cmake)
                self.assertIn("${CMAKE_SOURCE_DIR}/" + suite, cmake)

    def test_frame_defect_detectors_are_registered(self):
        suite = "tools/test_frame_defects.py"
        self.assertEqual(gate.PYTHON_SELF_CHECKS["tools/frame_defects.py"], (suite,))
        self.assertEqual(gate.PYTHON_SELF_CHECKS[suite], (suite,))
        self.assertEqual(gate.PYTHON_TESTS.count(suite), 1)
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        for source in ("tools/frame_defects.py", suite):
            self.assertTrue(gate.needs_python(source))
        test_cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME FrameDefectDetectors', test_cmake)
        self.assertIn('${CMAKE_SOURCE_DIR}/' + suite, test_cmake)

    def test_release_determinism_contract_is_scheduled_once(self):
        suite = "tools/release/test_cross_platform_determinism.py"
        script = "tools/release/cross_platform_determinism.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((suite,)), 1)
        self.assertIn(script, gate.CI_ENTRYPOINTS)
        for source in (suite, script, "tools/release/v1_determinism.json",
                       "tools/gates/validate-determinism-matrix.ps1"):
            with self.subTest(source=source):
                self.assertTrue(gate.needs_python(source))
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertEqual(cmake.count("NAME CrossPlatformDeterminismContract\n"), 1)
        self.assertIn("${CMAKE_CURRENT_SOURCE_DIR}/release/test_cross_platform_determinism.py", cmake)

    def test_every_tracked_python_test_file_has_a_runner(self):
        # A test_*.py that no runner names never runs, so it passes silently forever.
        # Each file must be a python-tests command, a CMake or workflow reference, or
        # sit directly in a directory a workflow runs with unittest discover -s.
        listed = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True)
        if listed.returncode != 0:
            self.skipTest("git ls-files is unavailable outside a checkout")
        tracked = [path for path in listed.stdout.decode("utf-8").split("\0") if path]
        tests = [path for path in tracked
                 if path.endswith(".py") and Path(path).name.startswith("test_")]
        self.assertGreater(len(tests), 100)
        commands = {command[0] for command in gate.python_test_commands(ROOT)}
        references = []
        discovered = set()
        for path in tracked:
            name = Path(path).name
            if not (name == "CMakeLists.txt" or name.endswith(".cmake")
                    or path.startswith(".github/workflows/")):
                continue
            text = (ROOT / path).read_text(encoding="utf-8", errors="replace")
            base = Path(path).parent.as_posix()
            references.append((base if base != "." else "", text))
            if path.startswith(".github/workflows/"):
                discovered.update(re.findall(r"unittest discover -s ([\w./-]+)", text))
        unrun = []
        for test in tests:
            if test in commands or Path(test).parent.as_posix() in discovered:
                continue
            if any(test in text or (base and test.startswith(base + "/")
                                    and test[len(base) + 1:] in text)
                   for base, text in references):
                continue
            unrun.append(test)
        self.assertEqual(unrun, [], "register these in PYTHON_TESTS, CMake or a workflow")

    def test_deferred_evidence_is_registered_in_every_python_entrypoint(self):
        path = "tools/perf/test_capture_deferred_stack.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((path,)), 1)
        for source in (path, "tools/perf/capture_deferred_stack.py"):
            self.assertTrue(gate.needs_python(source))
            self.assertTrue(gate.needs_cpp(source))
        tools_cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        test_cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME DeferredStackEvidenceSmoke', tools_cmake)
        self.assertIn('perf/test_capture_deferred_stack.py', tools_cmake)
        self.assertIn('add_test(NAME DeferredStackEvidenceContract', test_cmake)
        self.assertIn('${CMAKE_SOURCE_DIR}/' + path, test_cmake)
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn('python3 -B tools/ci/ci_paths.py python-tests', workflow)

    def test_evidence_ctest_entries_cover_each_method_once_with_bounded_work(self):
        # A whole module in a 30 s entry regressed on loaded Windows hosts.
        # Pin selectors rather than elapsed time, which depends on runner load.
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_check_active_regions as evidence
        import test_check_active_region_records as records
        import test_capture_deferred_stack as deferred
        import test_capture_sim_budget as budget
        import test_render_runner as render
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        groups = (
            ("ActiveRegionEvidenceContract", "test_check_active_regions.py",
             (evidence.ActiveRegionEvidenceContract, evidence.EvidenceFixtureContract), 30, "simulation;tools"),
            ("ActiveRegionRecordEvidenceContract", "test_check_active_region_records.py",
             (records.ActiveRegionRecordEvidenceContract,), 30, "simulation;tools"),
            ("DeferredStackEvidenceContract", "test_capture_deferred_stack.py",
             (deferred.DeferredStackEvidenceTests,), 30, "perf;tools"),
            ("SimBudgetCaptureContract", "test_capture_sim_budget.py",
             (budget.SimBudgetCaptureTests,), 60, "simulation;tools"),
            ("SimBudgetNeutralityContract", "test_capture_sim_budget.py",
             (budget.SimBudgetNeutralityTests,), 5, "simulation;tools"),
        )
        for prefix, filename, classes, timeout, labels in groups:
            expected = [cls.__name__ + "." + method for cls in classes
                        for method in unittest.defaultTestLoader.getTestCaseNames(cls)]
            if prefix == "DeferredStackEvidenceContract":
                expected += ["RenderRunnerLogTests." + method for method in
                             unittest.defaultTestLoader.getTestCaseNames(render.RenderRunnerLogTests)]
            actual = re.findall(r'add_test\(NAME (' + prefix + r'\w*)\s+'
                                r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B '
                                r'"\$\{CMAKE_SOURCE_DIR\}/tools/perf/(test_\w+\.py)"\s+'
                                r'(\w+\.test_\w+)\)', cmake)
            with self.subTest(suite=prefix):
                self.assertCountEqual([selector for _, _, selector in actual], expected)
                self.assertEqual(len(re.findall(r'add_test\(NAME ' + prefix + r'\w*\s', cmake)), len(expected))
                for name, file, _ in actual:
                    # Imported log cases need the wrapper's unittest CLI too.
                    self.assertEqual(file, filename)
                    self.assertEqual(re.findall(r'set_tests_properties\(' + name +
                                     r' PROPERTIES ([^)]*)\)', cmake),
                                     [f'LABELS "{labels}" TIMEOUT {timeout}'])

    def test_deferred_smoke_entries_bound_the_same_methods(self):
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        entries = re.findall(r'NAME (DeferredStackEvidenceSmoke\w*)\s+'
                             r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B\s+'
                             r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/perf/test_capture_deferred_stack.py"\s+'
                             r'DeferredStackEvidenceTests\.(test_\w+)\)', cmake)
        self.assertCountEqual(entries, [
            ("DeferredStackEvidenceSmoke", "test_fixed_deadlines_and_failure_receipts"),
            ("DeferredStackEvidenceSmoke_identity", "test_rejects_mixed_binary_or_source_identity"),
            ("DeferredStackEvidenceSmoke_report", "test_synthetic_profile_report_is_deterministic")])
        self.assertEqual(len(re.findall(r'NAME DeferredStackEvidenceSmoke\w*\s', cmake)), 3)
        for name, _ in entries:
            self.assertRegex(cmake, r'set_tests_properties\(' + name +
                             r'\s+PROPERTIES LABELS "perf;tools" TIMEOUT 30\)')

    def test_capture_failure_matrix_builds_read_only_inputs_once(self):
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_capture_active_regions as captures
        selectors = ("test_failed_and_incomplete_captures_never_publish_manifest",)
        suite = unittest.TestSuite(captures.ActiveRegionCaptureContract(name) for name in selectors)
        with patch.object(captures, "fixture", wraps=captures.fixture) as setup, \
                patch.object(captures, "run_capture", wraps=captures.run_capture) as run:
            result = unittest.TestResult()
            suite.run(result)
        self.assertEqual(result.errors + result.failures, [])
        self.assertEqual(setup.call_count, 1)
        self.assertEqual(run.call_count, 4)

    def test_artifact_validation_reuses_read_only_shipping_gates(self):
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_capture_sim_budget as budget
        # This matrix previously reopened the same shipping document hundreds
        # of times. Leave the two loader tests live in their own registrations.
        selector = "test_invalid_world_hash_types_and_formats_are_refused"
        suite = unittest.defaultTestLoader.loadTestsFromName("SimBudgetCaptureTests." + selector, budget)
        with patch.object(budget.capture, "read_text", wraps=budget.capture.read_text) as reads:
            result = unittest.TestResult()
            suite.run(result)
        self.assertEqual(result.errors + result.failures, [])
        # One read each for the engine's document and the game's.
        self.assertEqual([Path(call.args[1]).relative_to(ROOT).as_posix()
                          for call in reads.call_args_list],
                         ["data/common/systems.json", "data/common/game/systems.json"])

    def test_neutrality_partitions_cover_the_original_case_matrix(self):
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_capture_sim_budget as budget
        case = budget.SimBudgetNeutralityTests()
        with patch.object(case, "assert_neutrality_mismatch") as mismatch:
            case.test_neutrality_rejects_hash_or_gate_mismatch()
            case.test_neutrality_rejects_invalid_smoke_identity()
            case.test_neutrality_rejects_invalid_run_matrix()
        indices = [index for call in mismatch.call_args_list for index in range(*call.args)]
        self.assertEqual(indices, list(range(20)))
        with patch.object(case, "assert_failed_neutrality") as failures:
            case.test_failed_neutrality_does_not_publish_success_manifest()
            case.test_invalid_neutrality_does_not_publish_success_manifest()
        self.assertCountEqual([failure for call in failures.call_args_list for failure in call.args[0]],
                              ["launch", "missing", "partial", "non-object", "unreadable", "incomplete-trace",
                               "invalid-trace", "invalid-gate-type", "fixture-change", "inside-checkout"])

    def test_tick_admission_fixture_never_rewrites_the_artifact_matrix(self):
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_report_sim_budget as reports
        case = reports.SimBudgetReportTests("test_report_bounds_ticks_before_validating_any_artifact")
        with patch.object(reports.SimBudgetReportTests, "write", wraps=reports.SimBudgetReportTests.write) as writes:
            result = unittest.TestResult()
            unittest.TestSuite([case]).run(result)
        self.assertEqual(result.errors + result.failures, [])
        self.assertEqual(writes.call_count, 14)
        for call in writes.call_args_list:
            data = call.args[1]
            self.assertEqual(data.get("ticks", data.get("ticks_requested")), 3)

    def test_sim_budget_report_is_registered_in_all_shared_lanes(self):
        path = "tools/perf/test_report_sim_budget.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((path,)), 1)
        for entry in (path, "tools/perf/report_sim_budget.py"):
            self.assertIn(entry, gate.COVERED_PYTHON_FILES)
            self.assertTrue(gate.needs_python(entry))
            self.assertTrue(gate.needs_cpp(entry))
            self.assertTrue(gate.needs_server_perf(entry))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        sys.path.insert(0, str(ROOT / "tools/perf"))
        import test_report_sim_budget as report_tests
        self.assertEqual({name for name, obj in vars(report_tests).items()
                          if isinstance(obj, type) and issubclass(obj, unittest.TestCase)},
                         {"SimBudgetReportTests"})
        methods = unittest.TestLoader().getTestCaseNames(report_tests.SimBudgetReportTests)
        expected = [("SimBudgetReportContract" +
                     ("" if method == "test_report_covers_three_presets_and_every_stage" else "_" + method[5:]), method)
                    for method in methods]
        def check(text):
            actual = re.findall(r'add_test\(NAME (SimBudgetReportContract\w*)\s+'
                r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B '
                r'"\$\{CMAKE_SOURCE_DIR\}/tools/perf/test_report_sim_budget.py"\s+'
                r'SimBudgetReportTests\.(test_\w+)\)', text)
            self.assertCountEqual(actual, expected)
            self.assertEqual(text.count('/tools/perf/test_report_sim_budget.py"'), len(expected))
            for name, _ in expected:
                self.assertEqual(re.findall(r'set_tests_properties\(' + name + r' PROPERTIES ([^)]*)\)', text),
                                 ['LABELS "simulation;tools" TIMEOUT 5'])
        check(cmake)
        _, method = expected[0]
        for changed in (cmake.replace("SimBudgetReportTests." + method, "SimBudgetReportTests.absent", 1),
                        cmake + cmake, cmake.replace('TIMEOUT 5)', 'TIMEOUT 6)')):
            with self.subTest(registration=method), self.assertRaises(AssertionError):
                check(changed)

    def test_fixture_refusal_suite_is_in_standalone_plan(self):
        path = "tools/perf/test_prepare_server_comparison.py"
        self.assertEqual(gate.python_test_commands(ROOT).count((path,)), 1)
        self.assertTrue(gate.needs_cpp(path))
        self.assertTrue(gate.needs_python(path))
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        self.assertIn("python " + path, run_block(workflow, "Test performance result contract"))

    def test_fixture_refusal_regressions_run_with_isolated_python(self):
        result = subprocess.run([
            sys.executable, "-I", "-B", str(ROOT / "tools/perf/test_prepare_server_comparison.py"),
            "ComparisonFixtureTest.test_tree_contents_records_real_directory_links_and_cleanup",
            "ComparisonFixtureTest.test_dependency_status_errors_refuse_before_any_preparation_write",
        ], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Ran 2 tests", result.stderr)

    def test_basisu_inputs_require_python_and_native_lanes(self):
        for path in ("tools/ci/dependency_source.py", "tools/ci/test_dependency_source.py",
                     "vendor/basisu/basisu-v1_60-source.json", "vendor/basisu/CMakeLists.txt",
                     "cmake/patches/basisu-v1_60.patch"):
            with self.subTest(path=path):
                self.assertTrue(gate.needs_python(path))
                self.assertTrue(gate.needs_native(path))
        self.assertIn(("tools/ci/test_dependency_source.py",), gate.python_test_commands(ROOT))

    def test_rmlui_manifest_requires_python_and_native_lanes(self):
        manifest = "vendor/rmlui/rmlui-6.1-source.json"
        for paths in ([manifest], ["docs/dependency-source.md", manifest],
                      ["cmake/patches/rmlui-6.1-source.json", manifest]):
            with self.subTest(paths=paths), patch.object(gate, "changed_paths", return_value=paths):
                self.assertTrue(gate.needs_python(manifest))
                self.assertTrue(gate.needs_cpp(manifest))
                self.assertEqual(self.classify_lanes(ROOT, "pull_request", "base", "head",
                                               "owner/repo", "owner/repo"), (True, True))
        for path in ("vendor/rmlui/other.json", "vendor/other/rmlui-6.1-source.json"):
            with self.subTest(path=path):
                self.assertFalse(gate.needs_python(path))
                self.assertTrue(gate.needs_cpp(path))

    def test_asan_shard_suite_is_registered_in_every_test_entrypoint(self):
        path = "tools/ci/test_asan_shards.py"
        self.assertIn((path,), gate.python_test_commands(ROOT))
        self.assertTrue(gate.needs_cpp(path))
        self.assertTrue(gate.needs_python(path))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME AsanShardContractPython COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/' + path + ')', cmake)
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn("python3 " + path, workflow)

    def classify_lanes(self, root, event, base, head, repository, head_repository):
        return gate.classify(root, event, base, head, repository, head_repository, "devel")[:2]

    def setUp(self):
        history = patch.object(gate.subprocess, "check_output", return_value="false\n")
        self.history = history.start()
        self.addCleanup(history.stop)

    def test_cli_emits_all_lanes_for_non_pr_event(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "output"
            with patch.object(sys, "argv", [
                "ci_paths.py", "classify", "--event", "push", "--output", str(output),
            ]):
                self.assertEqual(gate.main(), 0)
            self.assertEqual(output.read_text(encoding="utf-8"), "needs_cpp=true\nneeds_python=true\nneeds_heavy=true\nheavy_reason=non_pr_event\n")

    def test_server_performance_routes_sensitive_and_mixed_changes(self):
        sensitive = (
            "src/luminumbra_common/world/World.cpp",
            "src/luminumbra_common/persistence/WorldPersistence.cpp",
            "src/luminumbra_common/simulation/SimBudgetTelemetry.cpp",
            "src/luminumbra_common/systems/WaterSystem.cpp",
            "src/luminumbra_server/ServerStreamingBudget.h", "src/startup/RuntimeEntry.cpp",
            "src/luminumbra_client/world/WorldgenOverride.cpp", "include/shared.h",
            "data/common/systems.json", "worlds/atlas/presets/default.json", "config/default.json",
            "test/fixtures/world.json", "res/world.json", "vendor/new.cpp",
            "CMakeLists.txt", "CMakePresets.json", "cmake/Options.cmake",
            "src/luminumbra_client/sources.cmake", "src/luminumbra_client/CMakeLists.txt",
            "vcpkg.json", ".gitattributes",
            "tools/perf/capture_sim_budget.py", "tools/perf/check_sim_budgets.py",
            "tools/perf/baselines/sim-budgets.json", "tools/persistence/save_receipt.py",
            "tools/ci/ci_paths.py", ".github/workflows/performance.yml", "scripts/check.py",
            "unknown", "tools/new.py",
        )
        unrelated = (
            "README.md", "docs/performance.md", "docs/new.md",
            "src/luminumbra_client/ui/components/common/Button.cpp",
            "src/luminumbra_client/rendering/WorldRenderer.cpp",
        )
        for path in (*sensitive, *unrelated):
            for paths in ([path], ["docs/development.md", path], [path, "README.md"]):
                with self.subTest(paths=paths), patch.object(gate, "changed_paths", return_value=paths):
                    self.assertEqual(gate.classify_performance(
                        ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"),
                        path in sensitive)

    def test_server_performance_preserves_full_routes_and_fails_open(self):
        for event, base_ref, repo, head_repo, base, head in (
                ("push", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("schedule", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("workflow_dispatch", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "main", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "devel", "owner/repo", "fork/repo", "base", "head"),
                ("pull_request", "devel", "", "", "base", "head"),
                ("pull_request", "devel", "owner/repo", "owner/repo", "", "head"),
                ("pull_request", "devel", "owner/repo", "owner/repo", "base", "")):
            with self.subTest(event=event, base_ref=base_ref, repo=repo), patch.object(gate, "changed_paths") as diff:
                self.assertTrue(gate.classify_performance(ROOT, event, base, head, repo, head_repo, base_ref))
                diff.assert_not_called()
        for outcome in ([], OSError("missing git"), subprocess.CalledProcessError(1, "git")):
            with self.subTest(outcome=outcome), patch.object(gate, "changed_paths") as diff:
                if isinstance(outcome, Exception):
                    diff.side_effect = outcome
                else:
                    diff.return_value = outcome
                self.assertTrue(gate.classify_performance(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"))
        for shallow in ("true\n", "", "unknown\n"):
            self.history.return_value = shallow
            self.assertTrue(gate.classify_performance(
                ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"))

    def test_server_performance_cli_emits_one_boolean_without_changing_shared_outputs(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(gate, "changed_paths", return_value=["README.md"]):
            output = Path(directory) / "output"
            with patch.object(sys, "argv", [
                "ci_paths.py", "classify-performance", "--event", "pull_request", "--base-ref", "devel",
                "--base", "base", "--head", "head", "--repository", "owner/repo",
                "--head-repository", "owner/repo", "--output", str(output),
            ]):
                self.assertEqual(gate.main(), 0)
            self.assertEqual(output.read_text(encoding="utf-8"), "needs_server_perf=false\n")

    def test_server_performance_moves_and_deletions_keep_measurements_enabled(self):
        for paths in (["docs/new.md", "src/luminumbra_common/world/deleted.cpp"],
                      ["src/luminumbra_common/world/deleted.cpp", "docs/new.md"],
                      ["tools/perf/baselines/deleted.json"]):
            with self.subTest(paths=paths), patch.object(gate.subprocess, "check_output", side_effect=[
                "false\n", "ancestor\n", b"\0".join(path.encode() for path in paths) + b"\0",
            ]):
                self.assertTrue(gate.classify_performance(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"))

    def test_server_performance_workflow_bootstrap_uses_base_and_validates_outputs(self):
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        script = run_block(workflow, "Classify server performance paths")
        for content, failed, missing, sensitive, expected in (
                ("needs_server_perf=false\n", False, False, False, "false"),
                ("needs_server_perf=true\n", False, False, False, "true"),
                ("needs_server_perf=false\n", True, False, False, "true"),
                ("needs_server_perf=false\n", False, True, False, "true"),
                ("needs_server_perf=false\n", False, False, True, "true"),
                ("", False, False, False, "true"),
                ("needs_cpp=false\n", False, False, False, "true"),
                ("needs_server_perf=FALSE\n", False, False, False, "true"),
                ("needs_server_perf=false\nneeds_server_perf=false\n", False, False, False, "true")):
            with self.subTest(content=content, failed=failed, missing=missing, sensitive=sensitive), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                base = root / "base.py"
                base.write_text(
                    "import os, sys\nfrom pathlib import Path\n"
                    "assert sys.argv[1:] == ['classify-performance', '--root', os.environ['GITHUB_WORKSPACE']]\n"
                    + ("raise SystemExit(1)\n" if failed else
                       "Path(os.environ['GITHUB_OUTPUT']).write_text(" + repr(content) + ", encoding='utf-8')\n"), encoding="utf-8")
                head = root / "tools/ci/ci_paths.py"
                head.parent.mkdir(parents=True)
                marker = root / "head-executed"
                head.write_text(f"from pathlib import Path\nPath({str(marker)!r}).touch()\n", encoding="utf-8")
                (root / "classified-perf-paths.txt").write_text("needs_server_perf=false\n", encoding="utf-8")
                output = root / "output"
                fixtures = (
                    'git() { case "$1" in\n'
                    'diff) test "$FAKE_SENSITIVE" = false;;\n'
                    'show) test "$FAKE_MISSING" = false || return 1; cat "$FAKE_BASE_SCRIPT";;\n'
                    '*) return 1;;\nesac; }\n'
                    'python3() { "$FAKE_PYTHON" "$@"; }\n'
                )
                env = dict(os.environ, CI_EVENT="pull_request", CI_BASE_REF="devel", CI_BASE_SHA="base",
                           CI_HEAD_SHA="head", CI_REPOSITORY="owner/repo", CI_HEAD_REPOSITORY="owner/repo",
                           GITHUB_WORKSPACE=root.as_posix(), GITHUB_OUTPUT=output.as_posix(),
                           RUNNER_TEMP=root.as_posix(), FAKE_BASE_SCRIPT=base.as_posix(),
                           FAKE_PYTHON=Path(sys.executable).as_posix(),
                           FAKE_MISSING=str(missing).lower(), FAKE_SENSITIVE=str(sensitive).lower())
                result = subprocess.run([BASH, "-e", "-o", "pipefail", "-c", fixtures + script],
                                        env=env, capture_output=True, text=True, timeout=HANG_GUARD_SECONDS, encoding="utf-8")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertFalse(marker.exists())
                self.assertEqual(output.read_text(encoding="utf-8"), f"needs_server_perf={expected}\n")

    NATIVE_PATHS = (
        "src/luminumbra_common/world/World.cpp", "include/shared.h", "res/shaders/water.frag",
        "test/common/WorldTest.cpp", "data/common/systems.json", "vendor/new.cpp",
        "CMakeLists.txt", "CMakePresets.json", "cmake/Options.cmake", "vcpkg.json",
        "tools/ci/ci_paths.py", ".github/workflows/ci.yml", "scripts/check.py", "tools/sdk/tool.py",
        "tools/assets/acquire.py", "tools/check_runtime_data_manifest.py", "tools/blender/validate_glb.py",
        "test/tools/check_audio_shutdown_contract.py", "tools/new.py", "tools/gates/new_gate.sh", "unknown", ".gitattributes",
    )
    NATIVE_INERT_PATHS = (
        "README.md", "CONTRIBUTING.md", "docs/development.md", "docs/new.md", "Doxyfile",
        "tools/blender/test_validate_glb.py", "test/tools/check_profiler_contract.py",
        "tools/assets/test_asset_kit.py", "tools/perf/far_budget.py", "tools/perf/test_perf.py",
        "tools/persistence/save_receipt.py",
    )

    def test_native_route_skips_only_docs_and_reviewed_python(self):
        # Static analysis, the GNS probe and ASan follow C++/CMake/shader inputs only.
        for path in self.NATIVE_INERT_PATHS:
            self.assertFalse(gate.needs_native(path), path)
            self.assertTrue(path.endswith(".py") or not gate.needs_cpp(path), path)
        for path in (*self.NATIVE_PATHS, *self.NATIVE_INERT_PATHS):
            for paths in ([path], ["docs/development.md", path], [path, "tools/blender/test_validate_glb.py"]):
                with self.subTest(paths=paths), patch.object(gate, "changed_paths", return_value=paths):
                    self.assertEqual(gate.classify_native(
                        ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"),
                        path in self.NATIVE_PATHS)

    def test_native_route_preserves_full_routes_and_fails_open(self):
        for event, base_ref, repo, head_repo, base, head in (
                ("push", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("schedule", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("workflow_dispatch", "devel", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "main", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "", "owner/repo", "owner/repo", "base", "head"),
                ("pull_request", "devel", "owner/repo", "fork/repo", "base", "head"),
                ("pull_request", "devel", "", "", "base", "head"),
                ("pull_request", "devel", "owner/repo", "owner/repo", "", "head"),
                ("pull_request", "devel", "owner/repo", "owner/repo", "base", "")):
            with self.subTest(event=event, base_ref=base_ref, repo=repo), \
                    patch.object(gate, "changed_paths", return_value=["README.md"]) as diff:
                self.assertTrue(gate.classify_native(ROOT, event, base, head, repo, head_repo, base_ref))
                diff.assert_not_called()
        for outcome in ([], OSError("missing git"), subprocess.CalledProcessError(1, "git")):
            with self.subTest(outcome=outcome), patch.object(gate, "changed_paths") as diff:
                if isinstance(outcome, Exception):
                    diff.side_effect = outcome
                else:
                    diff.return_value = outcome
                self.assertTrue(gate.classify_native(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"))
        for shallow in ("true\n", "", "unknown\n"):
            self.history.return_value = shallow
            with patch.object(gate, "changed_paths", return_value=["README.md"]):
                self.assertTrue(gate.classify_native(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"))

    def test_native_cli_emits_one_boolean_without_changing_shared_outputs(self):
        for paths, expected in ((["README.md"], "false"), (["src/a.cpp"], "true")):
            with tempfile.TemporaryDirectory() as directory, patch.object(gate, "changed_paths", return_value=paths):
                output = Path(directory) / "output"
                with patch.object(sys, "argv", [
                    "ci_paths.py", "classify-native", "--event", "pull_request", "--base-ref", "devel",
                    "--base", "base", "--head", "head", "--repository", "owner/repo",
                    "--head-repository", "owner/repo", "--output", str(output),
                ]):
                    self.assertEqual(gate.main(), 0)
                self.assertEqual(output.read_text(encoding="utf-8"), f"needs_native={expected}\n")

    def test_cmake_named_python_keeps_native_lanes(self):
        # A Python file named by a configure, build, generator or install rule
        # (anything except add_test registration) can change compiled sources or
        # native test data, so it must never route static analysis or ASan away.
        sources = {ROOT / "CMakeLists.txt"}
        for directory in ("cmake", "src", "test", "tools"):
            sources.update((ROOT / directory).rglob("CMakeLists.txt"))
            sources.update((ROOT / directory).rglob("*.cmake"))
        named = set()
        for source in sorted(sources):
            text = re.sub(r"#[^\n]*", "", source.read_text(encoding="utf-8"))
            position = 0
            while command := re.compile(r"\b(\w+)\s*\(").search(text, position):
                depth, end = 1, command.end()
                while end < len(text) and depth:
                    depth += {"(": 1, ")": -1}.get(text[end], 0)
                    end += 1
                position = end
                if command[1].lower() == "add_test":
                    continue
                for match in re.findall(r"[\w./-]+\.py\b", text[command.end():end]):
                    for base in (ROOT, source.parent):
                        candidate = (base / match.split("}")[-1].lstrip("/")).resolve()
                        if candidate.is_file() and candidate.is_relative_to(ROOT.resolve()):
                            named.add(candidate.relative_to(ROOT.resolve()).as_posix())
                            break
        for path in ("tools/assets/acquire.py", "test/tools/check_audio_shutdown_contract.py",
                     "test/fixtures/fracture/make_fracture_fixture.py", "tools/blender/validate_glb.py"):
            self.assertIn(path, named)
        self.assertNotIn("test/tools/check_profiler_contract.py", named)
        for path in sorted(named):
            with self.subTest(path=path):
                self.assertTrue(gate.needs_native(path))

    def test_native_workflow_bootstrap_uses_base_and_validates_outputs(self):
        for name in ("ci.yml", "asan.yml"):
            workflow = (ROOT / ".github/workflows" / name).read_text(encoding="utf-8")
            script = run_block(workflow, "Classify native analysis paths")
            for content, failed, missing, sensitive, event, expected in (
                    ("needs_native=false\n", False, False, False, "pull_request", "false"),
                    ("needs_native=true\n", False, False, False, "pull_request", "true"),
                    ("needs_native=false\n", True, False, False, "pull_request", "true"),
                    ("needs_native=false\n", False, True, False, "pull_request", "true"),
                    ("needs_native=false\n", False, False, True, "pull_request", "true"),
                    ("needs_native=false\n", False, False, False, "push", "true"),
                    ("", False, False, False, "pull_request", "true"),
                    ("needs_cpp=false\n", False, False, False, "pull_request", "true"),
                    ("needs_native=FALSE\n", False, False, False, "pull_request", "true"),
                    ("needs_native=false\nneeds_native=false\n", False, False, False, "pull_request", "true")):
                with self.subTest(workflow=name, content=content, failed=failed, missing=missing,
                                  sensitive=sensitive, event=event), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    base = root / "base.py"
                    base.write_text(
                        "import os, sys\nfrom pathlib import Path\n"
                        "assert sys.argv[1:] == ['classify-native', '--root', os.environ['GITHUB_WORKSPACE']]\n"
                        + ("raise SystemExit(1)\n" if failed else
                           "Path(os.environ['GITHUB_OUTPUT']).write_text(" + repr(content) + ", encoding='utf-8')\n"),
                        encoding="utf-8")
                    head = root / "tools/ci/ci_paths.py"
                    head.parent.mkdir(parents=True)
                    marker = root / "head-executed"
                    head.write_text(f"from pathlib import Path\nPath({str(marker)!r}).touch()\n", encoding="utf-8")
                    output = root / "output"
                    fixtures = (
                        'git() { case "$1" in\n'
                        'diff) test "$FAKE_SENSITIVE" = false;;\n'
                        'show) test "$FAKE_MISSING" = false || return 1; cat "$FAKE_BASE_SCRIPT";;\n'
                        '*) return 1;;\nesac; }\n'
                        'python3() { "$FAKE_PYTHON" "$@"; }\n'
                    )
                    env = dict(os.environ, CI_EVENT=event, CI_BASE_REF="devel", CI_BASE_SHA="base",
                               CI_HEAD_SHA="head", CI_REPOSITORY="owner/repo", CI_HEAD_REPOSITORY="owner/repo",
                               GITHUB_WORKSPACE=root.as_posix(), GITHUB_OUTPUT=output.as_posix(),
                               RUNNER_TEMP=root.as_posix(), FAKE_BASE_SCRIPT=base.as_posix(),
                               FAKE_PYTHON=Path(sys.executable).as_posix(),
                               FAKE_MISSING=str(missing).lower(), FAKE_SENSITIVE=str(sensitive).lower())
                    result = subprocess.run([BASH, "-e", "-o", "pipefail", "-c", fixtures + script],
                                            env=env, capture_output=True, text=True, timeout=HANG_GUARD_SECONDS,
                                            encoding="utf-8")
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertFalse(marker.exists())
                    self.assertEqual(output.read_text(encoding="utf-8"), f"needs_native={expected}\n")

    def test_server_performance_skips_reviewed_python_outside_measurement_tools(self):
        for path, expected in (("tools/blender/test_validate_glb.py", False), ("test/tools/check_profiler_contract.py", False),
                               ("tools/blender/validate_glb.py", True),
                               ("tools/assets/test_asset_kit.py", False), ("Doxyfile", False),
                               ("tools/perf/far_budget.py", True), ("tools/perf/test_perf.py", True),
                               ("tools/persistence/save_receipt.py", True), ("tools/assets/acquire.py", True),
                               ("tools/new.py", True), ("tools/ci/ci_paths.py", True)):
            with self.subTest(path=path), patch.object(gate, "changed_paths", return_value=[path]):
                self.assertEqual(gate.classify_performance(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel"), expected)

    def test_paired_performance_job_routes_prs_and_preserves_pushes_and_caps(self):
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        job = workflow.split("  server-smoke-comparison:\n", 1)[1].split("\n  qualification-capture:", 1)[0]
        expression = " ".join(job.split("    if: >-\n", 1)[1].split("    runs-on:", 1)[0].split())
        self.assertIn("name: Server smoke observation / base versus head\n", job)
        self.assertIn("runs-on: ubuntu-24.04\n    timeout-minutes: 90\n", job)
        self.assertNotIn("continue-on-error: true", job.split("      - name: Clean compiler cache", 1)[0])
        for event, base, draft, classification, perf, cancelled, before in product(
                ("pull_request", "push", "schedule", "workflow_dispatch"), ("main", "devel", "other"),
                (False, True, None), ("success", "failure", "skipped", "cancelled"),
                ("true", "false", "", "unknown"), (False, True), ("a" * 40, "0" * 40)):
            context = {
                "github.event_name": event, "github.base_ref": base, "github.ref": f"refs/heads/{base}",
                "github.event.pull_request.draft": draft, "github.event.before": before,
                "needs.changes.result": classification, "needs.changes.outputs.needs_server_perf": perf,
            }
            rendered = re.sub(r"\b(?:github|needs)\.[\w.-]+", lambda match: repr(context[match[0]]), expression)
            rendered = rendered.replace("!cancelled()", repr(not cancelled)).replace("== false", "== False")
            rendered = rendered.replace("&&", "and").replace("||", "or")
            expected = not cancelled and (
                (event == "pull_request" and draft is False and
                 (base == "main" or (base == "devel" and (classification != "success" or perf != "false"))))
                or (event == "push" and base in ("main", "devel") and before != "0" * 40))
            with self.subTest(context=context, cancelled=cancelled):
                self.assertEqual(eval(rendered, {"__builtins__": {}}), expected)
        capture = run_block(workflow, "Capture simulation budget evidence")
        for command in (
                "head/tools/perf/capture_sim_budget.py", "--binary build/head/bin/luminumbra_server_app",
                "--ticks 600 --seed 1337 --radius 1 --collision-radius 1",
                "head/tools/perf/propose_sim_budgets.py", "head/tools/perf/check_sim_budgets.py",
                "head/tools/perf/baselines/sim-budgets.json --require-complete", "exit $check_rc"):
            self.assertIn(command, capture)
        self.assertIn("name: Capture simulation budget evidence\n        timeout-minutes: 20\n", job)
        for name in ("Upload paired evidence", "Upload simulation budget evidence", "Upload water paired evidence"):
            self.assertIn(f"name: {name}\n        if: always()\n", job)
        water = run_block(workflow, "Compare water base and candidate observation")
        self.assertIn("--limit 5 --min-samples 20", water)
        self.assertIn("--evidence-metric water_phase_p95_ms", job)

    def test_python_runner_executes_plan_and_propagates_failures(self):
        commands = [("tools/ci/test_check_docs.py",)]
        with patch.object(sys, "argv", ["ci_paths.py", "python-tests"]), patch.object(
            gate, "python_test_commands", return_value=commands
        ), patch.object(gate.subprocess, "run") as run:
            run.return_value.returncode = 0
            self.assertEqual(gate.main(), 0)
            expected = gate._python_test_argv(commands[0])
            if os.name == "posix":
                self.assertEqual(expected, [sys.executable, "-B", "tools/ci/test_check_docs.py"])
            run.assert_called_once_with(expected, cwd=ROOT, env=gate.python_test_environment())
            run.return_value.returncode = 1
            self.assertEqual(gate.main(), 1)

    def test_python_runner_scales_child_deadlines_for_loaded_hosts(self):
        name = gate.PYTHON_TEST_TIMEOUT_SCALE_VARIABLE
        with patch.dict(os.environ, clear=False):
            os.environ.pop(name, None)
            self.assertEqual(gate.python_test_environment()[name], gate.PYTHON_TEST_TIMEOUT_SCALE)
            os.environ[name] = "3"
            self.assertEqual(gate.python_test_environment()[name], "3")
        with self.subTest(jobs=1), patch.object(gate.subprocess, "run") as run:
            run.return_value.returncode = 0
            self.assertEqual(gate.run_python_tests(ROOT, [("tools/ci/test_check_docs.py",)], 1), 0)
            self.assertEqual(run.call_args.kwargs["env"], gate.python_test_environment())
        # The concurrent lane starts children with Popen. Run a real no-op script and check its environment.
        real_popen = gate.subprocess.Popen
        environments = []

        def spy(*args, **kwargs):
            environments.append(kwargs.get("env"))
            return real_popen(*args, **kwargs)

        with tempfile.TemporaryDirectory() as directory:
            script = Path(directory) / "noop_test.py"
            script.write_text("pass\n", encoding="utf-8")
            with self.subTest(jobs=4), patch.object(gate.subprocess, "Popen", side_effect=spy), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(gate.run_python_tests(ROOT, [(str(script),)], 4), 0)
        self.assertEqual(environments, [gate.python_test_environment()])

    def test_runtime_and_qualification_contracts_are_in_standalone_plan(self):
        commands = gate.python_test_commands(ROOT)
        for path in (
            "tools/gates/test_station_discovery.py",
            "tools/gates/test_common_library_isa.py",
            "tools/gates/test_visual_lint.py",
            "test/tools/test_runtime_config_contract.py",
            "tools/perf/test_check_gl_debug_log.py",
            "tools/perf/test_check_gpu_pass_timing.py",
            "tools/perf/test_plan_qualification.py",
            "tools/perf/test_run_qualification.py",
            "tools/perf/test_summarize_process_receipts.py",
        ):
            with self.subTest(path=path):
                self.assertEqual(commands.count((path,)), 1)
                self.assertTrue((ROOT / path).is_file())
                self.assertTrue(gate.needs_cpp(path))
                self.assertTrue(gate.needs_python(path))

    def test_docs_and_covered_python_skip_builds(self):
        for path in (
            "docs/development.md", "docs/assets/example.png", "README.md", "Doxyfile",
            "tools/perf/check_residency.py", "tools/persistence/save_receipt.py",
            "tools/perf/check_gpu_pass_timing.py",
            "tools/gates/visual_lint.py",
            "tools/rendering/acceptance/scene_matrix.py", "tools/audio/bank_validate.py",
            "tools/blender/authoring/extension/recipes.py",
        ):
            with self.subTest(path=path):
                self.assertFalse(gate.needs_cpp(path))

    def test_native_build_inputs_and_unknown_paths_keep_builds(self):
        for path in (
            "src/main.cpp", "include/api.hpp", "test/unit.cpp", "tools/probe.cxx",
            "tools/CMakeLists.txt", "CMakeLists.txt", "CMakePresets.json", "cmake/options.cmake",
            "res/shaders/terrain.vert", "res/test.dat", "data/common/test.json",
            "config/settings.json", "third_party/foo.h", "vendor/CMakeLists.txt",
            "vcpkg.json", "deps/lock.json", "worlds/smoke.json", ".clang-tidy",
            ".github/workflows/docs.yml", "scripts/tidy_cache.py",
            "tools/static_preview/run_software_gl.py", "test/persistence/region_recording_overwrite.py",
            ".gitattributes", "tools/ci/qualify_prefab_runtime.py",
            "tools/ci/test_qualify_prefab_runtime.py",
            "tools/perf/capture_sim_budget.py", "tools/perf/fixture_hash.py",
            "tools/perf/render_contract.py", "tools/perf/perf.py",
            "tools/perf/test_render_runner.py", "tools/perf/synthetic_render_content.py",
            "tools/blender/geonodes_bake.py",
            "tools/blender/authoring/service/package.py",
            "tools/blender/authoring/service/launch.py",
            "tools/blender/authoring/service/luminumbra_author/prefab.py",
            "tools/blender/authoring/service/luminumbra_author/service.py",
            "tools/blender/authoring/service/tests/prefab_fixture.py",
            "test/authoring/installed_prefab_runtime.py",
            "tools/ci/new_subdirectory/native_probe.py", "unknown/file.txt",
            "tools/blender/authoring/service/tests/native_prefab.py",
            "tools/blender/authoring/probes/run_native.py",
        ):
            with self.subTest(path=path):
                self.assertTrue(gate.needs_cpp(path))

    def test_non_pr_events_always_run_everything_without_diff(self):
        with patch.object(gate, "changed_paths") as diff:
            for event in ("push", "workflow_dispatch", "schedule", ""):
                self.assertEqual(self.classify_lanes(ROOT, event, "", "", "owner/repo", "owner/repo"), (True, True))
            diff.assert_not_called()

    def test_pr_classification_and_mixed_changes(self):
        for paths, expected in (
            (["docs/development.md"], (False, True)),
            (["docs/lighting-adr.md"], (True, True)),
            (["tools/audio/bank_validate.py"], (True, True)),
            (["tools/ci/check_docs.py"], (True, True)),
            (["src/main.cpp"], (True, True)),
            (["docs/index.md", "src/main.cpp", "tools/ci/check_docs.py"], (True, True)),
            (["tools/perf/test_render_runner.py"], (True, True)),
            (["src/deleted.cpp", "docs/renamed.txt"], (True, True)),
            ([".github/workflows/cache-cleanup.yml"], (True, True)),
            (["scripts/README.md"], (True, True)),
        ):
            with self.subTest(paths=paths), patch.object(gate, "changed_paths", return_value=paths):
                self.assertEqual(self.classify_lanes(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo"), expected)

    def test_ci_changes_override_allowlist_and_force_full_native_matrix(self):
        for path in (
            "tools/ci/ci_paths.py", "tools/ci/ci_shell.py", "tools/ci/test_ci_paths.py", "tools/ci/check_docs.py",
            "tools/ci/README.md", "tools/ci/nested/new_file.txt",
            ".github/workflows/ci.yml", ".github/workflows/base-retarget.yml", ".github/workflows/new.yml",
            "scripts/tidy_cache.py", "scripts/README.md",
            *gate.CI_ENTRYPOINTS,
        ):
            with self.subTest(path=path), patch.object(gate, "changed_paths", return_value=[path]):
                self.assertTrue(gate.needs_cpp(path))
                self.assertTrue(gate.needs_python(path))
                self.assertEqual(self.classify_lanes(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo"), (True, True))

    def test_every_workflow_script_entrypoint_requires_native_builds(self):
        for workflow in (ROOT / ".github/workflows").glob("*.yml"):
            paths = re.findall(r"(?:tools|scripts|test)/[A-Za-z0-9_./-]+\.(?:py|sh|ps1)\b", workflow.read_text(encoding="utf-8"))
            for path in paths:
                with self.subTest(workflow=workflow.name, path=path):
                    self.assertTrue(gate.needs_cpp(path))

    def test_workflow_bootstrap_uses_base_and_fails_open_without_executing_head(self):
        for name in ("ci", "asan", "performance", "ucrt-attribution"):
            workflow = (ROOT / f".github/workflows/{name}.yml").read_text(encoding="utf-8")
            script = run_block(workflow, "Classify PR or merge group diff" if name in ("ci", "performance")
                               else "Classify merge-base diff (all lanes for non-PR events)")
            for sensitive, missing, failed in ((False, False, False), (True, False, False),
                                               (False, True, False), (False, False, True)):
                with self.subTest(workflow=name, sensitive=sensitive, missing=missing, failed=failed), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    fixtures = (
                        'git() { case "$1" in\n'
                        'diff) test "$FAKE_SENSITIVE" = false;;\n'
                        'show) test "$FAKE_MISSING" = false || return 1; cat "$FAKE_BASE_SCRIPT";;\n'
                        '*) return 1;;\nesac; }\n'
                        'python3() { "$FAKE_PYTHON" -I -B "$@"; }\n'
                    )
                    base = root / "base.py"
                    base.write_text(
                        """import os, sys
assert sys.argv[1:] == ['classify', '--root', os.environ['GITHUB_WORKSPACE']]
if os.environ['FAKE_FAILED'] == 'true': raise SystemExit(1)
with open(os.environ['GITHUB_OUTPUT'], 'a', encoding="utf-8") as f:
    f.write('needs_cpp=false\\nneeds_python=true\\n')
""", encoding="utf-8"
                    )
                    # A PR tries to exempt itself; executing it would leave a marker.
                    head = root / "tools/ci/ci_paths.py"
                    head.parent.mkdir(parents=True)
                    marker = root / "head-executed"
                    head.write_text(f"from pathlib import Path\nPath({str(marker)!r}).touch()\n", encoding="utf-8")
                    output = root / "output"
                    env = dict(os.environ,
                               CI_EVENT="pull_request", CI_BASE_REF="devel", CI_REPOSITORY="owner/repo",
                               CI_HEAD_REPOSITORY="owner/repo", CI_BASE_SHA="base", CI_HEAD_SHA="head",
                               RUNNER_TEMP=root.as_posix(), GITHUB_WORKSPACE=root.as_posix(), GITHUB_OUTPUT=output.as_posix(),
                               FAKE_BASE_SCRIPT=base.as_posix(), FAKE_PYTHON=Path(sys.executable).as_posix(),
                               FAKE_SENSITIVE=str(sensitive).lower(),
                               FAKE_MISSING=str(missing).lower(), FAKE_FAILED=str(failed).lower())
                    subprocess.run([BASH, "-e", "-o", "pipefail", "-c", fixtures + script], env=env, check=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8")
                    self.assertFalse(marker.exists())
                    # The two-field base fixture predates heavy policy; every
                    # consumer must fail open instead of publishing partial data.
                    expected = ("needs_cpp=true\nneeds_python=true\nneeds_heavy=true\n"
                                "heavy_reason=classification_uncertain\n")
                    self.assertEqual(output.read_text(encoding="utf-8"), expected)

    def test_required_jobs_run_python_plan_on_mixed_changes_and_publish_route(self):
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        workflow += (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        for job in ("python-contracts", "windows-msvc-python-contracts"):
            # Split on a job boundary, not nested YAML mappings.
            body = re.split(r"\n  [\w-]+:\n", workflow.split(f"  {job}:\n", 1)[1])[0]
            job_condition = body.split("    if: ", 1)[1].splitlines()[0]
            for step in ("Install standalone Python test dependencies",
                         "Run standalone Python contracts (including CTest-registered suites)"):
                first_line = body.split(f"      - name: {step}\n", 1)[1].splitlines()[0].strip()
                # Linux gates the steps; Windows gates the entire companion.
                condition = first_line if job == "python-contracts" else re.search(
                    r"\((needs\.changes\.outputs\.needs_cpp .*?)\)", job_condition)[1]
                expression = condition.removeprefix("if: ").removeprefix("${{ ").removesuffix(" }}")
                for cpp, python in product(("true", "false", "", "unknown"), repeat=2):
                    for image in ("", "pulled"):
                        expected = cpp == "false" or python != "false"
                        if job == "python-contracts" and step.startswith("Install"):
                            # The golden path check runs on every change and needs the packages.
                            expected = not image
                        actual = expression.replace("needs.changes.outputs.needs_cpp", repr(cpp)).replace(
                            "needs.changes.outputs.needs_python", repr(python)).replace(
                            "env.CI_TOOLCHAIN_IMAGE", repr(image)).replace("||", "or").replace("&&", "and")
                        with self.subTest(job=job, step=step, cpp=cpp, python=python, image=image):
                            self.assertEqual(eval(actual, {"__builtins__": {}}), expected)
            self.assertIn("tools/ci/ci_paths.py python-tests", body)
        native = re.split(r"\n  [\w-]+:\n", workflow.split("  windows-msvc:\n", 1)[1])[0]
        self.assertIn("route: ${{ steps.route.outputs.route }}", native)
        self.assertIn('echo "$message" >> "$GITHUB_STEP_SUMMARY"', native)
        self.assertIn("native build skipped by Classify changed paths", native)

    def test_windows_python_contract_failure_is_independent_and_required(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        bodies = dict(re.findall(r"^  ([\w-]+):\n(.*?)(?=^  [\w-]+:\n|\Z)",
                                 workflow.split("\njobs:\n", 1)[1], re.MULTILINE | re.DOTALL))
        native = bodies["windows-msvc"]
        self.assertNotIn("Run standalone Python contracts", native)
        self.assertNotIn("Fail when standalone Python contracts failed", native)
        self.assertNotIn("steps.python-contracts", native)
        self.assertIn("Configure, build, and test", native)
        companion = bodies["windows-msvc-python-contracts"]
        self.assertIn("python -B tools/ci/ci_paths.py python-tests", companion)
        self.assertNotIn("continue-on-error", companion)
        self.assertNotRegex(companion, r"\bcmake\b|\bctest\b|matrix\.shard")
        aggregate = bodies["windows-msvc-result"]
        self.assertIn("needs: [changes, windows-msvc, windows-msvc-hosted-build, windows-msvc-hosted-tests, windows-msvc-python-contracts]", aggregate)
        self.assertIn("SHARD_RESULT: ${{ needs.windows-msvc-python-contracts.result }}", aggregate)
        self.assertIn("name: Require expected Python contracts", aggregate)

    def test_linux_python_contracts_have_an_independent_required_lane(self):
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        jobs = dict(re.findall(r"^  ([\w-]+):\n(.*?)(?=^  [\w-]+:\n|\Z)",
                               workflow.split("\njobs:\n", 1)[1], re.MULTILINE | re.DOTALL))
        lane = jobs["python-contracts"]
        for setting in ("name: Linux / Python contracts", "needs: changes",
                        "if: ${{ !cancelled() }}", "runs-on: ubuntu-24.04", "timeout-minutes: 20"):
            self.assertIn("    " + setting + "\n", lane)
        self.assertNotIn("strategy:", lane)
        self.assertNotIn("continue-on-error:", lane)
        self.assertNotIn("matrix.shard", lane)
        self.assertEqual(re.findall(r"^      - name: (.*)$", lane, re.MULTILINE), [
            "Reject draft pull requests", "Check out repository", "Select pinned Linux toolchain",
            "Install standalone Python test dependencies",
            "Check golden path records",
            "Run standalone Python contracts (including CTest-registered suites)",
        ])
        self.assertEqual(lane.split("    steps:\n", 1)[1].split("      - name: Select pinned", 1)[0],
                         jobs["linux"].split("    steps:\n", 1)[1].split(
                             "      - name: Record job start", 1)[0] +
                         "        with:\n          fetch-depth: 0\n")
        self.assertIn("      - name: Check golden path records\n", lane)
        # Replaying a hand-item record imports jsonschema, and the golden path check runs
        # whatever the change touches, so its packages must not wait for the Python lane.
        install = lane.split("      - name: Install standalone Python test dependencies\n", 1)[1]
        self.assertTrue(install.startswith("        if: ${{ env.CI_TOOLCHAIN_IMAGE == '' }}\n"))
        self.assertIn("CI_BASE_SHA: ${{ github.event.merge_group.base_sha || "
                      "github.event.pull_request.base.sha || github.event.before }}", lane)
        self.assertIn("git merge-base \"$CI_BASE_SHA\" HEAD", lane)
        self.assertIn("git archive --format=tar", lane)
        self.assertIn("runpy.run_module('tools.golden_path', run_name='__main__')", lane)
        self.assertIn("uses: ./tools/ci/packages", lane)
        self.assertIn("list: apt/python.txt", lane)
        self.assertCountEqual((ROOT / "tools/ci/packages/apt/python.txt").read_text(encoding="utf-8").split(),
                              ["python3-numpy", "python3-pil", "python3-jsonschema"])
        self.assertIn("run: python3 -B tools/ci/ci_paths.py python-tests --jobs 2\n", lane)
        self.assertNotIn("standalone Python", jobs["linux"])
        self.assertIn("    timeout-minutes: ${{ (github.ref_name == 'main' || "
                      "github.base_ref == 'main' || startsWith(github.head_ref, 'int/')) && 120 || 60 }}\n",
                      jobs["linux"])
        aggregate = jobs["linux-result"]
        self.assertIn("    needs: [changes, linux, python-contracts, anomaly-sweep]\n", aggregate)
        refusal = aggregate.split("      - name: Reject invalid dependencies\n", 1)[1].split(
            "      - name: ", 1)[0]
        self.assertIn("exit 1", refusal)
        self.assertNotIn("continue-on-error:", refusal)
        results = ("success", "failure", "cancelled", "skipped", "", "unknown")
        # Bound the complete grid to 432 cases; no shell launches are needed.
        for classification, native, python, cancelled in product(results, results, results, (False, True)):
            invalid = classification != "success" or native not in ("success", "skipped") or python != "success"
            for body, indent, expected in ((aggregate, 4, not cancelled or invalid), (refusal, 8, invalid)):
                condition = re.search(rf"^{' ' * indent}if: (.*)$", body, re.MULTILINE)[1]
                expression = condition.removeprefix("${{ ").removesuffix(" }}")
                for name, result in (("changes", classification), ("linux", native), ("python-contracts", python)):
                    expression = expression.replace(f"needs.{name}.result", repr(result))
                expression = expression.replace("needs.anomaly-sweep.result", repr("success"))
                expression = expression.replace("needs.changes.outputs.needs_cpp", repr("true"))
                expression = expression.replace("!cancelled()", repr(not cancelled)).replace("always()", "True")
                expression = expression.replace("&&", "and").replace("||", "or")
                with self.subTest(classification=classification, native=native, python=python,
                                  cancelled=cancelled, indent=indent):
                    self.assertEqual(bool(eval(expression, {"__builtins__": {}})), expected)

    def test_anomaly_shards_can_skip_only_on_the_non_native_route(self):
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        body = workflow.split("  linux-result:\n", 1)[1]
        refusal = body.split("      - name: Reject invalid dependencies\n", 1)[1]
        for cpp, result in product(("true", "false", ""), ("success", "skipped", "failure", "cancelled", "", "unknown")):
            invalid = result != "success" and (cpp != "false" or result != "skipped")
            for block, indent in ((body, 4), (refusal, 8)):
                expression = re.search(rf"^{' ' * indent}if: (.*)$", block, re.MULTILINE)[1]
                expression = expression.removeprefix("${{ ").removesuffix(" }}")
                expression = expression.replace("needs.anomaly-sweep.result", repr(result))
                expression = expression.replace("needs.changes.outputs.needs_cpp", repr(cpp))
                expression = re.sub(r"needs\.[\w-]+\.result", repr("success"), expression)
                expression = expression.replace("!cancelled()", "False").replace("always()", "True")
                expression = expression.replace("&&", "and").replace("||", "or")
                with self.subTest(cpp=cpp, result=result, indent=indent):
                    self.assertEqual(bool(eval(expression, {"__builtins__": {}})), invalid)

    def test_route_is_visible_in_log_summary_and_step_output(self):
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        workflow += (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        for job in ("linux", "windows-msvc"):
            script = run_block(workflow.split(f"  {job}:\n", 1)[1], "Report validation route")
            for cpp, route in (("false", "python-only"), ("true", "native"), ("", "native")):
                with self.subTest(job=job, cpp=cpp), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    env = dict(os.environ, NEEDS_CPP=cpp, GITHUB_OUTPUT=(root / "output").as_posix(),
                               GITHUB_STEP_SUMMARY=(root / "summary").as_posix())
                    result = subprocess.run([BASH, "-e", "-c", script], env=env, check=True,
                                            stdout=subprocess.PIPE, text=True, encoding="utf-8")
                    self.assertEqual((root / "output").read_text(encoding="utf-8"), f"route={route}\n")
                    self.assertEqual((root / "summary").read_text(encoding="utf-8"), result.stdout)
                    self.assertIn(f"route: {route}", result.stdout)
                    if cpp == "false":
                        self.assertIn("native build skipped by Classify changed paths", result.stdout)

    def test_job_routes_keep_draft_guards_and_fail_open_native_analysis(self):
        workflows = {
            name: (ROOT / f".github/workflows/{name}.yml").read_text(encoding="utf-8")
            for name in ("ci", "asan", "performance", "windows-build")
        }
        routes = (
            ("ci", "linux", "guarded-python"),
            ("ci", "python-contracts", "guarded-python"),
            ("windows-build", "windows-msvc", "ready-native-or-python"),
            ("ci", "gns-compile-probe", "ready-native"),
            ("ci", "diligent-rhi", "ready-native"),
            ("ci", "tidy-shard", "ready-native"),
            ("ci", "anomaly-sweep", "ready-native"),
            ("ci", "tidy", "aggregate"),
            ("ci", "linux-result", "required-aggregate"),
            ("windows-build", "windows-msvc-result", "required-aggregate"),
            ("windows-build", "windows-ucrt64-result", "required-aggregate"),
            ("asan", "asan-shard", "guarded-native"),
            ("asan", "asan", "required-aggregate"),
            ("performance", "preview-frame", "guarded-native"),
        )
        for workflow, job, route in routes:
            body = re.split(r"\n  [\w-]+:\n", workflows[workflow].split(f"  {job}:\n", 1)[1])[0]
            condition = re.search(r"^    if: (.*)$", body, re.MULTILINE)[1]
            condition = condition.replace("(github.event_name != 'pull_request' || (github.event.pull_request.head.repo.full_name == github.repository && contains(github.event.pull_request.labels.*.name, 'windows-proof'))) && (", "(")
            # Assume an admitted ci:asan event; the label grid lives in the workflow policy tests.
            condition = condition.replace("(github.event_name != 'pull_request' || (contains(github.event.pull_request.labels.*.name, 'ci:asan') && (github.event.action != 'labeled' || github.event.label.name == 'ci:asan'))) && (", "(")
            expression = condition.removeprefix("${{ ").removesuffix(" }}")
            # Missing/failed classifier output is represented by the empty string.
            # Static analysis and the GNS probe read the narrower native route on the same axis.
            for event, action, base_changed in product(
                    ("pull_request", "push", "schedule", "workflow_dispatch"),
                    ("synchronize", "edited"), (False, True)):
                for draft in (True, False, None):
                    for cpp, python in product(("true", "false", ""), ("true", "false", "")):
                        for cancelled in (False, True):
                            ready = event != "pull_request" or draft is False
                            if route == "required-aggregate":
                                expected = not cancelled
                            elif route == "aggregate":
                                expected = not cancelled and ready
                            elif route == "guarded-python":
                                expected = not cancelled
                            elif route == "guarded-native":
                                expected = not cancelled and (not ready or cpp != "false")
                            elif route == "ready-native-or-python":
                                # MSVC also carries the standalone Python contracts.
                                expected = not cancelled and ready and (cpp != "false" or python != "false")
                            else:
                                expected = not cancelled and ready and cpp != "false"
                            actual = expression.replace("github.event.action", repr(action)).replace(
                                "github.event.changes.base", repr(base_changed))
                            actual = re.sub(r"needs\.[\w-]+\.result", repr("success"), actual).replace(
                                "toJSON(github.event.pull_request.draft)", repr(json.dumps(draft))
                            ).replace("!cancelled()", repr(not cancelled)).replace(
                                "always()", "True"
                            ).replace("github.event_name", repr(event)).replace(
                                "github.event.pull_request.draft", repr(draft)
                            ).replace("needs.changes.result", repr("success")).replace(
                                "needs.asan-shard.result", repr("success")
                            ).replace("needs.tidy-shard.result", repr("success")
                            ).replace("needs.changes.outputs.head_sha", repr("a" * 40)
                            ).replace("needs.changes.outputs.needs_cpp", repr(cpp)).replace(
                                "needs.changes.outputs.needs_native", repr(cpp)).replace(
                                "needs.changes.outputs.needs_python", repr(python)).replace(
                                "== false", "== False"
                            ).replace("!= false", "!= False").replace("&&", "and").replace("||", "or")
                            with self.subTest(workflow=workflow, job=job, event=event,
                                              draft=draft, cpp=cpp, python=python, cancelled=cancelled,
                                              action=action, base_changed=base_changed):
                                self.assertEqual(eval(actual, {"__builtins__": {}}), expected)

    def test_ucrt64_producer_and_gate_preserve_main_prs_and_classified_routes(self):
        workflow = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        producer = re.split(r"\n  [\w-]+:\n", workflow.split("  windows-ucrt64:\n", 1)[1])[0]
        aggregate = re.split(r"\n  [\w-]+:\n", workflow.split("  windows-ucrt64-result:\n", 1)[1])[0]
        gate_step = aggregate.split("      - name: Require expected producers and route\n", 1)[1].split(
            "      - name:", 1)[0]
        condition = re.search(r"^    if: (.*)$", producer, re.MULTILINE)[1]
        bindings = dict(re.findall(r"^          ([A-Z_]+): (.*)$", gate_step, re.MULTILINE))
        command = shlex.split(" ".join(re.search(r"        run: >-\n((?:          .*\n)+)", gate_step)[1].splitlines()))
        self.assertEqual(command[:3], ["python3", "tools/ci/ctest_shards.py", "gate"])
        self.assertEqual(bindings["NEEDS_CPP"], "${{ needs.changes.outputs.needs_cpp }}")

        def evaluate(expression, context):
            expression = expression.removeprefix("${{ ").removesuffix(" }}")
            expression = re.sub(r"\b(?:github|needs|inputs)\.[\w.*-]+",
                                lambda match: repr(context[match[0]]), expression)
            expression = expression.replace("!cancelled()", "True").replace("== false", "== False")
            return eval(expression.replace("&&", "and").replace("||", "or"),
                        {"__builtins__": {}, "contains": lambda labels, label: label in labels})

        # 960 contexts x 6 classifications x 6 producer results; no subprocess per case.
        for event, base, cpp, draft, label, paths in product(
                ("pull_request", "push", "workflow_dispatch", "schedule"), ("main", "devel"),
                ("true", "false", "", "unknown"), (False, True, None), (False, True),
                ("true", "false", "", "unknown", "TRUE")):
            enabled = cpp != "false" and (event in ("pull_request", "workflow_dispatch", "schedule")
                                         or (event == "push" and base == "main"))
            authorized = event != "pull_request" or label
            ready = event != "pull_request" or draft is False
            context = {
                "github.event_name": event, "github.base_ref": base, "github.ref": f"refs/heads/{base}",
                "github.event.action": "synchronize", "github.event.changes.base": "",
                "github.event.pull_request.draft": draft,
                "github.event.pull_request.labels.*.name": ("windows-proof",) if label else (),
                "github.event.pull_request.head.repo.full_name": "owner/repo", "github.repository": "owner/repo",
                "needs.changes.outputs.head_sha": "a" * 40, "needs.changes.result": "success",
                "needs.changes.outputs.needs_cpp": cpp,
                "inputs.qualification_capture": False,
            }
            with self.subTest(event=event, base=base, cpp=cpp, draft=draft, label=label, paths=paths):
                self.assertEqual(evaluate(condition, context), enabled and ready and authorized)
                self.assertEqual(evaluate(bindings["CI_ENABLED"], context), enabled)
                for classification, result in product(
                        ("success", "failure", "cancelled", "skipped", "", "unknown"),
                        ("success", "failure", "cancelled", "skipped", "", "unknown")):
                    inputs = {**context, "needs.changes.result": classification,
                              "needs.windows-ucrt64.result": result}
                    env = {key: str(evaluate(expr, inputs)).lower() if expr.startswith("${{") else expr.strip('"')
                           for key, expr in bindings.items()}
                    arguments = {flag.removeprefix("--"): env[argument.removeprefix("$")]
                                 for flag, argument in zip(command[3::2], command[4::2])}
                    accepted = (classification == "success" and ready
                                and result == ("success" if enabled else "skipped"))
                    if accepted:
                        self.assertEqual(shards.gate(**arguments), "sharded" if enabled else "skipped")
                    else:
                        with self.assertRaises(ValueError, msg=repr(arguments)):
                            shards.gate(**arguments)

    def test_required_aggregate_graph_keeps_dependency_failures_reachable(self):
        for filename, producer, aggregate in (
            ("ci", "linux", "linux-result"),
            ("windows-build", "windows-msvc", "windows-msvc-result"),
            ("windows-build", "windows-ucrt64", "windows-ucrt64-result"),
            ("ci", "tidy-shard", "tidy"),
            ("asan", "asan-shard", "asan"),
        ):
            workflow = (ROOT / f".github/workflows/{filename}.yml").read_text(encoding="utf-8")
            body = re.split(r"\n  [\w-]+:\n", workflow.split(f"  {aggregate}:\n", 1)[1])[0]
            condition = re.search(r"^    if: (.*)$", body, re.MULTILINE)[1]
            for classification in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                for result in ("success", "failure", "cancelled", "skipped", "", "unknown"):
                    invalid = classification != "success" or result not in ("success", "skipped")
                    for workflow_cancelled in (False, True):
                        expression = condition.replace("(github.event_name != 'pull_request' || (github.event.pull_request.head.repo.full_name == github.repository && contains(github.event.pull_request.labels.*.name, 'windows-proof'))) && (", "(").removeprefix("${{ ").removesuffix(" }}")
                        # The ASan admission is true on push; its label grid lives in test_workflow_policy.
                        expression = expression.replace("(github.event_name != 'pull_request' || (contains(github.event.pull_request.labels.*.name, 'ci:asan') && (github.event.action != 'labeled' || github.event.label.name == 'ci:asan'))) && (", "(")
                        expression = expression.replace("!cancelled()", repr(not workflow_cancelled))
                        expression = expression.replace("always()", "True").replace("failure()", repr("failure" in (classification, result)))
                        expression = expression.replace("needs.changes.result", repr(classification))
                        expression = expression.replace(f"needs.{producer}.result", repr(result))
                        # The pull-request fast lane has its own failure coverage in
                        # test_workflow_policy; here it is a passing dependency.
                        expression = expression.replace("needs.fast-lane.result", repr("success"))
                        expression = expression.replace("needs.python-contracts.result", repr("success"))
                        expression = expression.replace("needs.anomaly-sweep.result", repr("success"))
                        expression = expression.replace("needs.changes.outputs.needs_cpp", repr("true"))
                        expression = expression.replace("needs.changes.outputs.needs_native", repr("true"))
                        for dependency in ("hosted-build", "hosted-tests", "python-contracts"):
                            expression = expression.replace(f"needs.windows-msvc-{dependency}.result", repr("success"))
                        expression = expression.replace("github.event_name", repr("push"))
                        expression = expression.replace("github.event.pull_request.draft", "False")
                        expression = expression.replace("== false", "== False").replace("&&", "and").replace("||", "or")
                        with self.subTest(job=aggregate, classification=classification,
                                          result=result, cancelled=workflow_cancelled):
                            self.assertEqual(bool(eval(expression, {"__builtins__": {}})),
                                             not workflow_cancelled or invalid)

    def test_new_files_in_covered_directories_require_builds(self):
        for path in gate.PYTHON_MODULES | gate.AUTHORING_PYTHON_FILES:
            unknown = str(Path(path).parent / "new_native_tool.py")
            with self.subTest(path=unknown):
                self.assertTrue(gate.needs_cpp(unknown))

    def test_installed_prefab_service_modules_require_builds(self):
        # The gate packages every service module; helper tests alone cannot cover
        # its execution with the native processor and installed ECS consumer.
        for module in (ROOT / "tools/blender/authoring/service/luminumbra_author").glob("*.py"):
            with self.subTest(path=module):
                self.assertTrue(gate.needs_cpp(module.relative_to(ROOT).as_posix()))

    def test_fork_or_missing_repository_identity_runs_everything(self):
        for repository, head_repository in (
            ("owner/repo", "fork/repo"), ("", "owner/repo"), ("owner/repo", ""), ("", ""),
        ):
            with self.subTest(repository=repository, head_repository=head_repository), patch.object(
                gate, "changed_paths", return_value=["docs/development.md"]
            ) as diff:
                self.assertEqual(self.classify_lanes(
                    ROOT, "pull_request", "base", "head", repository, head_repository,
                ), (True, True))
                diff.assert_not_called()
        self.history.assert_not_called()

    def test_shallow_or_unavailable_history_runs_everything(self):
        for outcome in ("true\n", "", "unexpected\n", OSError("missing git"),
                        subprocess.CalledProcessError(1, "git")):
            with self.subTest(outcome=outcome), patch.object(gate, "changed_paths") as diff:
                self.history.side_effect = outcome if isinstance(outcome, Exception) else None
                self.history.return_value = outcome
                self.assertEqual(self.classify_lanes(
                    ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo",
                ), (True, True))
                self.history.assert_called_with(
                    ["git", "rev-parse", "--is-shallow-repository"], cwd=ROOT, text=True, encoding="utf-8",
                )
                diff.assert_not_called()

    def test_pr_cli_passes_repository_identity(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(gate, "changed_paths", return_value=[
            "docs/development.md",
        ]):
            output = Path(directory) / "output"
            with patch.object(sys, "argv", [
                "ci_paths.py", "classify", "--event", "pull_request",
                "--base-ref", "devel", "--base", "base", "--head", "head", "--repository", "owner/repo",
                "--head-repository", "owner/repo", "--output", str(output),
            ]):
                self.assertEqual(gate.main(), 0)
            self.assertEqual(output.read_text(encoding="utf-8"), "needs_cpp=false\nneeds_python=true\nneeds_heavy=false\nheavy_reason=reviewed_presentation_or_docs\n")

    def test_cli_uses_hosted_base_ref_for_older_workflow_callers(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(gate, "changed_paths", return_value=["README.md"]):
            output = Path(directory) / "output"
            with patch.dict(os.environ, {"GITHUB_BASE_REF": "devel"}, clear=True), patch.object(sys, "argv", [
                "ci_paths.py", "classify", "--event", "pull_request", "--base", "base", "--head", "head",
                "--repository", "owner/repo", "--head-repository", "owner/repo", "--output", str(output),
            ]):
                self.assertEqual(gate.main(), 0)
            self.assertIn("needs_heavy=false\n", output.read_text(encoding="utf-8"))

    def test_unavailable_or_empty_diff_fails_open(self):
        for error in (OSError("missing git"), subprocess.CalledProcessError(1, "git")):
            with patch.object(gate, "changed_paths", side_effect=error):
                self.assertEqual(self.classify_lanes(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo"), (True, True))
        with patch.object(gate, "changed_paths", return_value=[]):
            self.assertEqual(self.classify_lanes(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo"), (True, True))
        self.assertEqual(self.classify_lanes(ROOT, "pull_request", "", "head", "owner/repo", "owner/repo"), (True, True))

    def test_diff_uses_merge_base_and_preserves_deleted_and_unusual_names(self):
        with patch.object(gate.subprocess, "check_output", side_effect=[
            "ancestor\n", b"src/old.cpp\0docs/new name\nfile.md\0",
        ]) as git:
            self.assertEqual(gate.changed_paths(ROOT, "base", "head"), [
                "src/old.cpp", "docs/new name\nfile.md",
            ])
            self.assertEqual(git.call_args_list[0].args[0], ["git", "merge-base", "base", "head"])
            self.assertEqual(git.call_args_list[1].args[0], [
                "git", "diff", "--name-only", "--no-renames", "-z", "ancestor", "head", "--",
            ])

    def test_heavy_exemptions_are_exact_reviewed_members_only(self):
        for path in gate.HEAVY_EXEMPT_FILES:
            with self.subTest(path=path), patch.object(gate, "changed_paths", return_value=[path]):
                self.assertTrue((ROOT / path).is_file())
                self.assertFalse(gate.needs_heavy(path))
                self.assertEqual(gate.classify(ROOT, "pull_request", "base", "head", "owner/repo",
                                               "owner/repo", "devel")[2:],
                                 (False, "reviewed_presentation_or_docs"))
                self.assertTrue(gate.needs_heavy(path + ".unknown"))

    def test_every_sensitive_family_unknown_and_persistence_tooling_require_full(self):
        paths = (
            "src/luminumbra_common/core/World.cpp", "src/luminumbra_common/new.md",
            "src/luminumbra_server/main.cpp", "src/luminumbra_client/ui/components/game/WorldList.cpp",
            "src/luminumbra_client/world/WorldgenOverride.cpp", "include/shared.h",
            "test/common/SimBudgetWorldParity_test.cpp", "test/fixtures/world.json",
            "worlds/demo.json", "data/demo.json", "config/demo.json", "vendor/new.txt",
            "third_party/new.txt", "vcpkg/new.txt", "deps/new.txt", "vcpkg.json",
            "CMakeLists.txt", "CMakePresets.json", "cmake/Options.cmake",
            "tools/ci/ci_paths.py", ".github/workflows/ci.yml", "scripts/check.py",
            "tools/persistence/save_receipt.py", "tools/persistence/test_save_receipt.py",
            "docs/new.md", "unknown", "0", "", "../README.md",
            *gate.CI_ENTRYPOINTS,
        )
        for path in paths:
            for changes in ([path], ["README.md", path], [path, "docs/development.md"]):
                with self.subTest(changes=changes), patch.object(gate, "changed_paths", return_value=changes):
                    policy = gate.classify(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel")
                    self.assertTrue(policy[0])
                    self.assertEqual(policy[2:], (True, "heavy_sensitive_paths"))

    def test_full_events_and_main_or_missing_base_ignore_exempt_diff(self):
        for event, base in (("push", "devel"), ("push", "main"), ("workflow_dispatch", "devel"),
                            ("pull_request", "main"), ("pull_request", ""), ("pull_request", "unknown")):
            with self.subTest(event=event, base=base), patch.object(gate, "changed_paths") as diff:
                result = gate.classify(ROOT, event, "base", "head", "owner/repo", "owner/repo", base)
                self.assertEqual(result[:3], (True, True, True))
                diff.assert_not_called()

    def test_fork_missing_metadata_empty_invalid_diff_keep_heavy(self):
        for repo, head_repo, base, head, outcome in (
                ("owner/repo", "fork/repo", "base", "head", ["README.md"]),
                ("", "", "base", "head", ["README.md"]),
                ("owner/repo", "owner/repo", "", "head", ["README.md"]),
                ("owner/repo", "owner/repo", "base", "", ["README.md"]),
                ("owner/repo", "owner/repo", "base", "head", []),
                ("owner/repo", "owner/repo", "base", "head", OSError("diff unavailable"))):
            with self.subTest(outcome=outcome), patch.object(gate, "changed_paths") as diff:
                if isinstance(outcome, Exception):
                    diff.side_effect = outcome
                else:
                    diff.return_value = outcome
                self.assertTrue(gate.classify(ROOT, "pull_request", base, head, repo, head_repo, "devel")[2])

    def test_moves_and_deletions_use_both_paths_with_or_semantics(self):
        for paths in (["README.md", "src/luminumbra_common/deleted.cpp"],
                      ["src/luminumbra_common/deleted.cpp", "README.md"],
                      ["tools/persistence/save_receipt.py"]):
            with patch.object(gate.subprocess, "check_output", side_effect=[
                "false\n", "ancestor\n", b"\0".join(path.encode() for path in paths) + b"\0",
            ]):
                self.assertTrue(gate.classify(ROOT, "pull_request", "base", "head", "owner/repo", "owner/repo", "devel")[2])

    def test_windows_and_posix_plans_have_identical_coverage(self):
        with patch.object(gate.os, "name", "posix"):
            posix_commands = gate.python_test_commands(ROOT)
        with patch.object(gate.os, "name", "nt"):
            commands = gate.python_test_commands(ROOT)
        self.assertEqual(commands, posix_commands)
        self.assertEqual(len(commands), len(set(commands)))
        self.assertIn(("tools/ci/test_tidy_cache.py",), commands)
        for test in gate.PYTHON_TESTS:
            self.assertIn((test,), commands)

    def test_performance_lane_selects_every_registered_render_runner_case(self):
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        cases = re.findall(r'"(Render\w+);test_\w+"', cmake)
        self.assertTrue(cases)
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        body = run_block(workflow, "Test native render runner")
        selection = re.search(r"-R '([^']+)'", body)
        self.assertIsNotNone(selection)
        for case in cases:
            with self.subTest(case=case):
                self.assertIsNotNone(re.fullmatch(selection.group(1), case))

    def test_standalone_plan_covers_ctest_python_contracts_without_native_runner(self):
        commands = gate.python_test_commands(ROOT)
        for test in (
            "tools/ci/test_check_pinned_source_links.py",
            "test/rendering/test_upload_budget_wiring.py",
            "test/rendering/test_cave_flourish_world_reset_contract.py",
            "test/rendering/test_gl_name_scan_wiring.py",
            "test/rendering/test_lighting_adr.py",
            "test/tools/test_runtime_config_contract.py", "test/tools/check_profiler_contract.py",
            "test/tools/check_audio_shutdown_contract.py", "tools/ci/test_audio_propagation_metrics.py",
            "tools/ci/test_jolt_startup.py", "tools/gates/test_common_library_isa.py",
            "tools/ci/test_rmlui_source.py", "tools/ci/test_local_rmlui_recipe.py",
            "tools/ci/test_ci_paths.py", "tools/ci/test_qualification_capture.py",
            "tools/ci/test_check_acceptance_matrix.py",
            "tools/ci/test_asan_shards.py", "tools/ci/test_ctest_shards.py",
            "tools/ci/test_workflow_policy.py",
            "tools/perf/test_capture_sim_budget.py", "tools/perf/test_foliage_evidence.py",
            "tools/perf/test_terrain_aovs.py", "tools/perf/test_render_runner_evidence.py",
            "tools/perf/test_check_gl_debug_log.py", "tools/perf/test_summarize_process_receipts.py",
            "tools/perf/test_check_gpu_pass_timing.py",
            "tools/release/test_sbom.py", "tools/persistence/test_save_receipt.py",
            "tools/rendering/acceptance/test_scene_matrix.py",
            "tools/ci/test_check_acceptance_matrix.py",
            "tools/gates/test_station_discovery.py",
            "tools/perf/test_check_gl_debug_log.py",
            "tools/perf/test_check_gpu_pass_timing.py",
            "tools/perf/test_plan_qualification.py",
            "tools/perf/test_run_qualification.py",
            "tools/perf/test_summarize_process_receipts.py",
        ):
            with self.subTest(test=test):
                self.assertIn((test,), commands)
        self.assertIn(("tools/timelapse.py", "--selftest"), commands)
        self.assertNotIn(("tools/perf/test_render_runner.py",), commands)
        for command in commands:
            self.assertTrue((ROOT / command[0]).is_file(), command)

def wait_until_gone(pid, seconds=HANG_GUARD_SECONDS):
    """Whether pid is gone within seconds; a delivered SIGKILL takes a moment to take effect."""
    deadline = time.monotonic() + seconds
    while pid_alive(pid):
        if time.monotonic() > deadline:
            return False
        time.sleep(0.02)
    return True


class FakeProcess:
    """A stand-in for subprocess.Popen driven by the signals the lane delivers.

    A stubborn process ignores SIGINT and SIGTERM; SIGKILL always ends it. The calls list
    records the signals in order. wait() never sleeps: an unfinished process times out at once.
    """

    def __init__(self, stubborn=False):
        self.stubborn = stubborn
        self.exited = threading.Event()
        self.calls = []

    def deliver(self, name):
        self.calls.append(name)
        if name == "SIGKILL" or not self.stubborn:
            self.exited.set()

    def poll(self):
        return -9 if self.exited.is_set() else None

    def wait(self, timeout=None):
        if not self.exited.is_set():
            if timeout is not None:
                raise subprocess.TimeoutExpired("fake", timeout)
            self.exited.wait(HANG_GUARD_SECONDS)
        return -9


def fake_signals():
    """Route the lane's signalling helpers to FakeProcess.deliver()."""
    return (patch.object(gate, "_interrupt", lambda process: process.deliver("SIGINT")),
            patch.object(gate, "_stop_tree",
                         lambda process, force: process.deliver("SIGKILL" if force else "SIGTERM")))


def pid_alive(pid):
    """Whether pid is a live process; a zombie waiting to be reaped counts as gone."""
    try:
        state = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8").rsplit(") ", 1)[1].split()[0]
        return state != "Z"
    except FileNotFoundError:
        return False
    except (OSError, IndexError):
        pass
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


class PythonTestsRunnerTests(unittest.TestCase):
    """The python-tests lane runs a temp root with fake scripts, never the real list."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)

    def script(self, name, body):
        (self.root / name).write_text(body, encoding="utf-8")
        return (name,)

    def test_windows_lane_owns_a_console_only_when_missing(self):
        import ctypes
        for attached in (False, True):
            for jobs in (1, 2):
                for failure in (None, RuntimeError, KeyboardInterrupt):
                    with self.subTest(attached=attached, jobs=jobs, failure=failure):
                        api = Mock()
                        api.GetConsoleCP.return_value = 65001 if attached else 0
                        api.AllocConsole.return_value = 1
                        api.GetStdHandle.side_effect = (None, 102, 103)
                        with patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                                patch.object(gate.os, "name", "nt"), \
                                patch.object(gate, "_run_python_tests", create=True,
                                             side_effect=failure, return_value=19) as run:
                            if failure:
                                with self.assertRaises(failure):
                                    gate.run_python_tests(self.root, [], jobs)
                            else:
                                self.assertEqual(gate.run_python_tests(self.root, [], jobs), 19)
                            run.assert_called_once_with(self.root, [], jobs, gate.PYTHON_TESTS_SERIAL_ONLY)
                        self.assertEqual(api.AllocConsole.call_count, int(not attached))
                        self.assertEqual(api.FreeConsole.call_count, int(not attached))
                        expected = [] if attached else [(0xFFFFFFF6, None), (0xFFFFFFF5, 102), (0xFFFFFFF4, 103)]
                        self.assertEqual([call.args for call in api.SetStdHandle.call_args_list], expected)
                        self.assertEqual(api.GetStdHandle.call_count, len(expected))

    def test_missing_console_allocation_failure_refuses_before_launch(self):
        import ctypes
        api = Mock()
        api.GetConsoleCP.return_value = 0
        api.AllocConsole.return_value = 0
        with patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                patch.object(gate.os, "name", "nt"), \
                patch.object(gate, "_run_python_tests", create=True) as run:
            with self.assertRaisesRegex(OSError, "console"):
                gate.run_python_tests(self.root, [], 2)
        run.assert_not_called()
        api.FreeConsole.assert_not_called()

    def test_owned_console_release_failure_is_reported_after_lane_finishes(self):
        import ctypes
        api = Mock()
        api.GetConsoleCP.return_value = 0
        api.AllocConsole.return_value = 1
        api.FreeConsole.return_value = 0
        def release():
            run.assert_called_once()
            return 0
        with patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                patch.object(gate.os, "name", "nt"), \
                patch.object(gate, "_run_python_tests", return_value=0) as run:
            api.FreeConsole.side_effect = release
            with self.assertRaisesRegex(OSError, "release owned console"):
                gate.run_python_tests(self.root, [], 2)
        api.FreeConsole.assert_called_once_with()

    def test_console_standard_handle_failures_refuse_before_launch(self):
        import ctypes
        from ctypes import wintypes
        for inspect in (False, True):
            for index in range(3):
                with self.subTest(inspect=inspect, index=index):
                    api = Mock()
                    api.GetConsoleCP.return_value = 0
                    handles = [101, 102, 103]
                    restored = [1, 1, 1]
                    if inspect:
                        handles[index] = wintypes.HANDLE(-1).value
                    else:
                        restored[index] = 0
                    api.GetStdHandle.side_effect = handles
                    api.SetStdHandle.side_effect = restored
                    with patch.object(ctypes, "WinDLL", return_value=api, create=True), \
                            patch.object(gate.os, "name", "nt"), \
                            patch.object(gate, "_run_python_tests") as run:
                        with self.assertRaisesRegex(OSError, "standard handles"):
                            gate.run_python_tests(self.root, [], 2)
                    run.assert_not_called()
                    self.assertEqual(api.AllocConsole.call_count, int(not inspect))
                    self.assertEqual(api.SetStdHandle.call_count, 0 if inspect else 3)
                    self.assertEqual(api.FreeConsole.call_count, int(not inspect))

    @contextlib.contextmanager
    def break_launcher(self):
        """Exercise the Windows launcher in real children on either platform.

        POSIX has no SIGBREAK: expose SIGUSR1 under that name in the parent and
        before the child's bootstrap executes. No mock crosses the process boundary.
        """
        if os.name == "nt":
            yield
            return
        original_popen = subprocess.Popen

        def spawn(argv, **kwargs):
            if len(argv) > 3 and argv[2] == "-c":
                argv = [*argv[:3], "import signal; signal.SIGBREAK = signal.SIGUSR1\n" + argv[3], *argv[4:]]
            return original_popen(argv, **kwargs)

        with patch.object(signal, "SIGBREAK", signal.SIGUSR1, create=True), \
                patch.object(gate.subprocess, "Popen", spawn):
            yield

    def test_break_launcher_wakes_blocking_waits_with_sigint(self):
        # #2141: a Python SIGBREAK handler never wakes CPython's Windows waits
        # (time.sleep wakes only on the SIGINT event), so a child blocked in one
        # was killed at the grace deadline without cleanup. The launcher must turn
        # CTRL_BREAK_EVENT into raise(SIGINT) from a console control handler.
        with patch.object(signal, "SIGBREAK", getattr(signal, "SIGBREAK", signal.SIGTERM), create=True):
            argv = gate._python_test_argv(("test_x.py",))
        self.assertEqual(argv[2], "-c")
        tree = ast.parse(argv[3])
        windows = [node for node in ast.walk(tree) if isinstance(node, ast.If)
                   and ast.unparse(node.test) == "os.name == 'nt'"]
        self.assertEqual(len(windows), 1, argv[3])
        body = ast.Module(body=windows[0].body, type_ignores=[])
        handlers = [node for node in ast.walk(body) if isinstance(node, ast.FunctionDef)]
        self.assertEqual(len(handlers), 1, argv[3])
        handler = ast.unparse(handlers[0])
        self.assertIn("ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_ulong)", handler)
        self.assertIn("if kind != signal.CTRL_BREAK_EVENT:\n        return 0", handler)
        self.assertIn("signal.raise_signal(signal.SIGINT)\n    return 1", handler)
        registration = ast.unparse(body)
        self.assertIn(f"SetConsoleCtrlHandler({handlers[0].name}, 1)", registration)
        self.assertIn(f"sys._ci_break_to_sigint = {handlers[0].name}", registration)
        source = argv[3]
        self.assertLess(source.index("SetConsoleCtrlHandler("), source.index("runpy.run_path("))

    def test_break_interrupt_runs_finally_in_real_buffered_child(self):
        command = self.script("test_break.py", (
            "import os, pathlib, signal, time\n"
            "handler = signal.getsignal(getattr(signal, 'SIGBREAK', signal.SIGTERM))\n"
            "assert callable(handler), 'SIGBREAK handler is not callable'\n"
            "try:\n"
            "    if os.name == 'nt':\n"
            "        pathlib.Path('break.ready').write_text('ready', encoding='utf-8')\n"
            "        for _ in range(600): time.sleep(0.05)\n"
            "    else:\n"
            "        handler(signal.SIGBREAK, None)\n"
            "finally:\n"
            "    print('finally ran', flush=True)\n"
            "    pathlib.Path('break.cleaned').write_text('cleaned', encoding='utf-8')\n"
        ))
        with self.break_launcher():
            if os.name == "nt":
                code, _, out, err = self.run_real_interrupted_lane([command], ["break.ready"])
                self.assertEqual(code, 130, out + err)
            else:
                processes = gate.ActiveProcesses()
                self.addCleanup(processes.stop)
                code, out, _ = gate._run_python_test_buffered(self.root, command, processes)
                self.assertNotEqual(code, 0, out)
                self.assertIn("KeyboardInterrupt", out)
        self.assertIn("finally ran", out)
        self.assertEqual((self.root / "break.cleaned").read_text(encoding="utf-8"), "cleaned")

    def test_break_launcher_preserves_script_arguments_and_exit_codes(self):
        (self.root / "nested").mkdir()
        (self.root / "nested/sibling.py").write_text("VALUE = 'sibling imported'\n", encoding="utf-8")
        arguments = ("", "--flag", "space and unicode \u00e9", "3")
        for jobs, tail in ((1, False), (2, False), (2, True)):
            for ending, expected in (("pass", 0), ("raise RuntimeError('failure')", 1),
                                     ("raise SystemExit(3)", 3)):
                with self.subTest(jobs=jobs, tail=tail, ending=ending):
                    command = (*self.script("nested/test script.py", (
                        "import __main__, json, os, pathlib, signal, sys\n"
                        "import sibling\n"
                        "handler = signal.getsignal(getattr(signal, 'SIGBREAK', signal.SIGTERM))\n"
                        "assert callable(handler), 'SIGBREAK handler is not callable'\n"
                        "pathlib.Path('execution.json').write_text(json.dumps([\n"
                        "    sys.argv, __name__, __main__.__dict__ is globals(), os.getcwd(),\n"
                        "    sys.flags.dont_write_bytecode, sys.flags.isolated, sibling.VALUE]), encoding='utf-8')\n"
                    ) + ending + "\n"), *arguments)
                    children = []
                    original_popen = subprocess.Popen

                    def record(argv, **kwargs):
                        child = original_popen(argv, **kwargs)
                        children.append(child)
                        self.addCleanup(self.reap_child, child)
                        return child

                    with patch.object(gate.subprocess, "Popen", record), self.break_launcher(), \
                            contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                        code = gate.run_python_tests(self.root, [command], jobs, (command,) if tail else ())
                    self.assertEqual(code, int(expected != 0))
                    self.assertEqual([child.returncode for child in children], [expected])
                    # run_path names the absolute script in argv[0], as `python <absolute path>` does.
                    script = os.path.abspath(os.path.join(self.root, command[0]))
                    self.assertEqual(json.loads((self.root / "execution.json").read_text(encoding="utf-8")), [
                        [script, *command[1:]], "__main__", True, str(self.root), 1, 0, "sibling imported",
                    ])
                    self.assertFalse((self.root / "nested/__pycache__").exists())

    def test_break_launcher_reports_missing_and_invalid_scripts(self):
        self.script("invalid.py", "this is not valid Python!\n")
        for name in ("missing.py", "invalid.py"):
            with self.subTest(name=name), self.break_launcher():
                processes = gate.ActiveProcesses()
                self.addCleanup(processes.stop)
                code, out, _ = gate._run_python_test_buffered(self.root, (name,), processes)
                self.assertNotEqual(code, 0, out)
                self.assertIn("SyntaxError" if name == "invalid.py" else "No such file", out)

    def test_break_launcher_turns_ctrl_break_into_sigint_on_windows(self):
        # CPython on Windows wakes time.sleep and other blocking waits only for SIGINT;
        # a SIGBREAK handler alone runs only after the wait returns, long after the
        # lane's grace period. Run the Windows bootstrap with recorded Win32 and signal
        # calls: it must register a console handler that raises SIGINT for Ctrl+Break.
        registered, raised = [], []

        class Kernel32:
            def SetConsoleCtrlHandler(self, handler, add):
                registered.append((handler, add))
                return 1

        def windll(name):
            self.assertEqual(name, "kernel32")
            return Kernel32()

        fake_ctypes = SimpleNamespace(c_int=object(), c_ulong=object(), WinDLL=windll,
                                      WINFUNCTYPE=lambda *types: (lambda function: function))
        fake_signal = SimpleNamespace(
            SIGINT=signal.SIGINT, SIGBREAK=21, CTRL_C_EVENT=0, CTRL_BREAK_EVENT=1,
            default_int_handler=signal.default_int_handler,
            signal=lambda number, handler: None, raise_signal=raised.append)
        with patch.object(gate.signal, "SIGBREAK", 21, create=True):
            argv = gate._python_test_argv(("test_script.py", "--flag"))
        self.assertEqual(argv[:3], [sys.executable, "-B", "-c"])
        with patch.dict(sys.modules, ctypes=fake_ctypes, signal=fake_signal), \
                patch.object(os, "name", "nt"), patch.object(sys, "path", list(sys.path)), \
                patch.object(sys, "argv", ["-c", "test_script.py", "--flag"]), \
                patch("runpy.run_path") as run_path:
            exec(compile(argv[3], "<bootstrap>", "exec"), {"__name__": "__main__"})
        run_path.assert_called_once_with(os.path.abspath("test_script.py"), run_name="__main__")
        self.assertEqual(len(registered), 1, "no console control handler was registered")
        handler, add = registered[0]
        self.assertTrue(add)
        self.assertFalse(handler(fake_signal.CTRL_C_EVENT))
        self.assertEqual(raised, [])
        self.assertTrue(handler(fake_signal.CTRL_BREAK_EVENT))
        self.assertEqual(raised, [signal.SIGINT])

    def test_break_launcher_gives_scripts_an_absolute_file_path(self):
        # A direct `python test_x.py` launch makes __main__.__file__ absolute; run_path keeps
        # whatever path it is given. With the lane's relative command and cwd=root, a test
        # that ran a sibling script from another directory (release_cut.py from a temporary
        # checkout) failed every such case on Windows only: "can't open file".
        command = self.script("test_file_path.py", (
            "import json, os, pathlib, sys\n"
            "here = __file__\n"
            "os.chdir(pathlib.Path(here).parent.parent)\n"
            "pathlib.Path(here).with_name('file-path.json').write_text(json.dumps(here), encoding='utf-8')\n"
        ))
        baseline = subprocess.run([sys.executable, "-B", *command], cwd=self.root,
                                  capture_output=True, text=True, check=False)
        self.assertEqual(baseline.returncode, 0, baseline.stdout + baseline.stderr)
        expected = json.loads((self.root / "file-path.json").read_text(encoding="utf-8"))
        self.assertTrue(os.path.isabs(expected), expected)
        for jobs in (1, 2):
            (self.root / "file-path.json").unlink(missing_ok=True)
            with self.subTest(jobs=jobs), self.break_launcher(), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(gate.run_python_tests(self.root, [command], jobs), 0)
                here = json.loads((self.root / "file-path.json").read_text(encoding="utf-8"))
                self.assertTrue(os.path.isabs(here), here)
                self.assertEqual(Path(here).resolve(), Path(expected).resolve())

    @unittest.skipUnless(hasattr(sys.flags, "safe_path"),
                         "sys.flags.safe_path and PYTHONSAFEPATH need Python 3.11+")
    def test_break_launcher_preserves_safe_path(self):
        command = self.script("test_safe_path.py", (
            "import json, pathlib, sys\n"
            "pathlib.Path('safe-path.json').write_text(json.dumps([\n"
            "    sys.argv, sys.path, sys.flags.safe_path, sys.flags.isolated]), encoding='utf-8')\n"
        ))
        with patch.dict(os.environ, PYTHONSAFEPATH="1"):
            # The launcher runs the script by its absolute path (see the __file__ test below).
            script = os.path.abspath(os.path.join(self.root, command[0]))
            baseline = subprocess.run([sys.executable, "-B", script, *command[1:]], cwd=self.root,
                                      capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(baseline.returncode, 0, baseline.stdout + baseline.stderr)
            expected = json.loads((self.root / "safe-path.json").read_text(encoding="utf-8"))
            for jobs in (1, 2):
                with self.subTest(jobs=jobs), self.break_launcher(), \
                        contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(gate.run_python_tests(self.root, [command], jobs), 0)
                self.assertEqual(json.loads((self.root / "safe-path.json").read_text(encoding="utf-8")), expected)

    def barrier_pair(self):
        # Each script creates its own marker, then waits for the other's. Both can
        # only finish when the two run at the same time.
        template = (
            """import pathlib, sys, time
root = pathlib.Path(__file__).parent
(root / '{me}.up').write_text('x', encoding="utf-8")
deadline = time.monotonic() + 30
while not (root / '{other}.up').exists():
    if time.monotonic() > deadline:
        print('{me} never saw {other}'); sys.exit(1)
    time.sleep(0.02)
print('{me} saw {other}')
"""
        )
        return [self.script("test_a.py", template.format(me="a", other="b")),
                self.script("test_b.py", template.format(me="b", other="a"))]

    def run_lane(self, commands, *extra):
        out, err = io.StringIO(), io.StringIO()
        argv = ["ci_paths.py", "python-tests", "--root", str(self.root), *extra]
        with patch.object(gate, "python_test_commands", return_value=commands), \
                patch.object(sys, "argv", argv), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = gate.main()
            except SystemExit as exit_error:
                code = exit_error.code
        return code, out.getvalue(), err.getvalue()

    def test_jobs_runs_files_concurrently(self):
        code, out, err = self.run_lane(self.barrier_pair(), "--jobs", "2")
        self.assertEqual(code, 0, out + err)
        self.assertIn("a saw b", out)
        self.assertIn("b saw a", out)

    def test_parallel_output_blocks_are_contiguous(self):
        body = ("import sys, time\n"
                "for index in range(30):\n"
                "    print('{name} line', index)\n"
                "    print('{name} err', index, file=sys.stderr)\n"
                "    sys.stdout.flush(); sys.stderr.flush(); time.sleep(0.01)\n")
        commands = [self.script(f"test_{name}.py", body.format(name=name)) for name in ("x", "y", "z")]
        code, out, err = self.run_lane(commands, "--jobs", "3")
        self.assertEqual(code, 0, out + err)
        lines = out.splitlines()
        for name in ("x", "y", "z"):
            positions = [i for i, line in enumerate(lines) if line.startswith(f"{name} ")]
            self.assertEqual(len(positions), 60, name)
            self.assertEqual(positions[-1] - positions[0] + 1, 60, f"{name} block interleaved")

    def test_every_failing_file_is_reported(self):
        commands = [self.script("test_bad1.py", "import sys\nprint('bad one')\nsys.exit(3)\n"),
                    self.script("test_ok.py", "print('fine')\n"),
                    self.script("test_bad2.py", "import sys\nprint('bad two')\nsys.exit(4)\n")]
        code, out, err = self.run_lane(commands, "--jobs", "2")
        self.assertNotEqual(code, 0)
        self.assertIn("bad one", out)
        self.assertIn("bad two", out)
        self.assertIn("fine", out)
        self.assertIn("test_bad1.py", err)
        self.assertIn("test_bad2.py", err)
        self.assertNotIn("test_ok.py", err)

    def test_duration_summary_in_serial_and_parallel(self):
        # The summary orders by measured duration. Under host load a trivial file
        # can take longer than a sleeping one, so the measured durations are
        # synthetic: each run advances a per-thread fake clock by a fixed amount
        # that is far apart for the two files, and the summary must list the
        # slowest first and show those recorded durations.
        synthetic = {"test_fast.py": 1.0, "test_slow.py": 100.0}
        commands = [self.script("test_fast.py", "pass\n"), self.script("test_slow.py", "pass\n")]
        clock = threading.local()
        real_run = subprocess.run

        def fake_monotonic():
            return getattr(clock, "now", 0.0)

        real_buffered = gate._run_python_test_buffered

        def run_and_advance(argv, *args, **kwargs):
            result = real_run(argv, *args, **kwargs)
            clock.now = fake_monotonic() + synthetic[Path(argv[-1]).name]
            return result

        def buffered_with_synthetic_duration(root, command, *args, **kwargs):
            # The parallel lane runs each file through Popen and measures it inside this
            # helper, so the synthetic duration replaces the measured one here.
            code, output, _ = real_buffered(root, command, *args, **kwargs)
            return code, output, synthetic[Path(command[-1]).name]

        for extra in ((), ("--jobs", "2")):
            with self.subTest(extra=extra), \
                    patch.object(gate, "time", SimpleNamespace(monotonic=fake_monotonic)), \
                    patch.object(gate.subprocess, "run", side_effect=run_and_advance), \
                    patch.object(gate, "_run_python_test_buffered",
                                 side_effect=buffered_with_synthetic_duration):
                code, out, err = self.run_lane(commands, *extra)
                self.assertEqual(code, 0, out + err)
                summary = out[out.index("Slowest python test files"):]
                self.assertLess(summary.index("test_slow.py"), summary.index("test_fast.py"))
                self.assertRegex(summary, r"100\.0s\s+test_slow\.py")
                self.assertRegex(summary, r"1\.0s\s+test_fast\.py")
                self.assertIn("Total test time: 101.0s", summary)

    def test_duration_summary_lists_at_most_ten_files(self):
        commands = [self.script(f"test_{index:02d}.py", "pass\n") for index in range(13)]
        code, out, err = self.run_lane(commands)
        self.assertEqual(code, 0, out + err)
        summary = out[out.index("Slowest python test files"):]
        self.assertEqual(summary.count(".py"), 10)

    def test_jobs_one_keeps_serial_order(self):
        log = self.root / "order.log"
        body = 'import pathlib\npathlib.Path(r\'{log}\').open(\'a\', encoding="utf-8").write(\'{name}\\n\')\n'
        names = ["test_c.py", "test_a.py", "test_b.py"]
        commands = [self.script(name, body.format(log=log, name=name)) for name in names]
        for extra in ((), ("--jobs", "1")):
            with self.subTest(extra=extra):
                log.unlink(missing_ok=True)
                code, out, err = self.run_lane(commands, *extra)
                self.assertEqual(code, 0, out + err)
                self.assertEqual(log.read_text(encoding="utf-8").split(), names)
                running = [line for line in out.splitlines() if line.startswith("Running:")]
                self.assertEqual(running, [f"Running: {name}" for name in names])

    def test_serial_only_commands_run_after_parallel_batch(self):
        log = self.root / "order.log"
        body = 'import pathlib, time\ntime.sleep({delay})\npathlib.Path(r\'{log}\').open(\'a\', encoding="utf-8").write(\'{name}\\n\')\n'
        commands = [self.script("test_first.py", body.format(log=log, name="first", delay=0.3)),
                    self.script("test_solo.py", body.format(log=log, name="solo", delay=0.0)),
                    self.script("test_last.py", body.format(log=log, name="last", delay=0.0))]
        out, err = io.StringIO(), io.StringIO()
        with patch.object(gate, "PYTHON_TESTS_SERIAL_ONLY", (("test_solo.py",),)), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = gate.run_python_tests(self.root, commands, 3, serial_only=gate.PYTHON_TESTS_SERIAL_ONLY)
        self.assertEqual(code, 0, out.getvalue() + err.getvalue())
        self.assertEqual(log.read_text(encoding="utf-8").split()[-1], "solo")

    def run_interrupted_lane(self, names, serial_only=(), stubborn=(), jobs=2):
        """Run a fake lane whose first batch is interrupted once the first `jobs` tests are active."""
        started, processes_by_name, ready = [], {}, {name: threading.Event() for name in names}
        lock = threading.Lock()

        def runner(root, command, processes):
            name = command[0]
            with lock:
                started.append(name)
            process = FakeProcess(stubborn=name in stubborn)
            processes_by_name[name] = process
            processes.register(process)
            try:
                ready[name].set()
                process.exited.wait(HANG_GUARD_SECONDS)
            finally:
                processes.release(process)
            return -15, "", 0.0

        def interrupting_as_completed(futures):
            for name in names[:jobs]:
                self.assertTrue(ready[name].wait(HANG_GUARD_SECONDS), name)
            raise KeyboardInterrupt
            yield  # pragma: no cover - makes this a generator like as_completed

        out, err = io.StringIO(), io.StringIO()
        threads_before = threading.active_count()
        interrupt_patch, stop_patch = fake_signals()
        with patch.object(gate, "_run_python_test_buffered", runner), \
                patch.object(gate, "as_completed", interrupting_as_completed), \
                interrupt_patch, stop_patch, \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = gate.run_python_tests(self.root, [(name,) for name in names], jobs,
                                         serial_only=tuple((name,) for name in serial_only))
        # The pool was joined: no worker thread outlives the call.
        self.assertEqual(threading.active_count(), threads_before)
        return code, sorted(started), processes_by_name, out.getvalue(), err.getvalue()

    def test_interrupt_cancels_queued_tests_and_reaps_active_processes(self):
        code, started, processes, out, err = self.run_interrupted_lane(
            ["a", "b", "c", "d", "e", "solo"], serial_only=("solo",))
        self.assertEqual(code, gate.INTERRUPTED_EXIT_CODE)
        self.assertEqual(code, 130)
        # Only the two active tests ever started: the queued ones were cancelled and
        # the serial-only test never ran.
        self.assertEqual(started, ["a", "b"])
        # A process that exits on the graceful interrupt is never sent SIGTERM; only the
        # final sweep of its process group follows.
        for name in ("a", "b"):
            self.assertEqual(processes[name].calls, ["SIGINT", "SIGKILL"], name)
        self.assertIn("interrupted", err)
        self.assertNotIn("Slowest python test files", out)
        self.assertNotIn("failed:", err)

    def test_interrupt_kills_a_process_that_ignores_terminate(self):
        code, started, processes, out, err = self.run_interrupted_lane(["a", "b", "c"], stubborn=("a",))
        self.assertEqual(code, 130)
        self.assertEqual(started, ["a", "b"])
        self.assertEqual(processes["a"].calls, ["SIGINT", "SIGTERM", "SIGKILL"])
        self.assertEqual(processes["b"].calls, ["SIGINT", "SIGKILL"])

    def test_interrupt_in_serial_only_tail_exits_130(self):
        def runner(root, command, processes):
            if command == ("solo",):
                raise KeyboardInterrupt
            return 0, "ok\n", 0.0

        out, err = io.StringIO(), io.StringIO()
        with patch.object(gate, "_run_python_test_buffered", runner), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = gate.run_python_tests(self.root, [("a",), ("solo",)], 2, serial_only=(("solo",),))
        self.assertEqual(code, 130)
        self.assertIn("Finished: a: ok", out.getvalue())
        self.assertNotIn("Slowest python test files", out.getvalue())

    def test_interrupt_reports_unreported_results_once_and_omits_cancelled_tests(self):
        completed = [Future(), Future(), Future(), Future()]
        completed[0].set_result((0, "already reported\n", 0.1))
        completed[1].set_exception(OSError("reader failed"))
        completed[2].set_result((130, "cleanup output\n", 0.2))
        completed[3].cancel()

        def interrupt_after_first(futures):
            yield completed[0]
            raise KeyboardInterrupt

        out = io.StringIO()
        with patch.object(gate, "ThreadPoolExecutor") as executor, \
                patch.object(gate, "as_completed", interrupt_after_first), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            executor.return_value.submit.side_effect = completed
            code = gate.run_python_tests(self.root, [("done",), ("broken",), ("active",), ("queued",)], 2)
        self.assertEqual(code, 130)
        self.assertEqual(out.getvalue().count("already reported"), 1)
        self.assertEqual(out.getvalue().count("cleanup output"), 1)
        self.assertIn("OSError: reader failed", out.getvalue())
        self.assertNotIn("queued", out.getvalue())

    def test_second_interrupt_during_stop_still_reports_pending_output(self):
        future = Future()
        future.set_result((130, "cleanup output\n", 0.1))
        out = io.StringIO()
        with patch.object(gate, "ThreadPoolExecutor") as executor, \
                patch.object(gate, "as_completed", side_effect=KeyboardInterrupt), \
                patch.object(gate.ActiveProcesses, "stop", side_effect=[KeyboardInterrupt, None]), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()), \
                self.assertRaises(KeyboardInterrupt):
            executor.return_value.submit.return_value = future
            gate.run_python_tests(self.root, [("active",)], 2)
        self.assertIn("cleanup output", out.getvalue())

    def test_interrupt_during_submission_retains_already_submitted_output(self):
        future = Future()
        future.set_result((0, "submitted output\n", 0.1))
        out = io.StringIO()
        with patch.object(gate, "ThreadPoolExecutor") as executor, \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            executor.return_value.submit.side_effect = [future, KeyboardInterrupt]
            code = gate.run_python_tests(self.root, [("submitted",), ("unsubmitted",)], 2)
        self.assertEqual(code, 130)
        self.assertEqual(out.getvalue().count("submitted output"), 1)
        self.assertNotIn("unsubmitted", out.getvalue())

    def test_interrupt_while_retrieving_result_retains_its_output(self):
        future = Mock()
        future.cancelled.return_value = False
        future.result.side_effect = [KeyboardInterrupt, (0, "completed output\n", 0.1)]
        out = io.StringIO()
        with patch.object(gate, "ThreadPoolExecutor") as executor, \
                patch.object(gate, "as_completed", return_value=[future]), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            executor.return_value.submit.return_value = future
            code = gate.run_python_tests(self.root, [("completed",)], 2)
        self.assertEqual(code, 130)
        self.assertEqual(out.getvalue().count("completed output"), 1)

    def test_interrupt_at_report_flush_publishes_each_result_once(self):
        previous = signal.getsignal(signal.SIGINT)
        for phase in ("batch", "tail", "shutdown"):
            with self.subTest(phase=phase):
                futures = [Future(), Future()]
                for future, payload in zip(futures, ("first output\n", "second output\n")):
                    future.set_result((0, payload, 0.1))

                class InterruptingOutput(io.StringIO):
                    interrupted = False

                    def flush(self):
                        if not self.interrupted:
                            self.interrupted = True
                            # Deliver twice at the exact flush point without a race
                            # or an OS-specific console/terminal requirement.
                            for _ in range(2):
                                signal.getsignal(signal.SIGINT)(signal.SIGINT, None)
                        super().flush()

                out = InterruptingOutput()
                with patch.object(gate, "ThreadPoolExecutor") as executor, \
                        contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    executor.return_value.submit.side_effect = futures
                    if phase == "shutdown":
                        completion = patch.object(gate, "as_completed", side_effect=KeyboardInterrupt)
                    else:
                        completion = contextlib.nullcontext()
                    with completion:
                        if phase == "shutdown":
                            with self.assertRaises(KeyboardInterrupt):
                                gate.run_python_tests(self.root, [("first",), ("second",)], 2)
                        else:
                            tail = (("first",), ("second",)) if phase == "tail" else ()
                            code = gate.run_python_tests(self.root, [("first",), ("second",)],
                                                         2, serial_only=tail)
                            self.assertEqual(code, 130)
                self.assertEqual(out.getvalue().count("first output"), 1)
                self.assertEqual(out.getvalue().count("second output"), int(phase != "tail"))
                self.assertIs(signal.getsignal(signal.SIGINT), previous)

    def test_report_write_failure_restores_interrupt_handler(self):
        previous = signal.getsignal(signal.SIGINT)
        future = Future()
        future.set_result((0, "output\n", 0.1))
        for operation in ("write", "flush"):
            with self.subTest(operation=operation), \
                    patch.object(gate, "ThreadPoolExecutor") as executor, \
                    patch.object(gate, "as_completed", return_value=[future]), \
                    contextlib.redirect_stdout(Mock(**{operation + ".side_effect": OSError("closed")})), \
                    self.assertRaisesRegex(OSError, "closed"):
                executor.return_value.submit.return_value = future
                gate.run_python_tests(self.root, [("first",)], 2)
            self.assertIs(signal.getsignal(signal.SIGINT), previous)

    def test_empty_parallel_lane_has_no_output_blocks(self):
        code, out, err = self.run_lane([], "--jobs", "2")
        self.assertEqual(code, 0, out + err)
        self.assertNotIn("Running:", out)
        self.assertIn("0 files", out)

    def test_process_registered_after_interrupt_is_terminated_and_refused(self):
        processes = gate.ActiveProcesses()
        processes.stop()
        late = FakeProcess()
        interrupt_patch, stop_patch = fake_signals()
        with interrupt_patch, stop_patch, self.assertRaises(gate.LaneInterrupted):
            processes.register(late)
        self.assertEqual(late.exited.is_set(), True)
        self.assertEqual(late.calls, ["SIGINT", "SIGKILL"])

    def test_released_process_is_not_terminated_by_stop(self):
        processes = gate.ActiveProcesses()
        finished = FakeProcess()
        processes.register(finished)
        finished.exited.set()
        finished.wait()
        processes.release(finished)
        interrupt_patch, stop_patch = fake_signals()
        with interrupt_patch, stop_patch:
            processes.stop()
        self.assertEqual(finished.calls, [])

    def test_release_keeps_a_running_process_registered(self):
        processes = gate.ActiveProcesses()
        child = FakeProcess(stubborn=True)
        processes.register(child)
        processes.release(child)
        self.assertEqual(processes._active, {child})
        interrupt_patch, stop_patch = fake_signals()
        with interrupt_patch, stop_patch:
            processes.stop(0.0)
        self.assertEqual(child.calls, ["SIGINT", "SIGTERM", "SIGKILL"])
        self.assertEqual(processes._active, set())

    def test_reap_timeout_retains_target_for_repeated_stop(self):
        processes = gate.ActiveProcesses()
        child = FakeProcess(stubborn=True)
        processes.register(child)
        with patch.object(gate, "_interrupt"), patch.object(gate, "_stop_tree"), \
                patch.object(gate, "_wait_all", return_value=[child]), \
                patch.object(child, "wait", side_effect=subprocess.TimeoutExpired("fake", gate.REAP_SECONDS)):
            processes.stop(0.0)
        self.assertEqual(processes._active, {child})
        interrupt_patch, stop_patch = fake_signals()
        with interrupt_patch, stop_patch, patch.object(gate, "_wait_all", wraps=gate._wait_all) as waits:
            processes.stop()
        self.assertTrue(all(call.args[1] == 0.0 for call in waits.call_args_list))
        self.assertEqual(child.calls, ["SIGINT", "SIGTERM", "SIGKILL"])
        self.assertEqual(processes._active, set())

    def test_late_registration_interrupted_during_cleanup_keeps_ownership_until_reap(self):
        processes = gate.ActiveProcesses()
        processes.stop()
        child = FakeProcess(stubborn=True)
        registered = []
        original_wait = child.wait

        def wait(timeout=None):
            registered.append(child in processes._active)
            return original_wait(timeout=timeout)

        interrupt_patch, stop_patch = fake_signals()
        with interrupt_patch, stop_patch, patch.object(child, "wait", wait), \
                patch.object(gate, "_wait_all", side_effect=KeyboardInterrupt("late cleanup")), \
                self.assertRaisesRegex(KeyboardInterrupt, "late cleanup"):
            processes.register(child)
        self.assertEqual(registered, [True])
        self.assertEqual(child.calls, ["SIGINT", "SIGKILL"])
        self.assertEqual(processes._active, set())

    # ---- Real processes: the interrupt must reach the whole tree of each test. ----

    POSIX_ONLY = unittest.skipUnless(os.name == "posix", "process groups and signals are POSIX only")

    def reap_child(self, process):
        """Keep a failing regression from leaving its real child or output pipe behind."""
        if process.poll() is None:
            process.kill()
        process.wait()
        if process.stdout is not None:
            process.stdout.close()

    def test_second_interrupt_during_grace_kills_and_reaps_all_targets(self):
        for phase in ("interrupt", "terminate"):
            with self.subTest(phase=phase):
                self.assert_interrupted_grace_reaps_targets(phase)

    def assert_interrupted_grace_reaps_targets(self, phase):
        processes = gate.ActiveProcesses()
        children = []
        body = (
            "import signal, time\n"
            "signal.signal(signal.SIGINT, signal.SIG_IGN)\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "if hasattr(signal, 'SIGBREAK'):\n"
            "    signal.signal(signal.SIGBREAK, signal.SIG_IGN)\n"
            "print('ready', flush=True)\n"
            "time.sleep(30)\n"
        )
        for _ in range(2):
            child = subprocess.Popen([sys.executable, "-I", "-B", "-c", body],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                     **gate._new_group_kwargs())
            self.addCleanup(self.reap_child, child)
            children.append(child)
            processes.register(child)
            self.assertEqual(child.stdout.readline().strip(), b"ready")

        registered_during_grace = []
        registered_during_reap = []
        killed = []
        original_stop = gate._stop_tree

        def interrupted_wait(targets, timeout):
            registered_during_grace.append(set(processes._active))
            if phase == "terminate" and len(registered_during_grace) == 1:
                return targets
            raise KeyboardInterrupt("second interrupt")

        def stop_tree(child, force):
            if force:
                killed.append(child)
            original_stop(child, force)

        def observe_wait(child, original):
            def wait(timeout=None):
                self.assertEqual(set(killed), set(children), "reaping started before all trees were killed")
                registered_during_reap.append(child in processes._active)
                return original(timeout=timeout)
            return wait

        with contextlib.ExitStack() as stack:
            for child in children:
                stack.enter_context(patch.object(child, "wait", observe_wait(child, child.wait)))
            stack.enter_context(patch.object(gate, "_wait_all", interrupted_wait))
            stack.enter_context(patch.object(gate, "_stop_tree", stop_tree))
            with self.assertRaisesRegex(KeyboardInterrupt, "second interrupt"):
                processes.stop()
        self.assertTrue(all(child.returncode is not None for child in children),
                        "the second interrupt left a child running or unreaped")
        self.assertEqual(registered_during_grace, [set(children)] * (1 if phase == "interrupt" else 2))
        self.assertEqual(registered_during_reap, [True, True])
        self.assertEqual(processes._active, set())
        for child in children:
            self.assertFalse(pid_alive(child.pid), "a child survived cleanup")

    def test_reader_start_failure_still_terminates_and_reaps_test(self):
        for failure in (RuntimeError, KeyboardInterrupt):
            for boundary in ("construct", "start", "started"):
                for tail in (False, True):
                    with self.subTest(failure=failure.__name__, boundary=boundary, tail=tail):
                        self.assert_reader_failure_reaps_test(failure, boundary, tail)

    def assert_reader_failure_reaps_test(self, failure, boundary, tail):
        command = self.script("test_reader_start.py", "import time\ntime.sleep(30)\n")
        children = []
        original_popen = subprocess.Popen
        original_init = threading.Thread.__init__
        original_start = threading.Thread.start

        def spawn(*args, **kwargs):
            child = original_popen(*args, **kwargs)
            # Windows tree cleanup also spawns taskkill, which owns its own wait.
            if kwargs.get("cwd") == self.root:
                children.append(child)
                self.addCleanup(self.reap_child, child)
            return child

        def initialize(thread, *args, **kwargs):
            if boundary == "construct" and kwargs.get("daemon"):
                raise failure("reader start failed")
            original_init(thread, *args, **kwargs)

        def start(thread):
            if boundary in ("start", "started") and thread.daemon:
                if boundary == "started":
                    original_start(thread)
                raise failure("reader start failed")
            return original_start(thread)

        with patch.object(gate.subprocess, "Popen", spawn), \
                patch.object(threading.Thread, "__init__", initialize), \
                patch.object(threading.Thread, "start", start), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            serial_only = (command,) if tail else ()
            if failure is KeyboardInterrupt:
                self.assertEqual(gate.run_python_tests(self.root, [command], 2, serial_only), 130)
            else:
                with self.assertRaisesRegex(failure, "reader start failed"):
                    gate.run_python_tests(self.root, [command], 2, serial_only)
        self.assertEqual(len(children), 1)
        self.assertIsNotNone(children[0].returncode,
                             "reader-start failure left the test running or unreaped")

    def interrupt_once_started(self, markers, failsafe=30.0):
        """An as_completed stand-in that raises KeyboardInterrupt once every marker file exists."""
        def interrupting_as_completed(futures):
            deadline = time.monotonic() + failsafe
            while not all((self.root / marker).exists() for marker in markers):
                self.assertLess(time.monotonic(), deadline, f"{markers} never appeared")
                time.sleep(0.02)
            raise KeyboardInterrupt
            yield  # pragma: no cover - makes this a generator like as_completed
        return interrupting_as_completed

    def run_real_interrupted_lane(self, commands, markers, jobs=2, serial_only=()):
        out, err = io.StringIO(), io.StringIO()
        begin = time.monotonic()
        interrupt = self.interrupt_once_started(markers)
        interrupted = False
        original_wait = subprocess.Popen.wait

        def completions(futures):
            nonlocal interrupted
            if futures and not interrupted:
                interrupted = True
                yield from interrupt(futures)

        def wait(process, *args, **kwargs):
            # Also interrupt the old main-thread tail path, so the detector fails
            # on that implementation rather than waiting for the child to time out.
            if serial_only and threading.current_thread() is threading.main_thread() and not interrupted:
                next(completions([process]))
            return original_wait(process, *args, **kwargs)

        with patch.object(gate, "as_completed", completions), \
                patch.object(subprocess.Popen, "wait", wait), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = gate.run_python_tests(self.root, commands, jobs, serial_only)
        return code, time.monotonic() - begin, out.getvalue(), err.getvalue()

    def test_interrupted_lane_reports_real_child_cleanup_output(self):
        # Both buffered entry points must report the bytes written during graceful
        # shutdown, including an unflushed final fragment and merged stderr.
        for tail in (False, True):
            with self.subTest(tail=tail):
                marker = f"cleanup-{tail}.ready"
                command = self.script(f"test_cleanup_{tail}.py", (
                    "import pathlib, sys, time\n"
                    "try:\n"
                    "    print('before interrupt', flush=True)\n"
                    f"    pathlib.Path({marker!r}).write_text('ready', encoding='utf-8')\n"
                    # Short sleeps: a signal landing just before one long sleep is only seen when it ends.
                    "    for _ in range(600): time.sleep(0.05)\n"
                    "finally:\n"
                    "    print('finally ran', file=sys.stderr, flush=True)\n"
                    "    sys.stdout.write('final fragment')\n"
                ))
                code, elapsed, out, err = self.run_real_interrupted_lane(
                    [command], [marker], serial_only=(command,) if tail else ())
                self.assertEqual(code, 130, out + err)
                self.assertEqual(out.count("finally ran"), 1, out + err)
                self.assertEqual(out.count("before interrupt"), 1, out + err)
                self.assertEqual(out.count("final fragment"), 1, out + err)
                self.assertEqual(out.count(f"Finished: {command[0]}:"), 1, out + err)
                self.assertLess(elapsed, HANG_GUARD_SECONDS, "output draining hung the interrupted lane")

    def test_late_registration_preserves_real_child_output(self):
        for payload in (b"", b"startup\xff\xe2\x82"):
            with self.subTest(payload=payload):
                command = self.script("test_late_output.py", f"import os\nos.write(1, {payload!r})\n")
                processes = gate.ActiveProcesses()
                processes.stop()
                start = gate._start_python_test

                def finished_child(root, command):
                    child = start(root, command)
                    self.addCleanup(self.reap_child, child)
                    child.wait(timeout=HANG_GUARD_SECONDS)
                    return child

                with patch.object(gate, "_start_python_test", finished_child):
                    code, output, _ = gate._run_python_test_buffered(self.root, command, processes)
                self.assertEqual(code, 0)
                self.assertEqual(output, payload.decode("utf-8", errors="replace"))

    def test_interrupted_stubborn_child_reports_output_within_deadline(self):
        command = self.script("test_stubborn_output.py", (
            "import os, pathlib, signal, time\n"
            "signal.signal(signal.SIGINT, signal.SIG_IGN)\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "if hasattr(signal, 'SIGBREAK'): signal.signal(signal.SIGBREAK, signal.SIG_IGN)\n"
            "os.write(1, b'output before forced stop\\xff' + b'x' * 100)\n"
            "pathlib.Path('stubborn.ready').write_text('ready', encoding='utf-8')\n"
            "time.sleep(30)\n"
        ))
        stop = gate.ActiveProcesses.stop

        def immediate_stop(processes):
            stop(processes, grace=0.0)

        with patch.object(gate.ActiveProcesses, "stop", immediate_stop), \
                patch.object(gate, "MAX_BUFFERED_OUTPUT_BYTES", 64):
            code, elapsed, out, err = self.run_real_interrupted_lane([command], ["stubborn.ready"])
        self.assertEqual(code, 130, out + err)
        self.assertIn("output before forced stop\ufffd", out)
        self.assertIn("buffer limit reached", out)
        self.assertLess(elapsed, HANG_GUARD_SECONDS, "a child ignoring interrupts hung output collection")

    def test_wait_deadlines_preserve_output_and_running_process_ownership(self):
        for stopping, refused, expires in ((False, False, False), (True, False, False),
                                           (True, False, True), (True, True, True)):
            with self.subTest(stopping=stopping, refused=refused, expires=expires):
                code = None if expires else 0
                child = Mock(returncode=code, stdout=io.BytesIO(b"retained output"), _ci_start_error="")
                child.poll.return_value = code
                timeout = subprocess.TimeoutExpired("test.py", gate.REAP_SECONDS)
                child.wait.side_effect = [timeout, timeout if expires else 0]
                processes = Mock(spec=gate.ActiveProcesses, stopping=stopping)
                if refused:
                    processes.register.side_effect = gate.LaneInterrupted
                with patch.object(gate, "_start_python_test", return_value=child), \
                        patch.object(gate, "_stop_tree"):
                    result, output, _ = gate._run_python_test_buffered(self.root, ("test.py",), processes)
                self.assertEqual(result, 130 if expires else 0)
                self.assertEqual(output, "retained output")
                if refused:
                    child.wait.assert_not_called()
                else:
                    waits = [call.kwargs["timeout"] for call in child.wait.call_args_list]
                    self.assertEqual(waits, [0.1, gate.INTERRUPT_GRACE_SECONDS +
                                            gate.TERMINATE_GRACE_SECONDS + gate.REAP_SECONDS
                                            if stopping else 0.1])
                if expires:
                    processes.release.assert_not_called()
                else:
                    processes.release.assert_called_once_with(child)

    def test_windows_taskkill_fallback_has_a_deadline(self):
        for force in (False, True):
            for error in (None, OSError("denied"), ValueError("closed"),
                          subprocess.TimeoutExpired("taskkill", gate.REAP_SECONDS)):
                with self.subTest(force=force, error=error), \
                        patch.object(gate.os, "name", "nt"), \
                        patch.object(gate.subprocess, "run", side_effect=error) as run:
                    child = Mock(pid=123, _ci_job=None)
                    gate._stop_tree(child, force)
                self.assertEqual(run.call_args.kwargs["timeout"], gate.REAP_SECONDS)
                self.assertEqual(run.call_args.args[0], ["taskkill", "/PID", "123", "/T"] +
                                 (["/F"] if force else []))

    def kill_leftovers(self, *names):
        """Clean up after a broken run, so a red test does not leave writers behind."""
        for name in names:
            path = self.root / name
            if path.exists():
                with contextlib.suppress(ValueError, OSError):
                    os.kill(int(path.read_text(encoding="utf-8")), getattr(signal, "SIGKILL", signal.SIGTERM))

    @POSIX_ONLY
    def test_interrupt_stops_descendants_that_hold_the_output_pipe(self):
        # The test starts a continuous file writer in its own process group. The writer
        # inherits the captured stdout, which on the old code kept the lane hanging after the
        # test was terminated, and survived it.
        script = self.script("test_tree.py", (
            "import pathlib, subprocess, sys, time\n"
            "root = pathlib.Path(__file__).parent\n"
            "writer = subprocess.Popen([sys.executable, '-c',\n"
            "    'import sys, time\\n'\n"
            "    'out = open(sys.argv[1], \"a\", encoding=\"utf-8\")\\n'\n"
            "    'for _ in range(400):\\n'\n"
            "    '    out.write(\"x\"); out.flush(); time.sleep(0.05)\\n',\n"
            "    str(root / 'writer.out')])\n"
            "(root / 'writer.pid').write_text(str(writer.pid), encoding='utf-8')\n"
            "while not (root / 'writer.out').exists() or not (root / 'writer.out').stat().st_size:\n"
            "    time.sleep(0.02)\n"
            "(root / 'tree.up').write_text('x', encoding='utf-8')\n"
            "time.sleep(60)\n"))
        self.addCleanup(self.kill_leftovers, "writer.pid")
        code, elapsed, out, err = self.run_real_interrupted_lane([script], ["tree.up", "writer.pid"], jobs=2)
        self.assertEqual(code, 130, out + err)
        self.assertLess(elapsed, HANG_GUARD_SECONDS, "the interrupt waited on the writer holding the pipe")
        writer = int((self.root / "writer.pid").read_text(encoding="utf-8"))
        self.assertTrue(wait_until_gone(writer), "the descendant outlived the interrupt")
        size = (self.root / "writer.out").stat().st_size
        time.sleep(0.3)
        self.assertEqual((self.root / "writer.out").stat().st_size, size, "the writer kept writing")

    @POSIX_ONLY
    def test_interrupt_lets_test_cleanup_run_before_any_kill(self):
        # The test owns a detached tree (its own session, so no group signal reaches it)
        # and stops it from a KeyboardInterrupt handler that takes a moment. The handler
        # must run to the end: it is the only thing that can stop the detached tree.
        script = self.script("test_cleanup.py", (
            "import os, pathlib, signal, subprocess, sys, time\n"
            "signal.signal(signal.SIGINT, signal.default_int_handler)\n"
            "root = pathlib.Path(__file__).parent\n"
            "detached = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'],\n"
            "    start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
            "(root / 'detached.pid').write_text(str(detached.pid), encoding='utf-8')\n"
            "try:\n"
            # The parent can interrupt as soon as the marker exists, even inside write_text.
            "    (root / 'cleanup.up').write_text('x', encoding='utf-8')\n"
            "    for _ in range(1200): time.sleep(0.05)\n"
            "except KeyboardInterrupt:\n"
            "    (root / 'cleanup.began').write_text('x', encoding='utf-8')\n"
            "    time.sleep(0.6)\n"
            "    os.killpg(detached.pid, signal.SIGKILL)\n"
            "    detached.wait()\n"
            "    (root / 'cleanup.done').write_text('x', encoding='utf-8')\n"))
        self.addCleanup(self.kill_leftovers, "detached.pid")
        code, elapsed, out, err = self.run_real_interrupted_lane([script], ["cleanup.up", "detached.pid"])
        self.assertEqual(code, 130, out + err)
        self.assertTrue((self.root / "cleanup.began").exists(), "the test never saw the interrupt")
        self.assertTrue((self.root / "cleanup.done").exists(), "the test was killed during its cleanup")
        self.assertIn(f"Finished: {script[0]}: ok", out, out + err)
        self.assertTrue(wait_until_gone(int((self.root / "detached.pid").read_text(encoding="utf-8"))))
        self.assertLess(elapsed, HANG_GUARD_SECONDS)  # Only bounds a hang; cleanup.done proves no early kill.

    @POSIX_ONLY
    def test_cancelling_many_stubborn_processes_waits_for_one_shared_deadline(self):
        count, grace = 6, 2.0
        stubborn = (
            "import pathlib, signal, sys, time\n"
            "signal.signal(signal.SIGINT, signal.SIG_IGN)\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "pathlib.Path(sys.argv[1]).write_text('x', encoding='utf-8')\n"
            "time.sleep(60)\n")
        processes = gate.ActiveProcesses()
        started = []
        for index in range(count):
            marker = self.root / f"stubborn{index}.up"
            process = subprocess.Popen([sys.executable, "-c", stubborn, str(marker)],
                                       stdin=subprocess.DEVNULL, start_new_session=True)
            self.addCleanup(process.kill)
            processes.register(process)
            started.append((process, marker))
        for _, marker in started:
            deadline = time.monotonic() + HANG_GUARD_SECONDS
            while not marker.exists():
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.02)
        original_wait_all = gate._wait_all

        def measured_wait_all(children, timeout):
            # The first stubborn child consumes the phase's deadline; later
            # children must receive only its remainder, not a fresh allowance.
            with contextlib.ExitStack() as stack:
                waits = [stack.enter_context(patch.object(child, "wait", wraps=child.wait))
                         for child in children]
                survivors = original_wait_all(children, timeout)
            allowances = [call.kwargs["timeout"] for wait in waits for call in wait.call_args_list]
            self.assertEqual(len(allowances), len(children))
            self.assertLessEqual(sum(allowances), 2 * timeout)
            return survivors

        with patch.object(gate, "_wait_all", side_effect=measured_wait_all) as batches:
            processes.stop(grace)
        self.assertEqual(batches.call_count, 2)
        for call in batches.call_args_list:
            self.assertEqual(len(call.args[0]), count)
            self.assertEqual(call.args[1], grace)
        for process, _ in started:
            self.assertIsNotNone(process.poll(), "a process was left running")

    @POSIX_ONLY
    def test_closed_pipe_descendant_is_stopped_after_leader_exits(self):
        command = self.script("test_closed_pipe.py", (
            "import pathlib, subprocess, sys\n"
            "child = subprocess.Popen([sys.executable, '-c',\n"
            "    'import time; time.sleep(15)', 'ci_paths_closed_writer'],\n"
            "    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
            "pathlib.Path('closed.pid').write_text(str(child.pid), encoding='utf-8')\n"))
        self.addCleanup(self.kill_leftovers, "closed.pid")
        code, out, elapsed = gate._run_python_test_buffered(self.root, command, gate.ActiveProcesses())
        self.assertEqual(code, 0, out)
        self.assertLess(elapsed, HANG_GUARD_SECONDS)
        self.assertTrue(wait_until_gone(int((self.root / "closed.pid").read_text(encoding="utf-8"))))

    @POSIX_ONLY
    def test_abandoned_pipe_stops_growing_the_buffer(self):
        self.assert_abandoned_buffer(64 * 1024 * 1024)

    @POSIX_ONLY
    def test_abandoned_pipe_reports_both_truncation_reasons(self):
        self.assert_abandoned_buffer(64)
        self.assert_abandoned_buffer(64, interrupted=True)

    def assert_abandoned_buffer(self, limit, interrupted=False):
        (self.root / "writer.ready").unlink(missing_ok=True)
        (self.root / "leader.ready").unlink(missing_ok=True)
        command = self.script("test_writing_escapee.py", (
            "import pathlib, subprocess, sys, time\n"
            "body = ('import os,pathlib,time\\nos.write(1, b\"x\" * 128)\\n'\n"
            "        'pathlib.Path(\"writer.ready\").write_text(\"ready\", encoding=\"utf-8\")\\n'\n"
            "        'for _ in range(1500):\\n os.write(1, b\"x\" * 128); time.sleep(.01)')\n"
            "child = subprocess.Popen([sys.executable, '-c', body, 'ci_paths_detached_writer'],\n"
            "    start_new_session=True)\n"
            "pathlib.Path('writer.pid').write_text(str(child.pid), encoding='utf-8')\n"
            "deadline = time.monotonic() + 5\n"
            "while not pathlib.Path('writer.ready').exists():\n"
            "    if time.monotonic() >= deadline: raise RuntimeError('writer never ready')\n"
            "    time.sleep(.01)\n"
            "pathlib.Path('leader.ready').write_text('ready', encoding='utf-8')\n" +
            ("time.sleep(30)\n" if interrupted else "")))
        self.addCleanup(self.kill_leftovers, "writer.pid")
        captured = []
        drained = threading.Event()
        original = gate._drain

        def spy(*args, **kwargs):
            captured.append(args[1])
            try:
                return original(*args, **kwargs)
            finally:
                drained.set()

        with patch.object(gate, "_drain", spy), patch.object(gate, "PIPE_DRAIN_SECONDS", 0.1), \
                patch.object(gate, "INTERRUPT_DRAIN_SECONDS", 0.1), \
                patch.object(gate, "PIPE_ABANDON_SECONDS", 0.1), \
                patch.object(gate, "MAX_BUFFERED_OUTPUT_BYTES", limit, create=True):
            if interrupted:
                code, elapsed, out, err = self.run_real_interrupted_lane([command], ["leader.ready"])
                self.assertEqual(code, 130, out + err)
                self.assertLess(elapsed, HANG_GUARD_SECONDS)
            else:
                code, out, _ = gate._run_python_test_buffered(self.root, command, gate.ActiveProcesses())
                self.assertEqual(code, 0, out)
        self.assertIn("kept the pipe open", out)
        self.assertEqual("buffer limit reached" in out, limit == 64)
        size = sum(map(len, captured[0]))
        time.sleep(0.5)
        self.assertEqual(sum(map(len, captured[0])), size)
        self.kill_leftovers("writer.pid")
        self.assertTrue(drained.wait(HANG_GUARD_SECONDS), "fixture reader survived its final writer")

    def test_buffer_limit_preserves_exit_code(self):
        command = self.script("test_large_output.py", "print('x' * 20000)\nraise SystemExit(3)\n")
        with patch.object(gate, "MAX_BUFFERED_OUTPUT_BYTES", 4096):
            code, out, _ = gate._run_python_test_buffered(self.root, command, gate.ActiveProcesses())
        self.assertEqual(code, 3)
        self.assertIn("[output truncated: buffer limit reached]", out)
        self.assertLessEqual(len(out), 4096 + 100)

    def test_buffer_conversion_holds_at_most_two_payload_copies(self):
        size = 4 * 1024 * 1024
        process = Mock(returncode=0, _ci_start_error="")
        process.poll.return_value = 0

        def drain(stream, chunks, *args):
            # Allocate inside the measurement; distinct chunks prevent interning
            # or join's single-element optimization from hiding a retained copy.
            for index in range(size // 65536):
                chunks.append(bytes([65 + index % 26]) * 65536)

        with patch.object(gate, "_start_python_test", return_value=process), \
                patch.object(gate, "_stop_tree"), patch.object(gate, "_drain", drain):
            tracemalloc.start()
            try:
                code, output, _ = gate._run_python_test_buffered(self.root, ("output",), Mock())
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
        self.assertEqual(code, 0)
        self.assertEqual(len(output), size)
        self.assertTrue(output.startswith("A" * 65536))
        # Two payloads plus bounded thread, list and allocator bookkeeping.
        self.assertLess(peak, 2 * size + 512 * 1024)

    def test_buffer_conversion_preserves_utf8_and_replaces_partial_data(self):
        for blocks, expected in (([], ""), ([b"\xc3", b"\xa9\r\n"], "é\r\n"),
                                 ([b"\xff", b"\xe2\x82"], "\ufffd\ufffd")):
            with self.subTest(blocks=blocks):
                process = Mock(returncode=0, _ci_start_error="")
                process.poll.return_value = 0

                def drain(stream, chunks, *args):
                    chunks.extend(blocks)

                with patch.object(gate, "_start_python_test", return_value=process), \
                        patch.object(gate, "_stop_tree"), patch.object(gate, "_drain", drain):
                    code, output, _ = gate._run_python_test_buffered(self.root, ("output",), Mock())
                self.assertEqual(code, 0)
                self.assertEqual(output, expected)

    def test_drain_discards_after_abandonment_and_limit(self):
        for abandon_at in (0, 1, None):
            with self.subTest(abandon_at=abandon_at):
                abandoned, limited = threading.Event(), threading.Event()
                chunks = []
                reads = []

                class Stream:
                    def close(self):
                        pass

                    def read1(self, size):
                        index = len(reads)
                        reads.append(size)
                        if index == abandon_at:
                            abandoned.set()
                        return b"abcd" if index < 4 else b""

                gate._drain(Stream(), chunks, abandoned, threading.Lock(), 6, limited)
                self.assertEqual(b"".join(chunks), {0: b"", 1: b"abcd", None: b"abcdab"}[abandon_at])
                self.assertEqual(limited.is_set(), abandon_at is None)
                self.assertEqual(len(reads), 5, "discarding must still drain to EOF")

    def test_drain_empty_exact_limit_and_stream_errors(self):
        for blocks, limit, expected, truncated in (([], 0, b"", False),
                ([b"ab"], 2, b"ab", False), ([b"a"], 0, b"", True),
                ([b"ab", OSError("read")], 3, b"ab", False),
                ([ValueError("closed")], 3, b"", False)):
            with self.subTest(blocks=blocks, limit=limit):
                stream = Mock()
                stream.read1.side_effect = [*blocks, b""]
                stream.close.side_effect = OSError("close")
                chunks, limited = [], threading.Event()
                gate._drain(stream, chunks, threading.Event(), threading.Lock(), limit, limited)
                self.assertEqual(b"".join(chunks), expected)
                self.assertEqual(limited.is_set(), truncated)
                stream.close.assert_called_once()

    @unittest.skipUnless(sys.platform == "win32", "Windows Job Objects require Windows")
    def test_windows_job_owns_descendant_after_leader_exit(self):
        command = self.script("test_job_writer.py", (
            "import pathlib, subprocess, sys\n"
            "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(15)'],\n"
            "    stdout=sys.stdout.fileno(), stderr=sys.stderr.fileno())\n"
            "pathlib.Path('job.pid').write_text(str(child.pid), encoding='utf-8')\n"
            "print('suspended test resumed', flush=True)\n"))
        self.addCleanup(self.kill_leftovers, "job.pid")
        jobs = []
        original = gate._WindowsJob.close

        def close(job):
            jobs.append(job)
            return original(job)

        with patch.object(gate._WindowsJob, "close", close), \
                patch.object(gate, "PIPE_DRAIN_SECONDS", 0.1), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            code, out, elapsed = gate._run_python_test_buffered(self.root, command, gate.ActiveProcesses())
        self.assertEqual(code, 0, out)
        self.assertIn("suspended test resumed", out)
        self.assertEqual(err.getvalue(), "", "job setup fell back")
        self.assertLess(elapsed, HANG_GUARD_SECONDS)
        self.assertTrue(jobs)
        self.assertTrue(all(job.handle is None for job in jobs))
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel.OpenProcess.restype = wintypes.HANDLE
        kernel.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        kernel.GetExitCodeProcess.restype = wintypes.BOOL
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        kernel.CloseHandle.restype = wintypes.BOOL
        pid = int((self.root / "job.pid").read_text(encoding="utf-8"))
        deadline = time.monotonic() + HANG_GUARD_SECONDS
        while True:
            handle = kernel.OpenProcess(0x1000, False, pid)
            if not handle:
                break
            try:
                status = wintypes.DWORD()
                self.assertTrue(kernel.GetExitCodeProcess(handle, ctypes.byref(status)))
                if status.value != 259:
                    break
            finally:
                kernel.CloseHandle(handle)
            self.assertLess(time.monotonic(), deadline, "job descendant survived")
            time.sleep(0.02)

    def test_windows_job_fallbacks_and_ownership(self):
        for failure in ("create", "configure", "assign", "handle", "resume", "resume_raise", "assign_raise", None):
            with self.subTest(failure=failure):
                api = Mock()
                api.CreateJobObjectW.return_value = None if failure == "create" else 101
                api.configure_job.side_effect = OSError("configure") if failure == "configure" else None
                api.AssignProcessToJobObject.return_value = failure != "assign"
                if failure == "assign_raise":
                    api.AssignProcessToJobObject.side_effect = OSError("assign")
                api.NtResumeProcess.return_value = -1 if failure == "resume" else 0
                if failure == "resume_raise":
                    api.NtResumeProcess.side_effect = OSError("resume")
                process = Mock(pid=123, _handle=None if failure == "handle" else 202)
                with patch.object(gate, "_load_windows_job_api", return_value=api), \
                        patch.object(gate.os, "name", "nt"), \
                        patch.object(gate.subprocess, "Popen", return_value=process) as spawn, \
                        patch.object(gate.subprocess, "run") as taskkill, \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    gate._start_python_test(self.root, ("test.py",))
                    flags = spawn.call_args.kwargs["creationflags"]
                    self.assertEqual(bool(flags & 0x4), failure not in ("create", "configure"))
                    if failure not in ("create", "configure", "handle"):
                        api.NtResumeProcess.assert_called_once_with(202)
                    if failure in ("resume", "resume_raise", "handle"):
                        process.kill.assert_called_once()
                        self.assertIn("resume", process._ci_start_error)
                    gate._stop_tree(process, force=True)
                    if failure is None:
                        taskkill.assert_not_called()
                        api.TerminateJobObject.assert_called_once_with(101, 1)
                        gate._stop_tree(process, force=False)
                        taskkill.assert_called_once()
                    elif failure not in ("resume", "resume_raise"):
                        taskkill.assert_called_once()
                    if failure is not None:
                        self.assertIn("python-tests:", err.getvalue())
                    else:
                        self.assertEqual(err.getvalue(), "")
                    processes = gate.ActiveProcesses()
                    process.poll.return_value = None
                    processes.register(process)
                    processes.release(process)
                    if failure is None:
                        api.CloseHandle.assert_not_called()
                    process.poll.return_value = 0
                    processes.release(process)
                    processes.release(process)
                    if failure != "create":
                        api.CloseHandle.assert_called_once_with(101)

    def test_resume_failure_is_visible_in_buffered_output(self):
        api = Mock()
        api.CreateJobObjectW.return_value = 101
        api.NtResumeProcess.return_value = -1
        process = Mock(pid=123, _handle=202, returncode=-9, stdout=io.BytesIO(b""))
        process.poll.return_value = -9
        with patch.object(gate, "_load_windows_job_api", return_value=api), \
                patch.object(gate.os, "name", "nt"), \
                patch.object(gate.subprocess, "Popen", return_value=process), \
                contextlib.redirect_stderr(io.StringIO()):
            code, output, _ = gate._run_python_test_buffered(self.root, ("test.py",), gate.ActiveProcesses())
        self.assertNotEqual(code, 0)
        self.assertIn("could not resume test", output)
        process.kill.assert_called_once()
        api.CloseHandle.assert_called_once_with(101)

    def test_abnormal_runner_abandons_reader_and_stops_exited_tree(self):
        process = Mock(returncode=0, stdout=io.BytesIO(), _ci_job=None)
        process.poll.return_value = 0
        process.wait.side_effect = RuntimeError("wait failed")
        self.addCleanup(process.stdout.close)
        processes = gate.ActiveProcesses()
        with patch.object(gate, "_start_python_test", return_value=process), \
                patch.object(gate.threading, "Thread") as reader, \
                patch.object(gate, "_stop_tree") as stop_tree, \
                self.assertRaisesRegex(RuntimeError, "wait failed"):
            reader.return_value.is_alive.return_value = True
            gate._run_python_test_buffered(self.root, ("test.py",), processes)
        self.assertTrue(reader.call_args.kwargs["args"][2].is_set())
        stop_tree.assert_called_once_with(process, force=True)
        self.assertEqual(processes._active, set())

    def test_windows_start_failure_closes_job(self):
        api = Mock()
        api.CreateJobObjectW.return_value = 101
        for error in (OSError("spawn"), KeyboardInterrupt("spawn")):
            with self.subTest(error=error), \
                    patch.object(gate, "_load_windows_job_api", return_value=api), \
                    patch.object(gate.os, "name", "nt"), \
                    patch.object(gate.subprocess, "Popen", side_effect=error), \
                    self.assertRaises(type(error)):
                gate._start_python_test(self.root, ("test.py",))
        self.assertEqual(api.CloseHandle.call_count, 2)

    def test_windows_api_unavailable_starts_without_suspension(self):
        for api, error in ((None, None), (None, OSError("load"))):
            with self.subTest(error=error), \
                    patch.object(gate, "_load_windows_job_api", return_value=api, side_effect=error), \
                    patch.object(gate.os, "name", "nt"), \
                    patch.object(gate.subprocess, "Popen") as spawn, \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                gate._start_python_test(self.root, ("test.py",))
                self.assertFalse(spawn.call_args.kwargs["creationflags"] & 0x4)
                self.assertIn("falling back to taskkill", err.getvalue())

    def test_windows_assignment_interrupt_resumes_then_reaps(self):
        self.assert_windows_assignment_interrupt_reaps(None)

    def test_windows_startup_reap_timeout_still_closes_job(self):
        self.assert_windows_assignment_interrupt_reaps(subprocess.TimeoutExpired("test.py", gate.REAP_SECONDS))

    def assert_windows_assignment_interrupt_reaps(self, wait_error):
        api = Mock()
        api.CreateJobObjectW.return_value = 101
        api.AssignProcessToJobObject.side_effect = KeyboardInterrupt("assign")
        api.NtResumeProcess.return_value = 0
        process = Mock(_handle=202)
        process.wait.side_effect = wait_error
        with patch.object(gate, "_load_windows_job_api", return_value=api), \
                patch.object(gate.os, "name", "nt"), \
                patch.object(gate.subprocess, "Popen", return_value=process), \
                patch.object(gate, "_stop_tree") as stop_tree, \
                self.assertRaisesRegex(KeyboardInterrupt, "assign"):
            gate._start_python_test(self.root, ("test.py",))
        api.NtResumeProcess.assert_called_once_with(202)
        process.kill.assert_called_once()
        stop_tree.assert_called_once_with(process, force=True)
        process.wait.assert_called_once_with(timeout=gate.REAP_SECONDS)
        process.stdout.close.assert_called_once()
        api.CloseHandle.assert_called_once_with(101)

    def test_windows_terminate_failure_closes_job_and_release_is_idempotent(self):
        for result in (False, OSError("terminate")):
            with self.subTest(result=result):
                api = Mock()
                api.CreateJobObjectW.return_value = 101
                api.TerminateJobObject.return_value = result
                if isinstance(result, Exception):
                    api.TerminateJobObject.side_effect = result
                job = gate._WindowsJob(api)
                with contextlib.redirect_stderr(io.StringIO()) as err:
                    job.terminate()
                job.terminate()
                job.close()
                job.close()
                self.assertIn("closing job", err.getvalue())
                api.TerminateJobObject.assert_called_once_with(101, 1)
                api.CloseHandle.assert_called_once_with(101)

    @POSIX_ONLY
    def test_a_descendant_holding_the_pipe_does_not_hang_a_finished_test(self):
        # The test exits at once but leaves a writer in its group that keeps the pipe open.
        script = self.script("test_leaky.py", (
            "import pathlib, subprocess, sys\n"
            "root = pathlib.Path(__file__).parent\n"
            "leaked = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
            "(root / 'leaked.pid').write_text(str(leaked.pid), encoding='utf-8')\n"
            "print('test body done')\n"))
        self.addCleanup(self.kill_leftovers, "leaked.pid")
        begin = time.monotonic()
        with patch.object(gate, "PIPE_DRAIN_SECONDS", 0.5):
            code, out, err = self.run_lane([script], "--jobs", "2")
        self.assertEqual(code, 0, out + err)
        self.assertLess(time.monotonic() - begin, HANG_GUARD_SECONDS)
        self.assertIn("test body done", out)
        self.assertTrue(wait_until_gone(int((self.root / "leaked.pid").read_text(encoding="utf-8"))))

    @POSIX_ONLY
    def test_a_detached_descendant_holding_the_pipe_cannot_hang_the_lane(self):
        # A descendant that left the group (setsid) cannot be signalled by the lane. The
        # output is then reported as read so far instead of waiting for it.
        script = self.script("test_escapee.py", (
            "import pathlib, subprocess, sys\n"
            "root = pathlib.Path(__file__).parent\n"
            "escapee = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'],\n"
            "    start_new_session=True)\n"
            "(root / 'escapee.pid').write_text(str(escapee.pid), encoding='utf-8')\n"
            "print('test body done')\n"))
        self.addCleanup(self.kill_leftovers, "escapee.pid")
        begin = time.monotonic()
        with patch.object(gate, "PIPE_DRAIN_SECONDS", 0.3), patch.object(gate, "PIPE_ABANDON_SECONDS", 0.3):
            code, out, err = self.run_lane([script], "--jobs", "2")
        self.assertEqual(code, 0, out + err)
        self.assertLess(time.monotonic() - begin, HANG_GUARD_SECONDS)
        self.assertIn("test body done", out)
        self.assertIn("output truncated", out)

    def test_serial_mode_does_not_catch_interrupts(self):
        with patch.object(gate.subprocess, "run", side_effect=KeyboardInterrupt), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(KeyboardInterrupt):
            gate.run_python_tests(self.root, [("a",)], 1)

    def test_serial_only_entries_are_real_commands(self):
        commands = gate.python_test_commands(ROOT)
        for command in gate.PYTHON_TESTS_SERIAL_ONLY:
            self.assertIn(command, commands)


if __name__ == "__main__":
    unittest.main()
