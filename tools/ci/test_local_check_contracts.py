#!/usr/bin/env python3
"""Check effective CTest registrations and hosted coverage without native work."""

import ast
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath, PureWindowsPath
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
from hang_guard import HANG_GUARD_SECONDS

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


SPEC = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)
SPEC = importlib.util.spec_from_file_location("workflow_policy", ROOT / "tools/ci/test_workflow_policy.py")
policy = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(policy)


def run_command(command, *, check=False, cwd=None):
    return subprocess.run(command, cwd=cwd, check=check, capture_output=True,
                          encoding="utf-8", timeout=HANG_GUARD_SECONDS)


def workflow_sources():
    return "\n".join((ROOT / ".github/workflows" / filename).read_text(encoding="utf-8")
                     for filename in ("ci.yml", "windows-build.yml"))


class RegistrationTests(unittest.TestCase):
    def test_networking_fixture_reuses_outer_compiler_without_discovery(self):
        production = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        start = production.index("    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.21)")
        end = production.index("    endif()", start) + len("    endif()")
        fixture = ROOT / "tools/ci/networking_runtime_fixture/CMakeLists.txt"
        dispatcher = ROOT / "tools/ci/test_networking_runtime.cmake"
        driver = ROOT / "tools/ci/test_networking_runtime_integration.cmake"
        with tempfile.TemporaryDirectory(prefix="network compiler reuse ") as temporary:
            root = Path(temporary)
            info = root / "outer compiler" / "CMakeCXXCompiler.cmake"
            info.parent.mkdir()
            metadata = (
                'set(CMAKE_CXX_COMPILER "${CMAKE_COMMAND}")\n'
                'set(CMAKE_CXX_COMPILER_ID GNU)\n'
                'set(CMAKE_CXX_COMPILER_VERSION 15.1)\n'
                'set(CMAKE_CXX_STANDARD_COMPUTED_DEFAULT 17)\n'
                'set(CMAKE_CXX_EXTENSIONS_COMPUTED_DEFAULT ON)\n'
                'set(CMAKE_CXX_COMPILER_ID_RUN TRUE)\n'
                'set(CMAKE_CXX_COMPILER_LOADED TRUE)\n'
                'set(CMAKE_CXX_COMPILER_WORKS TRUE)\n'
                'set(CMAKE_CXX_ABI_COMPILED TRUE)\n'
                'set(CMAKE_CXX_SIZEOF_DATA_PTR 8)\n'
                'set(CMAKE_CXX_SOURCE_FILE_EXTENSIONS cpp)\n'
                'set(CMAKE_CXX_LINKER_PREFERENCE 30)\n'
                'set(CMAKE_LINKER "outer tools/linker")\n'
                'set(CMAKE_CXX_COMPILE_FEATURES "cxx_std_17")\n'
                'set(CMAKE_CXX_IMPLICIT_LINK_LIBRARIES "outer-libraries")\n')
            info.write_text(metadata, encoding="utf-8")
            block = production[start:end].replace("${CMAKE_CURRENT_SOURCE_DIR}",
                                                   (ROOT / "tools").as_posix())
            (root / "CMakeLists.txt").write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'project(NetworkRegistration LANGUAGES NONE)\nenable_testing()\n'
                'set(WIN32 TRUE)\nset(CMAKE_VERSION 3.21)\n'
                'set(CMAKE_CXX_COMPILER "${CMAKE_COMMAND}")\n'
                'set(CMAKE_CXX_COMPILER_LAUNCHER "outer tools/cache;--compile")\n'
                'set(CMAKE_CXX_LINKER_LAUNCHER "outer tools/launcher;--link")\n'
                'set(CMAKE_RC_COMPILER "outer tools/rc_compiler")\n'
                'set(CMAKE_OBJDUMP "outer tools/objdump")\n'
                'set(CMAKE_DUMPBIN "outer tools/dumpbin")\n'
                'set(CMAKE_NM "outer tools/nm")\n'
                f'set(CMAKE_PLATFORM_INFO_DIR [==[{info.parent.as_posix()}]==])\n'
                + block, encoding="utf-8")
            build = root / "build"
            run_command(["cmake", "-S", str(root), "-B", str(build), "-G", "Ninja"], check=True)
            discovery = run_command(
                ["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True)
            test, = json.loads(discovery.stdout)["tests"]
            self.assertEqual(test["name"], "NetworkingRuntimeBuildIntegration")
            properties = {item["name"]: item["value"] for item in test["properties"]}
            self.assertEqual(properties["TIMEOUT"], 30)
            self.assertEqual(properties["PROCESSORS"], 4)
            self.assertEqual(properties["LABELS"], ["ci", "net", "tools"])
            command = test["command"]
            # The inner configure must run the outer generator and build program,
            # not rediscover them.
            self.assertIn("-DNETWORK_TEST_GENERATOR=Ninja", command)
            make_programs = [arg for arg in command
                             if arg.startswith("-DNETWORK_TEST_MAKE_PROGRAM=")
                             and len(arg) > len("-DNETWORK_TEST_MAKE_PROGRAM=")]
            self.assertEqual(len(make_programs), 1, command)
            info_argument = f"-DNETWORK_TEST_COMPILER_INFO={info.as_posix()}"
            self.assertIn(info_argument, command)
            self.assertEqual(command[-2:], ["-P", dispatcher.as_posix()])
            self.assertIn("-DNETWORK_TEST_MODE=integration", command)
            compiler = next(arg.split("=", 1)[1] for arg in command
                            if arg.startswith("-DNETWORK_TEST_COMPILER="))
            self.assertEqual(Path(compiler).resolve(), Path(command[0]).resolve())
            launchers = build / "networking-launchers.cmake"
            self.assertIn(f"-DNETWORK_TEST_LAUNCHERS={launchers.as_posix()}", command)

            # Run the dispatcher with a sibling worker that captures the actual
            # configure arguments and stops before any native work. Only the
            # first worker fails, so ignoring its exit status must fail this test.
            wrapper = root / dispatcher.name
            wrapper.write_text(dispatcher.read_text(encoding="utf-8"), encoding="utf-8")
            configure = driver.read_text(encoding="utf-8").split(
                'file(STRINGS "${_build}/CMakeCache.txt"', 1)[0]
            (root / driver.name).write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'macro(cmake_minimum_required)\n'
                '  if(NOT "${ARGV}" STREQUAL "VERSION;3.21")\n'
                '    message(FATAL_ERROR "Unexpected Windows fixture version requirement")\n'
                '  endif()\n'
                'endmacro()\n'
                'macro(execute_process)\n'
                '  string(JOIN "\\n" _args ${ARGV})\n'
                '  file(WRITE "${CMAKE_CURRENT_LIST_DIR}/${NETWORK_TEST_GENERATOR}.txt" "${_args}")\n'
                '  set(_result 0)\n'
                'endmacro()\n' + configure +
                'if(NOT NETWORK_TEST_GENERATOR STREQUAL "Ninja Multi-Config")\n'
                '  file(WRITE "${CMAKE_CURRENT_LIST_DIR}/outer-worker-failed" "")\n'
                '  message(FATAL_ERROR "outer worker failed")\n'
                'endif()\n', encoding="utf-8")

            def capture(generator, *options):
                invocation = command[:-2] + [f"-DNETWORK_TEST_GENERATOR={generator}",
                                              *options, "-P", str(wrapper)]
                result = run_command(invocation)
                self.assertNotEqual(result.returncode, 0)
                # Both workers share stderr and their text can interleave, so
                # a marker file identifies the worker that failed.
                marker = root / "outer-worker-failed"
                self.assertTrue(marker.is_file(), result.stderr)
                marker.unlink()
                captured = []
                for name in (generator, "Ninja Multi-Config"):
                    record = root / f"{name}.txt"
                    args = record.read_text(encoding="utf-8").splitlines()
                    record.unlink()
                    self.assertEqual(args[args.index("-G") + 1], name)
                    self.assertEqual(args[args.index("-C") + 1], launchers.as_posix())
                    self.assertIn(info_argument, args)
                    self.assertIn(f"-DCMAKE_CXX_COMPILER={compiler}", args)
                    for tool in ("RC_COMPILER", "OBJDUMP", "DUMPBIN", "NM"):
                        self.assertIn(f"-DCMAKE_{tool}=outer tools/{tool.lower()}", args)
                    captured.append(args)
                return captured

            ninja = make_programs[0].split("=", 1)[1]
            for args in capture("Ninja"):
                self.assertIn(f"-DCMAKE_MAKE_PROGRAM={ninja}", args)
            make, multi = capture("MinGW Makefiles", "-DNETWORK_TEST_MAKE_PROGRAM=tools/make")
            self.assertIn("-DCMAKE_MAKE_PROGRAM=tools/make", make)
            self.assertFalse(any(arg.startswith("-DCMAKE_MAKE_PROGRAM=") for arg in multi))
            vs, multi = capture("Visual Studio 17 2022", "-DNETWORK_TEST_PLATFORM=x64",
                                "-DNETWORK_TEST_TOOLSET=v143")
            self.assertEqual(vs[vs.index("-A") + 1], "x64")
            self.assertEqual(vs[vs.index("-T") + 1], "v143")
            for flag in ("-A", "-T"):
                self.assertNotIn(flag, multi)
            result = run_command([arg for arg in command[:-2] if arg != info_argument]
                                 + ["-P", str(wrapper)])
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Pass NETWORK_TEST_COMPILER_INFO", result.stderr)

            # Run the unchanged production preamble through real project and
            # enable_language commands. Synthetic metadata identifies CMake as
            # the compiler, so any attempt to probe/compile is a test failure.
            prefix = fixture.read_text(encoding="utf-8").split(
                'set(CMAKE_RUNTIME_OUTPUT_DIRECTORY', 1)[0]
            self.assertTrue(prefix.startswith('cmake_minimum_required(VERSION 3.21)'))
            # The reuse commands also work on compiler-free CMake 3.20 hosts;
            # Windows registration still requires the fixture's actual 3.21.
            prefix = prefix.replace('cmake_minimum_required(VERSION 3.21)',
                                    'cmake_minimum_required(VERSION 3.20)', 1)
            source = root / "language fixture"
            source.mkdir()
            (source / "empty.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
            (source / "CMakeLists.txt").write_text(
                prefix +
                'if(NOT CMAKE_CXX_COMPILER_WORKS OR NOT CMAKE_CXX_ABI_COMPILED\n'
                '   OR NOT CMAKE_CXX_COMPILE_FEATURES STREQUAL "cxx_std_17"\n'
                '   OR NOT CMAKE_CXX_IMPLICIT_LINK_LIBRARIES STREQUAL "outer-libraries"\n'
                '   OR NOT CMAKE_LINKER STREQUAL "outer tools/linker"\n'
                '   OR NOT CMAKE_CXX_COMPILER_LAUNCHER STREQUAL "outer tools/cache;--compile"\n'
                '   OR NOT CMAKE_CXX_LINKER_LAUNCHER STREQUAL "outer tools/launcher;--link"\n'
                '   OR NOT CMAKE_CXX_COMPILE_OBJECT OR NOT CMAKE_CXX_LINK_EXECUTABLE)\n'
                '  message(FATAL_ERROR "Compiler metadata or language rules were not restored")\n'
                'endif()\n'
                'if(CMAKE_GENERATOR STREQUAL "Ninja Multi-Config" AND\n'
                '   (NOT CMAKE_CROSS_CONFIGS STREQUAL "all" OR\n'
                '    NOT CMAKE_CONFIGURATION_TYPES STREQUAL "Debug;Release"))\n'
                '  message(FATAL_ERROR "Expected a single Debug and Release build graph")\n'
                'endif()\n'
                'add_executable(language_fixture empty.cpp)\n', encoding="utf-8")
            # CMake still runs the synthetic "compiler" (CMake itself) for its
            # linker probe. Give it an empty working directory so the probe
            # cannot configure whatever project the test was launched from.
            probe_cwd = root / "compiler probe cwd"
            probe_cwd.mkdir()
            for generator in ("Ninja", "Ninja Multi-Config"):
                with self.subTest(generator=generator):
                    build = root / generator
                    trace = root / (generator + ".jsonl")
                    result = run_command(
                        ["cmake", "-S", str(source), "-B", str(build), "-G", generator,
                         "-C", str(launchers), f"-DCMAKE_CXX_COMPILER={compiler}",
                         info_argument, "-DCMAKE_SYSTEM_NAME=Generic",
                         "--trace-format=json-v1", f"--trace-redirect={trace}"],
                        cwd=probe_cwd)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    events = [json.loads(line) for line in trace.read_text(
                        encoding="utf-8").splitlines()[1:]]
                    modules = {Path(event["file"]).name for event in events}
                    self.assertNotIn("CMakeDetermineCCompiler.cmake", modules)
                    self.assertNotIn("CMakeDetermineCXXCompiler.cmake", modules)
                    self.assertNotIn("CMakeFindBinUtils.cmake", modules)
                    self.assertNotIn("CMakeTestCXXCompiler.cmake", modules)
                    self.assertIn("CMakeCXXInformation.cmake", modules)
                    self.assertTrue(any(event["cmd"] == "enable_language" for event in events))
                    installed, = (build / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake")
                    self.assertEqual(installed.read_bytes(), info.read_bytes())
                    self.assertTrue((build / "build.ninja").is_file())

            # A missing or partial outer result must refuse before discovery
            # can turn this compiler-free check into native work.
            for missing in (None, "empty", "compiler-only", "mismatched",
                            "CMAKE_CXX_COMPILER", "CMAKE_CXX_COMPILER_ID",
                            "CMAKE_CXX_COMPILER_LOADED", "CMAKE_CXX_COMPILER_ID_RUN",
                            "CMAKE_CXX_COMPILER_WORKS", "CMAKE_CXX_ABI_COMPILED"):
                with self.subTest(missing=missing):
                    diagnostic = "Outer CXX compiler information is incomplete"
                    if missing is None:
                        info.unlink()
                    elif missing == "mismatched":
                        info.write_text(metadata.replace("${CMAKE_COMMAND}", "other-compiler"),
                                        encoding="utf-8")
                        diagnostic = "Outer CXX compiler information belongs to a different compiler"
                    elif missing == "empty":
                        info.write_text("", encoding="utf-8")
                    elif missing == "compiler-only":
                        info.write_text(metadata.splitlines()[0] + "\n", encoding="utf-8")
                    else:
                        info.write_text(re.sub(r"(?m)^set\(" + missing + r" .*\)$",
                                               f"set({missing} FALSE)", metadata), encoding="utf-8")
                    trace = root / "refusal.jsonl"
                    result = run_command(
                        ["cmake", "-S", str(source), "-B", str(root / str(missing)),
                         "-G", "Ninja", info_argument, f"-DCMAKE_CXX_COMPILER={compiler}",
                         "-DCMAKE_SYSTEM_NAME=Generic",
                         "--trace-format=json-v1",
                         f"--trace-redirect={trace}"], cwd=probe_cwd)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(diagnostic, result.stderr)
                    events = [json.loads(line) for line in trace.read_text(
                        encoding="utf-8").splitlines()[1:]]
                    self.assertFalse(any(event["cmd"] == "enable_language" for event in events))

    def test_networking_driver_reports_phase_seconds_and_keeps_its_deadlines(self):
        driver = (ROOT / "tools/ci/test_networking_runtime_integration.cmake").read_text(
            encoding="utf-8")
        # Neither the per-step nor the whole-test deadline is raised to hide cost.
        self.assertEqual(re.findall(r"TIMEOUT (\d+)\)", driver), ["25"])
        production = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        registration = production[production.index("NAME NetworkingRuntimeBuildIntegration"):]
        self.assertIn("TIMEOUT 30)", registration.split("endif()", 1)[0])
        helpers = driver[driver.index("function(run_step"):driver.index("function(assert_staged")]
        self.assertIn("function(report_phases)", helpers)
        with tempfile.TemporaryDirectory(prefix="network phase timing ") as temporary:
            script = Path(temporary) / "phase timing.cmake"
            script.write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'string(TIMESTAMP _started "%s")\nset(_phases "")\n'
                + helpers +
                'run_step("Configure first" "${CMAKE_COMMAND}" -E sleep 1)\n'
                'run_step("Build second" "${CMAKE_COMMAND}" -E true)\n'
                'run_step("Build third" "${CMAKE_COMMAND}" -E true)\n'
                'report_phases()\n', encoding="utf-8")
            result = run_command(["cmake", "-P", str(script)])
            output = result.stdout + result.stderr
            self.assertEqual(result.returncode, 0, output)
            for description in ("Configure first", "Build second", "Build third"):
                self.assertRegex(output, rf"networking-runtime-step: {description}: \d+s")
            match = re.search(
                r"networking-runtime-phases: Configure=(\d+)s Build=(\d+)s total=(\d+)s", output)
            self.assertIsNotNone(match, output)
            configure, build, total = map(int, match.groups())
            self.assertGreaterEqual(configure, 1)
            self.assertLessEqual(build, total)
            self.assertGreaterEqual(total, configure)

            script.write_text(
                'cmake_minimum_required(VERSION 3.20)\n' + helpers +
                'run_step("Stage broken" "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/missing.cmake")\n',
                encoding="utf-8")
            result = run_command(["cmake", "-P", str(script)])
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Stage broken failed", result.stderr)

    def test_borrowed_source_contracts_share_an_effective_resource_lock(self):
        production = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        start = production.index("    add_test(\n        NAME RmlUiSourceScriptContract")
        end = production.index("    add_test(\n        NAME SlowestTestsScriptContract", start)
        # Evaluate the exact production registration block with real CMake/CTest.
        # This synthetic project has no targets, compilers or dependency setup.
        with tempfile.TemporaryDirectory(prefix="source lock discovery ") as temporary:
            root = Path(temporary)
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(SourceLockContracts LANGUAGES NONE)\nenable_testing()\n"
                + production[start:end], encoding="utf-8")
            build = root / "build"
            run_command(["cmake", "-S", str(root), "-B", str(build), "-G", "Ninja",
                         f"-DPython3_EXECUTABLE={sys.executable}"], check=True)
            result = run_command(
                ["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True)
            tests = {test["name"]: test for test in json.loads(result.stdout)["tests"]}
            expected = {"RmlUiSourceScriptContract", "RmlUiSourceCommandContract",
                        "LocalRmlUiRecipeContract", "LocalRmlUiRecoveryFailureContract"}
            expected.update("RmlUiSourceCommandContractPart" + str(part) for part in range(1, 12))
            expected.update("RmlUiSourceFixture_" + fixture for fixture in (
                'every_changed_file_preserves_operations_defaults_and_enum_declarations',
                'files_mixed_missing_extra_and_partial_refuse_untouched',
                'git_pin_index_modes_flags_alternates_and_config_refusals',
                'mode_and_unreadable_refuse',
                'nonordinary_files_and_links',
                'operation_assertions_use_strict_utf8_with_a_cp1252_default'))
            expected.update("RmlUiSourceInterruption_" + boundary for boundary in
                            ("check", "apply", "postverify", "rename", "receipt", "admission"))
            expected.update("LocalRmlUiRecipe_" + recipe for recipe in (
                "documented_local_recipe_provisions_both_owned_sources",
                "worker_refuses_partial_gcc_receipts", "worker_refuses_mismatched_gcc_receipts",
                "worker_refuses_partial_tidy_receipts", "worker_refuses_mismatched_tidy_receipts",
                "worker_configures_both_owned_disconnected_sources",
                "worker_refuses_invalid_gcc_receipts", "worker_refuses_invalid_tidy_receipts"))
            expected.update("RmlUiSourceRecovery_" + recovery for recovery in (
                "borrowed_archive_without_git_returns_its_original_metadata",
                "borrowed_archive_without_git_returns_its_original_metadata_unprepared",
                "borrowed_archive_without_git_returns_its_original_metadata_partial",
                "borrowed_recovery_refuses_unknown_partial_and_changed_metadata",
                "setup_final_verification_failure_returns_the_complete_input",
                "teardown_refusal_preserves_ancestor_and_can_retry_both_locations",
                "teardown_refusal_preserves_ancestor_and_can_retry_both_locations_unpublished"))
            expected.update("LocalRmlUiRecovery_" + boundary for boundary in
                            ("beforepatch", "afterpatch", "beforerename", "afterrename", "receipt", "configure"))
            self.assertEqual(set(tests), expected)
            # Expand every class/method selector against the actual source AST.
            # Registration must cover every case exactly once, including future cases.
            for script in ("test_rmlui_source.py", "test_local_rmlui_recipe.py"):
                tree = ast.parse((ROOT / "tools/ci" / script).read_text(encoding="utf-8"))
                cases = {node.name + "." + method.name for node in tree.body
                         if isinstance(node, ast.ClassDef) for method in node.body
                         if isinstance(method, ast.FunctionDef) and method.name.startswith("test_")}
                selected = []
                for test in tests.values():
                    if Path(test["command"][3]).name == script:
                        selectors = test["command"][4:]
                        if selectors[:1] == ["--command-partition"]:
                            # unittest sorts classes and methods; the command
                            # partition excludes the two full-input consumers.
                            command_cases = sorted(case for case in cases if case.split(".")[0]
                                                   not in ("SourceFiles", "BorrowedFixtureRecovery"))
                            self.assertEqual(len(selectors), 2)
                            selected.extend(command_cases[int(selectors[1])::12])
                        else:
                            for selector in selectors:
                                matches = sorted(case for case in cases
                                                 if case == selector or case.startswith(selector + "."))
                                self.assertTrue(matches, selector)
                                selected.extend(matches)
                self.assertCountEqual(selected, cases)
            for test in tests.values():
                properties = {item["name"]: item["value"] for item in test["properties"]}
                self.assertEqual(properties["RESOURCE_LOCK"], ["rmlui_offline_input"])
                if not test["name"].startswith("RmlUiSourceCommandContract"):
                    self.assertEqual(Path(properties["WORKING_DIRECTORY"]).resolve(), build.resolve())
                    self.assertIn("LUMINUMBRA_RMLUI_TEST_BUILD_ROOT=.",
                                  properties.get("ENVIRONMENT", []), test["name"])
                self.assertFalse(properties.get("RUN_SERIAL", False))
                self.assertEqual(properties["TIMEOUT"], 60)
                self.assertFalse(properties.get("DISABLED", False))
                self.assertNotIn("SKIP_RETURN_CODE", properties)
            self.assertNotRegex((build / "CMakeCache.txt").read_text(encoding="utf-8"),
                                r"(?m)^CMAKE_(?:C|CXX)_COMPILER:")

    def test_acceptance_partitions_have_effective_compiler_free_registrations(self):
        # Evaluate the exact engine registrations without configuring targets or
        # executing CTest entries. Hosted shards consume the same names/labels.
        source = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        blocks = re.findall(
            r'add_test\(\s*NAME AcceptanceMatrixContract\d*\s+COMMAND.*?\)\s*'
            r'set_tests_properties\(AcceptanceMatrixContract\d*\s+PROPERTIES.*?\)', source, re.S)
        spec = importlib.util.spec_from_file_location("acceptance_roster", ROOT / "tools/ci/test_check_acceptance_matrix.py")
        acceptance = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(acceptance)
        self.assertEqual(len(blocks), acceptance._CONTRACT_PARTITIONS)
        with tempfile.TemporaryDirectory(prefix="acceptance registration ") as temporary:
            fixture = Path(temporary)
            cmake = ('cmake_minimum_required(VERSION 3.20)\nproject(AcceptanceRegistration LANGUAGES NONE)\n'
                     'enable_testing()\nfind_package(Python3 COMPONENTS Interpreter REQUIRED)\n'
                     f'set(_acceptance_source_dir "{(ROOT / "tools").as_posix()}")\n')
            cmake += "\n".join(block.replace("${CMAKE_CURRENT_SOURCE_DIR}", "${_acceptance_source_dir}")
                               for block in blocks)
            (fixture / "CMakeLists.txt").write_text(cmake, encoding="utf-8")
            build = fixture / "build"
            run_command(["cmake", "-S", str(fixture), "-B", str(build), "-G", "Ninja",
                         f"-DPython3_EXECUTABLE={sys.executable}"], check=True)
            discovery = run_command(
                ["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True)
            tests = json.loads(discovery.stdout)["tests"]
            expected = {"AcceptanceMatrixContract" + (str(i + 1) if i else ""): i for i in range(acceptance._CONTRACT_PARTITIONS)}
            self.assertEqual({test["name"] for test in tests}, set(expected))
            self.assertEqual(len(tests), len(expected))
            for test in tests:
                properties = {item["name"]: item["value"] for item in test["properties"]}
                self.assertEqual(properties["TIMEOUT"], 30)
                self.assertEqual(properties["LABELS"], ["hygiene", "tools"])
                self.assertFalse(properties.get("DISABLED", False))
                self.assertNotIn("SKIP_RETURN_CODE", properties)
                self.assertEqual(Path(test["command"][0]).resolve(), Path(sys.executable).resolve())
                self.assertEqual(test["command"][1:3], ["-I", "-B"])
                self.assertEqual(Path(test["command"][3]).resolve(), ROOT / "tools/ci/test_check_acceptance_matrix.py")
                self.assertEqual(test["command"][4:], ["--contract-partition", str(expected[test["name"]])])

    def test_compiler_free_project_discovers_the_shared_production_registrations(self):
        # Configure only LANGUAGES NONE: no compiler probes, dependencies,
        # target builds or test execution. CTest itself supplies the model.
        with tempfile.TemporaryDirectory(prefix="local check discovery ") as temporary:
            build = Path(temporary) / "build with spaces"
            run_command(["cmake", "-S", str(ROOT / "tools/ci/contracts"), "-B", str(build),
                         "-G", "Ninja", f"-DPython3_EXECUTABLE={sys.executable}"], check=True)
            result = run_command(
                ["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True)
            discovery = json.loads(result.stdout)
            tests = {test["name"]: test for test in discovery["tests"]}
            expected = []
            for script, prefix, variable in (
                    ("test_changed_tus.py", "ChangedTranslationUnitsContract", "CHANGED_TUS_PARTITIONS"),
                    ("test_offline_deps.py", "OfflineDependenciesContract", "OFFLINE_PARTITIONS")):
                spec = importlib.util.spec_from_file_location("local_contract_roster", ROOT / "tools/ci" / script)
                module = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(module)
                expected.extend((prefix + ("Part" + part if part != "0" else ""),
                                 script, ["--partition", part]) for part in getattr(module, variable))
            self.assertEqual(set(tests), {name for name, _, _ in expected})
            self.assertEqual(len(discovery["tests"]), len(expected))
            for name, script, arguments in expected:
                with self.subTest(name=name):
                    test = tests[name]
                    command = test["command"]
                    self.assertEqual(Path(command[0]).resolve(), Path(sys.executable).resolve())
                    self.assertEqual(command[1:3], ["-I", "-B"])
                    self.assertEqual(Path(command[3]).resolve(), ROOT / "tools/ci" / script)
                    self.assertEqual(command[4:], arguments)
                    properties = {item["name"]: item["value"] for item in test["properties"]}
                    self.assertEqual(properties["TIMEOUT"], 30)
                    self.assertEqual(properties["LABELS"], ["ci", "tools"])
                    self.assertFalse(properties.get("DISABLED", False))
                    self.assertNotIn("SKIP_RETURN_CODE", properties)
                    trace = discovery["backtraceGraph"]
                    node = trace["nodes"][test["backtrace"]]
                    self.assertEqual(Path(trace["files"][node["file"]]).resolve(),
                                     ROOT / "tools/ci/local_check_contracts.cmake")
            cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
            self.assertNotRegex(cache, r"(?m)^CMAKE_(?:C|CXX)_COMPILER:")
        production = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('include("${CMAKE_CURRENT_SOURCE_DIR}/ci/local_check_contracts.cmake")', production)
        for name in tests:
            self.assertNotRegex(production, rf"\bNAME\s+{name}\b")

    def test_both_hosted_routes_execute_registered_deadlines_and_keep_failure_evidence(self):
        workflow = workflow_sources()
        jobs = policy.jobs(workflow)
        for job, python in (("linux", "python3"), ("windows-msvc", '"$CI_PYTHON_BASH"')):
            with self.subTest(job=job):
                steps = {step.splitlines()[0].removeprefix("      - name: "): step
                         for step in policy.steps(jobs[job])}
                run = steps["Run registered local-check deadlines"]
                self.assertIsNone(policy.value(run, "if", 8))
                self.assertIsNone(policy.value(run, "continue-on-error", 8))
                self.assertEqual(policy.value(run, "shell", 8), "bash" if job == "windows-msvc" else
                                 "python3 -I -B tools/ci/image/runner.py --pipefail run {0}")
                self.assertEqual(policy.value(run, "id", 8), "local-contracts")
                configure = "cmake -S tools/ci/contracts -B build/local-check-contracts -G Ninja"
                normalization = []
                if job == "windows-msvc":
                    self.assertEqual(policy.value(run, "CI_PYTHON_EXECUTABLE", 10),
                                     "${{ steps.python.outputs.python-path }}")
                    configure += ' "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"'
                    normalization = ['CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"']
                else:
                    configure += f' "-DPython3_EXECUTABLE=$({python} -I -B -c \'import sys; print(sys.executable)\')"'
                self.assertEqual(policy.value(run, "run", 8).splitlines(), [
                    configure,
                    "ctest --test-dir build/local-check-contracts --show-only=json-v1 > build/local-check-contracts/ctest-discovery.json",
                    'ctest --test-dir build/local-check-contracts --no-tests=error --parallel 4 --output-on-failure --output-junit "$LOCAL_CHECK_JUNIT"',
                    *normalization,
                    f'{python} -I -B tools/ci/check_ctest_junit.py "$LOCAL_CHECK_JUNIT" --minimum-tests 4 --require-test ChangedTranslationUnitsContract --require-test OfflineDependenciesContract --require-test OfflineDependenciesContractPart1 --require-test OfflineDependenciesContractPart2',
                ])
                # With no step condition, false/empty classifier output cannot
                # bypass CTest. Existing job-level draft guards still apply.
                upload = steps["Upload local-check deadline evidence"]
                self.assertEqual(policy.value(upload, "if", 8), "${{ always() && (" + policy.READY + ") }}")
                for path in ("ctest-discovery.json", "ctest.junit.xml", "Testing/Temporary"):
                    self.assertIn("build/local-check-contracts/" + path, upload)
                self.assertIn("${{ needs.changes.outputs.head_sha }}" if job == "windows-msvc" else "${{ github.sha }}", upload)
                self.assertLess(jobs[job].index(run), jobs[job].index(upload))
        self.assertNotIn("paths:", workflow.split("permissions:", 1)[0])

    def test_hosted_route_contract_rejects_missing_and_wrong_platform_interpreters(self):
        workflow = workflow_sources()
        jobs = policy.jobs(workflow)
        for job, python, other_python in (("linux", "python3", "python"),
                                          ("windows-msvc", "python", "python3")):
            steps = {step.splitlines()[0].removeprefix("      - name: "): step
                     for step in policy.steps(jobs[job])}
            run = steps["Run registered local-check deadlines"]
            configure = policy.value(run, "run", 8).splitlines()[0]
            without_binding, binding = configure.rsplit(' "-DPython3_EXECUTABLE=', 1)
            self.assertTrue(binding)
            if job == "windows-msvc":
                interpreter = "$CI_PYTHON_EXECUTABLE"
                self.assertEqual(configure.count(interpreter), 1)
                self.assertEqual(policy.value(run, "CI_PYTHON_EXECUTABLE", 10),
                                 "${{ steps.python.outputs.python-path }}")
                wrong_binding = configure.replace(interpreter, f"$({other_python} -I -B -c 'import sys; print(sys.executable)')", 1)
            else:
                interpreter = f"$({python} -I -B -c "
                self.assertEqual(configure.count(interpreter), 1)
                wrong_binding = configure.replace(interpreter, f"$({other_python} -I -B -c ", 1)
            for defect, replacement in (("missing", without_binding), ("wrong platform", wrong_binding)):
                with self.subTest(job=job, defect=defect):
                    changed_run = run.replace(configure, replacement, 1)
                    self.assertNotEqual(changed_run, run)
                    self.assertEqual(workflow.count(run), 1)
                    candidate = workflow.replace(run, changed_run, 1)

                    def read_workflow():
                        return candidate

                    # Feed the mutated shipping step through the existing exact
                    # route contract and real policy parser; never run its shell.
                    result = unittest.TestResult()
                    with patch(__name__ + ".workflow_sources", read_workflow):
                        inner_case = RegistrationTests(
                            "test_both_hosted_routes_execute_registered_deadlines_and_keep_failure_evidence"
                        )
                        inner_case.maxDiff = None
                        inner_case.run(result)
                    self.assertEqual(result.testsRun, 1)
                    self.assertEqual(result.errors, [])
                    self.assertEqual(result.skipped, [])
                    self.assertEqual(len(result.failures), 1)
                    rejected, message = result.failures[0]
                    self.assertIn(f"job='{job}'", rejected.id())
                    self.assertIn("-DPython3_EXECUTABLE=", message)

    def test_local_check_artifacts_are_distinct_for_both_platforms_and_every_shard(self):
        workflow = workflow_sources()
        jobs = policy.jobs(workflow)
        names = []
        # Linux runs the same three-shard union for routine and qualification
        # runs; Windows keeps its single full qualification producer.
        for job, platform, expected in (("linux", "linux", [[1, 2, 3]]),
                                        ("windows-msvc", "windows", [[0], [1, 2]])):
            with self.subTest(job=job):
                steps = {step.splitlines()[0].removeprefix("      - name: "): step
                         for step in policy.steps(jobs[job])}
                upload = steps["Upload local-check deadline evidence"]
                name = policy.value(upload, "name", 10)
                head = "needs.changes.outputs.head_sha" if platform == "windows" else "github.sha"
                self.assertEqual(name, platform + "-local-check-contracts-${{ " + head + " }}-"
                                 "${{ github.run_id }}-${{ github.run_attempt }}-shard-${{ matrix.shard }}")
                matrix = policy.value(jobs[job], "shard", 8)
                selections = [json.loads(value) for value in re.findall(r"fromJSON\('([^']+)'\)", matrix)]
                if not selections and matrix.startswith("["):
                    selections = [json.loads(matrix)]
                self.assertEqual(selections, expected)
                for selection in selections:
                    for shard in selection:
                        rendered = name
                        for key, value in ((head, "a" * 40), ("github.run_id", "7"),
                                           ("github.run_attempt", "1"), ("matrix.shard", str(shard))):
                            rendered = rendered.replace("${{ " + key + " }}", value)
                        self.assertNotIn("${{", rendered)
                        names.append(rendered)
        self.assertEqual(len(names), 6)
        self.assertEqual(len(set(names)), len(names))

    def test_local_check_junit_producer_checker_and_upload_share_an_absolute_path(self):
        workflow = workflow_sources()
        jobs = policy.jobs(workflow)
        expected = "${{ github.workspace }}/build/local-check-contracts/ctest.junit.xml"
        for job, python in (("linux", "python3"), ("windows-msvc", "$CI_PYTHON_BASH")):
            with self.subTest(job=job):
                steps = {step.splitlines()[0].removeprefix("      - name: "): step
                         for step in policy.steps(jobs[job])}
                run = steps["Run registered local-check deadlines"]
                self.assertEqual(policy.value(run, "LOCAL_CHECK_JUNIT", 10), expected)
                commands = policy.value(run, "run", 8).splitlines()
                producer, = [line for line in commands if "--output-junit" in line]
                checker, = [line for line in commands if "check_ctest_junit.py" in line]
                self.assertIn('--output-junit "$LOCAL_CHECK_JUNIT"', producer)
                self.assertIn('check_ctest_junit.py "$LOCAL_CHECK_JUNIT"', checker)
                arguments = shlex.split(producer)
                self.assertEqual(arguments[arguments.index("--output-junit") + 1], "$LOCAL_CHECK_JUNIT")
                self.assertEqual(shlex.split(checker)[:5],
                                 [python, "-I", "-B", "tools/ci/check_ctest_junit.py", "$LOCAL_CHECK_JUNIT"])
                upload = steps["Upload local-check deadline evidence"]
                self.assertEqual(policy.value(upload, "path", 10).splitlines(), [
                    "build/local-check-contracts/ctest-discovery.json", expected,
                    "build/local-check-contracts/Testing/Temporary",
                ])
                for workspace, path_type in (("/work/tree with spaces", PurePosixPath),
                                             ("D:/work/tree with spaces", PureWindowsPath),
                                             ("D:/WORKTR~1/tree", PureWindowsPath)):
                    with self.subTest(workspace=workspace):
                        path = expected.replace("${{ github.workspace }}", workspace)
                        self.assertTrue(path_type(path).is_absolute())
                        self.assertEqual(path_type(path).name, "ctest.junit.xml")

    def test_windows_local_checks_reject_bare_unbound_or_mismatched_python(self):
        workflow = workflow_sources()
        run, = [step for step in policy.steps(policy.jobs(workflow)["windows-msvc"])
                if policy.value(step, "id", 8) == "local-contracts"]
        check = RegistrationTests(
            "test_both_hosted_routes_execute_registered_deadlines_and_keep_failure_evidence")
        check.test_both_hosted_routes_execute_registered_deadlines_and_keep_failure_evidence()
        for old, new in (
                ('"$CI_PYTHON_BASH" -I -B', "python -I -B"),
                ('"$CI_PYTHON_BASH" -I -B', "$CI_PYTHON_BASH -I -B"),
                (' "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', ""),
                ('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"),
                ('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', '"-DPython3_EXECUTABLE=$OTHER_PYTHON"'),
                ("          CI_PYTHON_EXECUTABLE: ${{ steps.python.outputs.python-path }}\n", ""),
                ("${{ steps.python.outputs.python-path }}", "${{ steps.other.outputs.python-path }}")):
            with self.subTest(mutation=old, replacement=new):
                self.assertEqual(run.count(old), 1)
                mutated = workflow.replace(run, run.replace(old, new, 1), 1)
                with patch(__name__ + ".workflow_sources", return_value=mutated) as read:
                    with self.assertRaises(AssertionError):
                        check.test_both_hosted_routes_execute_registered_deadlines_and_keep_failure_evidence()
                    read.assert_called_once_with()

    def test_windows_bash_normalizes_selected_python_after_native_cmake(self):
        workflow = workflow_sources()
        blocks = policy.steps(policy.jobs(workflow)["windows-msvc"])
        selector, = [step for step in blocks if "uses: actions/setup-python@" in step]
        self.assertEqual(policy.value(selector, "id", 8), "python")
        self.assertEqual(policy.value(selector, "uses", 8),
                         "actions/setup-python@6d4fd22b20465ccc0f7354476588e8df7c9ca0e0 # v7.1.0")
        self.assertIsNone(policy.value(selector, "if", 8))
        self.assertEqual(policy.value(selector, "python-version", 10), "'3.14.8'")
        self.assertEqual(policy.value(selector, "architecture", 10), "x64")
        self.assertEqual(policy.value(selector, "check-latest", 10), "false")
        # Sweep every Bash consumer of the selected interpreter in this job.
        consumers = [step for step in blocks
                     if policy.value(step, "shell", 8) == "bash"
                     and "CI_PYTHON_EXECUTABLE" in (policy.value(step, "run", 8) or "")]
        self.assertEqual(len(consumers), 1)
        run, = consumers
        self.assertEqual(policy.value(run, "id", 8), "local-contracts")
        self.assertEqual(policy.value(run, "CI_PYTHON_EXECUTABLE", 10),
                         "${{ steps.python.outputs.python-path }}")
        commands = policy.value(run, "run", 8).splitlines()
        configure = 'cmake -S tools/ci/contracts -B build/local-check-contracts -G Ninja "-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"'
        normalize = 'CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"'
        checker = '"$CI_PYTHON_BASH" -I -B tools/ci/check_ctest_junit.py "$LOCAL_CHECK_JUNIT" --minimum-tests 4 --require-test ChangedTranslationUnitsContract --require-test OfflineDependenciesContract --require-test OfflineDependenciesContractPart1 --require-test OfflineDependenciesContractPart2'
        for command in (configure, normalize, checker):
            self.assertEqual(commands.count(command), 1)
        # Native CMake receives the native path; only Bash command lookup needs
        # the MSYS form. Quote both conversion input and command substitution.
        self.assertLess(commands.index(configure), commands.index(normalize))
        self.assertEqual(commands.index(normalize) + 1, commands.index(checker))
        self.assertEqual(sum("cygpath" in command for command in commands), 1)

    def test_windows_bash_rejects_missing_reversed_or_unquoted_normalization(self):
        workflow = workflow_sources()
        run, = [step for step in policy.steps(policy.jobs(workflow)["windows-msvc"])
                if policy.value(step, "id", 8) == "local-contracts"]
        check = RegistrationTests("test_windows_bash_normalizes_selected_python_after_native_cmake")
        check.test_windows_bash_normalizes_selected_python_after_native_cmake()
        normalize = '          CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n'
        configure = next(line + "\n" for line in run.splitlines() if "cmake -S" in line)
        checker = next(line + "\n" for line in run.splitlines() if "check_ctest_junit.py" in line)
        self.assertEqual(run.count(normalize), 1)
        mutations = [
            run.replace(normalize, "", 1),
            run.replace("cygpath -u", "cygpath -w", 1),
            run.replace('cygpath -u "$CI_PYTHON_EXECUTABLE"', 'cygpath -u "$OTHER_PYTHON"', 1),
            run.replace('cygpath -u "$CI_PYTHON_EXECUTABLE"', 'cygpath -u $CI_PYTHON_EXECUTABLE', 1),
            run.replace(normalize, '          CI_PYTHON_BASH=$(cygpath -u "$CI_PYTHON_EXECUTABLE")\n', 1),
            run.replace(normalize, normalize.replace("CI_PYTHON_BASH=", "OTHER_PYTHON=", 1), 1),
            run.replace(normalize, "", 1).replace(configure, normalize + configure, 1),
            run.replace(normalize, "", 1).replace(checker, checker + normalize, 1),
            run.replace(normalize, normalize + normalize, 1),
        ]
        for mutated_run in mutations:
            with self.subTest(mutation=mutated_run):
                self.assertNotEqual(run, mutated_run)
                mutated = workflow.replace(run, mutated_run, 1)
                with patch(__name__ + ".workflow_sources", return_value=mutated) as read:
                    with self.assertRaises(AssertionError):
                        check.test_windows_bash_normalizes_selected_python_after_native_cmake()
                    read.assert_called_once_with()

    def test_registration_regression_is_in_both_test_plans_and_requires_ci_coverage(self):
        path = "tools/ci/test_local_check_contracts.py"
        self.assertIn((path,), gate.python_test_commands(ROOT))
        production = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(production, r"NAME LocalCheckRegistrationContract\s+COMMAND")
        self.assertIn("${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_check_contracts.py", production)
        for changed in (path, "tools/ci/local_check_contracts.cmake", "tools/ci/contracts/CMakeLists.txt"):
            with self.subTest(changed=changed):
                self.assertTrue(gate.needs_cpp(changed))

    def test_windows_direct_bash_consumers_preserve_native_python(self):
        jobs = policy.jobs(workflow_sources())
        direct = []
        for job_id in ("windows-msvc", "windows-ucrt64"):
            blocks = policy.steps(jobs[job_id])
            for step in blocks:
                script = policy.value(step, "run", 8) or ""
                if policy.value(step, "shell", 8) not in ("bash", "msys2 {0}"):
                    continue
                if "CI_PYTHON_EXECUTABLE" not in script or (
                        script.startswith("cmake ") and "check_ctest_junit.py" not in script):
                    continue
                direct.append(job_id)
                self.assertEqual(policy.value(step, "CI_PYTHON_EXECUTABLE", 10),
                                 "${{ steps.python.outputs.python-path }}")
                commands = script.splitlines()
                normalize = 'CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"'
                self.assertEqual(commands.count(normalize), 1)
                invoke = commands[commands.index(normalize) + 1]
                self.assertTrue(invoke.startswith('"$CI_PYTHON_BASH" -I -B '))
                self.assertNotRegex(script, r"(?m)^CI_PYTHON_EXECUTABLE=")
                configure_step = step if job_id == "windows-msvc" else next(
                    block for block in blocks if policy.value(block, "id", 8) == "configure")
                self.assertEqual(policy.value(configure_step, "CI_PYTHON_EXECUTABLE", 10),
                                 "${{ steps.python.outputs.python-path }}")
                configure = policy.value(configure_step, "run", 8)
                self.assertEqual(configure.count('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"'), 1)
        self.assertEqual(direct, ["windows-msvc", "windows-ucrt64", "windows-ucrt64", "windows-ucrt64"])

    def test_ucrt_bash_contract_rejects_missing_unquoted_or_mismatched_python(self):
        workflow = workflow_sources()
        producer = policy.jobs(workflow)["windows-ucrt64"]
        check = RegistrationTests("test_windows_direct_bash_consumers_preserve_native_python")
        check.test_windows_direct_bash_consumers_preserve_native_python()
        normalize = '          CI_PYTHON_BASH="$(cygpath -u "$CI_PYTHON_EXECUTABLE")"\n'
        for old, new in (
                (normalize, ""),
                (normalize, normalize.replace("-u", "-w")),
                (normalize, normalize.replace('"$CI_PYTHON_EXECUTABLE"', "$CI_PYTHON_EXECUTABLE")),
                (normalize, normalize.replace("CI_PYTHON_EXECUTABLE", "OTHER_PYTHON")),
                ('"$CI_PYTHON_BASH" -I -B', "$CI_PYTHON_BASH -I -B"),
                ('"$CI_PYTHON_BASH" -I -B', "python -I -B"),
                ("${{ steps.python.outputs.python-path }}", "${{ steps.other.outputs.python-path }}"),
                ('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', ""),
                ('"-DPython3_EXECUTABLE=$CI_PYTHON_EXECUTABLE"', '"-DPython3_EXECUTABLE=$OTHER_PYTHON"')):
            with self.subTest(mutation=old, replacement=new):
                self.assertIn(old, producer)
                mutated = workflow.replace(producer, producer.replace(old, new), 1)
                with patch(__name__ + ".workflow_sources", return_value=mutated):
                    with self.assertRaises(AssertionError):
                        check.test_windows_direct_bash_consumers_preserve_native_python()

    def test_windows_direct_bash_consumers_transport_paths_and_refuse_conversion_failure(self):
        jobs = policy.jobs(workflow_sources())
        for job_id, step_name in (("windows-msvc", "Run registered local-check deadlines"),
                                  ("windows-ucrt64", "Prepare fresh RmlUi build root")):
            step, = [block for block in policy.steps(jobs[job_id])
                     if block.startswith("      - name: " + step_name + "\n")]
            # Execute the shipping boundary only; CMake and the interpreter are
            # shell fixtures, so no build or Python environment is needed.
            commands = [line for line in policy.value(step, "run", 8).strip("'").splitlines()
                        if line.startswith(('cmake ', 'CI_PYTHON_', '"'))]
            invoke = commands[-1]
            if job_id == "windows-ucrt64":
                configure = next(block for block in policy.steps(jobs[job_id])
                                 if policy.value(block, "id", 8) == "configure")
                commands.append(policy.value(configure, "run", 8))
            with tempfile.TemporaryDirectory(prefix="selected Python ") as directory:
                selected = Path(directory) / "Python runtime [literal]"
                selected.write_bytes(b'#!/usr/bin/env bash\nprintf "python=%s\\0" "$@"\n')
                selected.chmod(0o755)
                setup = ('cmake() { printf "cmake=%s\\0" "$@"; }\n'
                         'cygpath() { [[ "$#" = 2 && "$1" = -u && "$2" = "$CI_PYTHON_EXECUTABLE" ]] '
                         '|| return 92; printf "%s\\n" "$SELECTED_BASH_PYTHON"; return "$CONVERSION_STATUS"; }\n')
                script = "\n".join(commands) + '\nprintf "native=%s\\0" "$CI_PYTHON_EXECUTABLE"\n'
                for native in ("C:/hostedtoolcache/windows/Python/3.14.8/x64/python.exe",
                               r"D:\Python runtime\3.14.8\python.exe", "C:/PROGRA~1/Python/python.exe",
                               "C:/Python $literal; value/python.exe"):
                    for status, converted in (("0", selected.as_posix()), ("91", selected.as_posix()), ("91", "")):
                        with self.subTest(job=job_id, native=native, conversion_status=status, converted=converted):
                            environment = dict(os.environ, CI_PYTHON_EXECUTABLE=native,
                                               SELECTED_BASH_PYTHON=converted,
                                               CONVERSION_STATUS=status, LOCAL_CHECK_JUNIT="junit result.xml")
                            result = policy.run_bash_script(
                                setup + script, env=environment, capture_output=True,
                                encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                            output = result.stdout.split("\0")[:-1]
                            if status != "0":
                                self.assertEqual(result.returncode, 91, result.stderr)
                                self.assertFalse(any(item.startswith(("python=", "native=")) for item in output))
                                continue
                            self.assertEqual(result.returncode, 0, result.stderr)
                            self.assertEqual([item for item in output if item.startswith("python=")],
                                             ["python=" + arg.replace("$LOCAL_CHECK_JUNIT", "junit result.xml")
                                              for arg in shlex.split(invoke)[1:]])
                            self.assertEqual([item for item in output if item.startswith("cmake=-DPython3_")],
                                             ["cmake=-DPython3_EXECUTABLE=" + native])
                            self.assertEqual(output[-1], "native=" + native)


class TaauShaderContracts(unittest.TestCase):
    def setUp(self):
        self.source = (ROOT / "res/shaders/taau_resolve.frag").read_text(encoding="utf-8")

    def body(self, name):
        match = re.search(r"\b" + name + r"\([^)]*\)\s*\{", self.source)
        self.assertIsNotNone(match, name)
        start = match.end()
        nesting = 1
        for index in range(start, len(self.source)):
            nesting += (self.source[index] == "{") - (self.source[index] == "}")
            if nesting == 0:
                return re.sub(r"//[^\n]*", "", self.source[start:index])
        self.fail("Incomplete shader helper: " + name)

    def sharpen(self, color, mean, lower, upper, sharpness):
        # Evaluate shipping expressions as scalars; the source contract below
        # pins the fixed three-channel reduction and its branch directions.
        body = self.body("sharpenLuma")
        weights = (0.2126, 0.7152, 0.0722)
        luminance = sum(c * w for c, w in zip(color, weights))
        names = {"max": max, "min": min,
                 "clamp": lambda v, lo, hi: min(hi, max(lo, v)),
                 "luminance": luminance,
                 "detail": luminance - sum(c * w for c, w in zip(mean, weights)),
                 "u_sharpness": sharpness}

        def evaluate(expression, **values):
            return eval(expression, {"__builtins__": {}}, dict(names, **values))

        names["gain"] = evaluate(re.search(r"float gain = ([^;]+);", body)[1])
        self.assertGreaterEqual(names["gain"], 0.)
        initial_fraction = re.search(r"float fraction = ([^;]+);", body)
        fraction = evaluate(initial_fraction[1]) if initial_fraction else 1.
        if "vec3 delta =" in body:
            delta_expression = re.search(r"vec3 delta = ([^;]+);", body)[1]
            bounds = re.findall(r"fraction = min\(fraction, ([^;]+)\);", body)
            self.assertEqual(len(bounds), 2)
            for channel, value in enumerate(color):
                delta = evaluate(delta_expression, color=value)
                if delta != 0.:
                    fraction = min(fraction, evaluate(bounds[0 if delta > 0. else 1],
                                   channel=channel, color=color, lower=lower, upper=upper,
                                   delta=[delta] * 3))
        expression = re.search(r"return ([^;]+);", body)[1]
        return tuple(evaluate(expression, color=c, lower=lo, upper=hi, fraction=fraction)
                     for c, lo, hi in zip(color, lower, upper))

    def test_sharpen_uses_luminance_and_bounds_the_published_history(self):
        body = self.body("sharpenLuma")
        for statement in (
            "const vec3 weights = vec3(0.2126, 0.7152, 0.0722);",
            "float luminance = dot(color, weights);",
            "float detail = luminance - dot(mean, weights);",
            "vec3 delta = color * (gain - 1.0);",
            "float fraction = 1.0;",
            "for (int channel = 0; channel < 3; ++channel)",
            "if (delta[channel] > 0.0)",
            "fraction = min(fraction, (upper[channel] - color[channel]) / delta[channel]);",
            "else if (delta[channel] < 0.0)",
            "fraction = min(fraction, (lower[channel] - color[channel]) / delta[channel]);",
            "return color * (1.0 + clamp(fraction, 0.0, 1.0) * (gain - 1.0));",
        ):
            self.assertIn(statement, body)
        self.assertIn("resolved = sharpenLuma(resolved, mean, nmin, nmax);", self.source)
        self.assertNotIn("resolved + u_sharpness * (resolved - mean)", self.source)
        self.assertIn("hist = clamp(hist, nmin, nmax);", self.source)

    def test_sharpen_black_hdr_flat_and_silhouette_inputs(self):
        cases = (
            ((0., 0., 0.), (1., 1., 1.), (0., 0., 0.), (1., 1., 1.)),
            ((0.1, 0.4, 0.05), (0.3, 0.6, 0.9), (0., 0., 0.), (1., 1., 1.)),
            ((0.8, 0.9, 1.), (0.1, 0.3, 0.05), (0.1, 0.3, 0.05), (0.8, 0.9, 1.)),
            ((4., 8., 2.), (2., 4., 1.), (0., 0., 0.), (16., 16., 16.)),
            ((0.2, 0.5, 0.1), (0.2, 0.5, 0.1), (0.2, 0.5, 0.1), (0.2, 0.5, 0.1)),
        )
        for color, mean, lower, upper in cases:
            for sharpness in (0., 0.4):
                with self.subTest(color=color, sharpness=sharpness):
                    result = self.sharpen(color, mean, lower, upper, sharpness)
                    for value, lo, hi in zip(result, lower, upper):
                        self.assertGreaterEqual(value, lo)
                        self.assertLessEqual(value, hi)
                    if sharpness == 0. or color == mean:
                        self.assertEqual(result, color)
                    if color == (0., 0., 0.):
                        self.assertEqual(result, color)
                    if color == (4., 8., 2.) and sharpness > 0.:
                        self.assertGreater(result[0], color[0])
                        self.assertAlmostEqual(result[1] / result[0], 2.)
                        self.assertAlmostEqual(result[2] / result[0], 0.5)

    def test_sharpen_preserves_chroma_when_any_channel_limits_brightening_or_darkening(self):
        # Unequal channel headroom exposes the previous independent RGB clamp.
        # Permutations make each channel the limiting channel in both branches.
        for permutation in ((0, 1, 2), (1, 2, 0), (2, 0, 1)):
            for mean in ((.1, .4, .3), (.21, .8, .4)):
                for color in ((.2, .5, .1), (.2, 0., .1), (0., 0., 0.),
                              (-.2, .5, .1), (4., 8., 2.), (65504., 0., 0.)):
                    lower = tuple(min(c, m) for c, m in zip(color, mean))
                    upper = tuple(max(c, m) for c, m in zip(color, mean))
                    for bounds in ((lower, upper), (color, upper), (lower, color),
                                   (color, color)):
                        ordered = [tuple(v[i] for i in permutation)
                                   for v in (color, mean, *bounds)]
                        for sharpness in (0., .4):
                            with self.subTest(inputs=ordered, sharpness=sharpness):
                                c, m, lo, hi = ordered
                                result = self.sharpen(c, m, lo, hi, sharpness)
                                for channel in range(3):
                                    self.assertGreaterEqual(result[channel], lo[channel] - 1e-9)
                                    self.assertLessEqual(result[channel], hi[channel] + 1e-9)
                                    other = (channel + 1) % 3
                                    self.assertAlmostEqual(result[channel] * c[other],
                                                           result[other] * c[channel], delta=1e-8)
                                if sharpness == 0. or lo == hi:
                                    self.assertEqual(result, c)

    def test_current_reads_clamp_before_filtering_at_all_extents(self):
        body = self.body("currentUv")
        expression = re.search(r"return ([^;]+);", body)
        self.assertIsNotNone(expression)
        for size in (1, 2, 1920, 3840):
            texel = 1. / size
            for uv in (-texel, 0., texel * 0.5, 0.5, 1. - texel * 0.5, 1., 1. + texel):
                with self.subTest(size=size, uv=uv):
                    result = eval(expression[1], {"__builtins__": {}}, {
                        "uv": uv, "u_texel": texel, "vec2": float,
                        "clamp": lambda v, lo, hi: min(hi, max(lo, v)),
                    })
                    self.assertEqual(result, min(1. - texel * 0.5, max(texel * 0.5, uv)))
        self.assertIn("texture(u_current, currentUv(TexCoords))", self.source)
        self.assertIn("texture(u_motion, currentUv(TexCoords))", self.source)
        self.assertIn("sampleUV = currentUv(TexCoords + vec2(float(dx), float(dy)) * u_texel);",
                      self.source)
        self.assertIn("texture(u_current, sampleUV)", self.source)
        self.assertEqual(len(re.findall(r"texture\(u_current,", self.source)), 2)


if __name__ == "__main__":
    unittest.main()
