#!/usr/bin/env python3
"""Isolated stdlib contracts for dependency-expanded compile and tidy checks."""

import argparse
import ast
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import importlib.util
import io
import json
import ntpath
import os
from pathlib import Path, PureWindowsPath
import re
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path
from hang_guard import CMAKE_CONFIGURE_GUARD_SECONDS, HANG_GUARD_SECONDS

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("changed_tus", ROOT / "tools/ci/changed_tus.py")
tus = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tus)


class DependencyIncludesTests(unittest.TestCase):
    def test_common_dependencies_export_system_headers_to_all_consumers(self):
        vendor = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        common = (ROOT / "src/luminumbra_common/CMakeLists.txt").read_text(encoding="utf-8")
        # Exercise the production export commands without fetching dependencies,
        # probing a compiler, compiling a translation unit or running native code.
        exports = re.search(r"foreach\(_common_dependency\b.*?endforeach\(\)", vendor, re.S)
        self.assertIsNotNone(exports)
        dependencies = ("EnTT", "Jolt", "nlohmann_json", "Luau.VM", "Luau.Compiler",
                        "spdlog", "lz4_static", "glm", "FastNoise")
        aliases = {"EnTT": "entt", "lz4_static": "lz4"}
        links = re.search(r"target_link_libraries\(luminumbra_engine PUBLIC(.*?)\)", common, re.S)
        self.assertIsNotNone(links)
        self.assertEqual(links[1].split(),
                         ["luminumbra_profiler", "luminumbra_discovery"] + [aliases.get(name, name) for name in dependencies])
        # Fetched tool/client dependencies must follow the same export policy.
        # In particular meshoptimizer is declared by MakeAvailable before this
        # loop; testing only common-library links would miss its headers.
        self.assertLess(vendor.index("FetchContent_MakeAvailable(EnTT "), exports.start())
        dependencies += ("Luau.Common", "Luau.Ast", "Luau.Bytecode", "meshoptimizer",
                         "rmlui_core", "rmlui_debugger", "glfw", "miniaudio", "soil2", "glad")
        with tempfile.TemporaryDirectory(prefix="dependency includes ") as temporary:
            source = Path(temporary).resolve()
            build = source / "build"
            project = ["cmake_minimum_required(VERSION 3.20)",
                       "project(DependencyIncludes LANGUAGES NONE)"]
            # Optional dependencies may all be absent; the guarded export must
            # configure successfully before any of these targets exists too.
            project.append(exports[0])
            for name in dependencies:
                project += [f"add_library({name} INTERFACE)",
                            f"target_include_directories({name} INTERFACE "
                            f'"$<BUILD_INTERFACE:${{CMAKE_CURRENT_SOURCE_DIR}}/{name}>" '
                            f'"$<INSTALL_INTERFACE:include/{name}>")']
            project.append(exports[0])
            # Late-added paths model generated overlays such as Jolt's startup
            # headers. Exporting a snapshot would silently miss these paths.
            for name in dependencies:
                project += [f'target_include_directories({name} INTERFACE '
                            f'"${{CMAKE_CURRENT_BINARY_DIR}}/{name}")',
                            f'file(GENERATE OUTPUT "${{CMAKE_CURRENT_BINARY_DIR}}/{name}.txt" '
                            f'CONTENT "$<TARGET_PROPERTY:{name},INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>")']
            project += ["add_library(first_party INTERFACE)",
                        'target_include_directories(first_party INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")',
                        'file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/first_party.txt" '
                        'CONTENT "$<TARGET_PROPERTY:first_party,INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>")']
            (source / "CMakeLists.txt").write_text("\n".join(project) + "\n", encoding="utf-8")
            subprocess.run(["cmake", "-S", str(source), "-B", str(build), "-G", "Ninja"],
                           check=True, capture_output=True, text=True, encoding="utf-8", timeout=300)
            for name in dependencies:
                with self.subTest(dependency=name):
                    self.assertEqual((build / f"{name}.txt").read_text(encoding="utf-8").split(";"),
                                     [(source / name).as_posix(), (build / name).as_posix()])
            self.assertEqual((build / "first_party.txt").read_text(encoding="utf-8"), "")

    def test_asset_round_trip_vendor_search_paths_are_system_includes(self):
        source = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        blocks = re.findall(
            r"target_include_directories\(asset_processor_round_trip_test\s+(.*?)\)",
            source, re.S)
        system_paths = [path for block in blocks if block.startswith("SYSTEM PRIVATE")
                        for path in block.split()[2:]]
        regular_paths = [path for block in blocks if block.startswith("PRIVATE")
                         for path in block.split()[1:]]
        for path in ("../vendor/cgltf", "../third_party/cgltf", "../third_party/meshoptimizer/src",
                     "../external/cgltf", "../external/meshoptimizer/src"):
            with self.subTest(path=path):
                self.assertIn(path, system_paths)
                self.assertNotIn(path, regular_paths)
        for path in ("../src", "../tools"):
            with self.subTest(path=path):
                self.assertIn(path, regular_paths)
                self.assertNotIn(path, system_paths)

    def test_common_and_client_vendor_roots_are_system_includes(self):
        for path, target in (("src/luminumbra_common/CMakeLists.txt", "luminumbra_engine"),
                             ("src/CMakeLists.txt", "luminumbra_client_engine")):
            with self.subTest(target=target):
                source = (ROOT / path).read_text(encoding="utf-8")
                source = re.sub(r"#[^\n]*", "", source)
                blocks = re.findall(r"target_include_directories\(" + target + r"\s+(.*?)\)",
                                    source, re.S)
                vendor = '"${CMAKE_SOURCE_DIR}/vendor"' if target == "luminumbra_engine" else "${CMAKE_SOURCE_DIR}/vendor"
                self.assertTrue(any(block.startswith("SYSTEM PUBLIC") and vendor in block.split()
                                    for block in blocks))
                self.assertFalse(any(not block.startswith("SYSTEM") and vendor in block.split()
                                     for block in blocks))


class ChangedTranslationUnitsTests(unittest.TestCase):
    def test_windows_reparse_entries_are_refused_by_every_tree_consumer(self):
        real_lstat = os.lstat
        marked = self.src / "redirect"
        marked.mkdir()
        (marked / "input.hpp").write_text("same content\n", encoding="utf-8")

        def metadata(path, *args, **kwargs):
            info = real_lstat(path, *args, **kwargs)
            fields = {name: getattr(info, name) for name in dir(info) if name.startswith("st_")}
            fields["st_file_attributes"] = 0x400 if same_path(path, marked) else 0
            return SimpleNamespace(**fields)

        actions = (
            lambda: tus.check_pch_search_roots("g++", {self.src}),
            lambda: tus.directory_entries(self.src),
            lambda: tus.directory_stamp(marked),
            lambda: tus.configured_header_inputs(self.root, self.build),
            lambda: tus.checked_resolve(marked / "input.hpp"),
        )
        with patch.object(tus._DEPS._PATH_SAFETY, "WINDOWS", True), \
                patch.object(os, "lstat", side_effect=metadata):
            for action in actions:
                with self.subTest(action=action), self.assertRaisesRegex(tus.SelectionError, "reparse point"):
                    action()

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="changed tus ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.src = self.root / "src"
        self.src.mkdir()
        self.build = self.root / "scratch/build with spaces"
        self.build.mkdir(parents=True)
        self.a = self.src / "a with spaces.cpp"
        self.b = self.src / "b.cpp"
        self.header = self.src / "transitive header.hpp"
        self.other = self.src / "ordinary.hpp"
        self.generated = self.build / "generated.hpp"
        for file in (self.a, self.b, self.header, self.other, self.generated):
            file.write_text("// fixture\n", encoding="utf-8")
        (self.root / ".clang-tidy").write_text("Checks: '-*,bugprone-*'\n", encoding="utf-8")
        (self.root / "scripts").mkdir()
        (self.root / "scripts/tidy.sh").write_text((ROOT / "scripts/tidy.sh").read_text(encoding="utf-8"), encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text("", encoding="utf-8")
        self.raw = [self.raw_entry(self.a), self.raw_entry(self.b)]
        self.save_db()
        self.commands = []
        self.mock_execute = patch.object(tus, "execute", side_effect=self.fake_execute).start()
        # Most tests model compiler replay; dedicated search-list tests below
        # exercise the real probe with subprocess results for both drivers.
        patch.object(tus, "compiler_header_roots", return_value=set()).start()
        self.addCleanup(patch.stopall)

    def raw_entry(self, source, extra=(), directory=None):
        return {"file": str(source), "directory": str(directory or self.build),
                "arguments": ["/usr/bin/g++", "-O3", "-DNDEBUG", "-ffp-contract=off",
                              "-I", str(self.src), *extra, "-c", str(source), "-o", "original.o",
                              "-MD", "-MF", "original.d"]}

    def save_db(self):
        (self.build / "compile_commands.json").write_text(json.dumps(self.raw), encoding="utf-8")

    def entries(self):
        return tus.read_database(self.root, self.build)

    def fake_execute(self, command, directory, check=True):
        self.commands.append((command, directory))
        if "-M" in command:
            _, operands = tus.parse_arguments(command[:-3])
            source = (directory / operands[0]).resolve()
            paths = [source, self.other, self.generated]
            # A transitive conditional header is consumed by only one target
            # variant, and a separate include is visible only to the analyzer.
            if "-DENABLE_FEATURE" in command or "-D__clang_analyzer__" in command:
                paths.append(self.header)
            escape = lambda p: str(p).replace("$", "$$").replace(" ", "\\ ").replace("#", "\\#")
            output = "selected-tu: " + " \\\n ".join(map(escape, paths)) + "\n"
            return subprocess.CompletedProcess(command, 0, output, "")
        return subprocess.CompletedProcess(command, 0, "", "")

    def select(self, changed):
        return tus.select(self.root, self.entries(), set(changed), 2, self.build)

    def check_commands(self):
        return [(command, directory) for command, directory in self.commands if "-M" not in command]

    def compile_commands_by_variant(self):
        # Workers may finish in either order; output names retain input indices.
        return sorted(self.check_commands(), key=lambda item: int(Path(item[0][-1]).stem))

    def arguments(self, command="compile", **updates):
        values = dict(command=command, ccache=False, jobs=2,
                      config_file=Path(".clang-tidy"), also_ci_gate=False,
                      warning_profile="none", write_warning_baseline=None,
                      baseline_records=[], clean_prefixes=())
        values.update(updates)
        return argparse.Namespace(**values)

    def test_changed_source_selects_every_command_variant_after_scanning(self):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        selected, report = self.select([self.a])
        self.assertEqual([e["file"] for e in selected], [self.a, self.a])
        self.assertEqual(report["scan_variants"], 3)
        self.assertEqual(len(self.commands), 6)
        self.assertTrue(all("-M" in command for command, _ in self.commands))

    def test_changed_source_selects_its_includers_in_both_contexts(self):
        self.raw.append(self.raw_entry(self.b, ["-DENABLE_FEATURE"]))
        self.raw[-1]["arguments"][0] = "clang++"
        self.save_db()
        execute = self.fake_execute

        def including_execute(command, directory, check=True):
            result = execute(command, directory, check)
            if str(self.b) in command and ("-DENABLE_FEATURE" in command
                                          or "-D__clang_analyzer__" in command):
                escaped = str(self.a).replace(" ", "\\ ")
                result.stdout = result.stdout.rstrip("\n") + " " + escaped + "\n"
            return result

        self.mock_execute.side_effect = including_execute
        selected, report = self.select([self.a])
        self.assertEqual([e["file"] for e in selected], [self.a, self.b, self.b])
        self.assertEqual(report["scan_variants"], 3)
        self.assertFalse(report["full_selection"])
        self.assertEqual(len(self.commands), 6)

    def test_included_only_source_selects_only_consuming_variants(self):
        included = self.src / "included.cpp"
        included.write_text("// included fixture\n", encoding="utf-8")
        self.raw.append(self.raw_entry(self.b, ["-DENABLE_FEATURE"]))
        self.save_db()

        def scan(entry):
            return {entry["file"]} | ({included} if "-DENABLE_FEATURE" in entry["arguments"] else set())

        with patch.object(tus, "dependencies", side_effect=scan):
            selected, report = self.select([included])
        self.assertEqual(len(selected), 1)
        self.assertEqual(selected[0]["file"], self.b)
        self.assertIn("-DENABLE_FEATURE", selected[0]["arguments"])
        self.assertFalse(report["full_selection"])

    def test_failed_source_scan_never_silently_omits_includers(self):
        self.mock_execute.side_effect = tus.SelectionError("scan failed")
        with self.assertRaisesRegex(tus.SelectionError, "scan failed"):
            self.select([self.a])

    def test_transitive_headers_scan_actual_flags_in_both_contexts(self):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        selected, report = self.select([self.header])
        self.assertEqual(len(selected), 3)
        self.assertEqual(report["scan_variants"], 3)
        self.assertEqual(len(self.commands), 6)
        self.assertTrue(any("-DENABLE_FEATURE" in command for command, _ in self.commands))
        self.assertEqual(sum("-D__clang_analyzer__" in c for c, _ in self.commands), 3)
        for command, directory in self.commands:
            self.assertEqual(directory, self.build)
            self.assertIn(str(self.src), command)
            self.assertNotIn("original.o", command)
            self.assertNotIn("original.d", command)

    def test_conditional_headers_map_only_consuming_variant(self):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        def scan(entry):
            return {entry["file"]} | ({self.header} if "-DENABLE_FEATURE" in entry["arguments"] else set())
        with patch.object(tus, "dependencies", side_effect=scan):
            selected, _ = self.select([self.header])
        self.assertEqual(len(selected), 1)
        self.assertIn("-DENABLE_FEATURE", selected[0]["arguments"])

    def test_generated_headers_are_real_dependencies(self):
        selected, _ = self.select([self.generated])
        self.assertEqual(len(selected), 2)

    def test_untracked_source_missing_database_is_failure(self):
        source = self.src / "new.cpp"
        source.write_text("// new", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
            self.select([source])

    def test_untracked_header_selects_its_consumers(self):
        selected, _ = self.select([self.header])
        self.assertEqual(len(selected), 2)

    def test_unmatched_header_falls_back_after_complete_scan(self):
        unused = self.src / "unused.hpp"
        unused.write_text("unused", encoding="utf-8")
        selected, report = self.select([unused])
        self.assertEqual(len(selected), 2)
        self.assertEqual(report["scan_variants"], 2)
        self.assertTrue(report["full_selection"])
        self.assertIn("changed header has no proven dependency mapping", report["selection_fallback"])

    def test_configured_and_copied_headers_map_back_to_inputs(self):
        for command in (
            'configure_file("${CMAKE_SOURCE_DIR}/src/ordinary.hpp" "${generated}" @ONLY)',
            'configure_file("${CMAKE_SOURCE_DIR}/src/ordinary.hpp" "${generated}" COPYONLY)',
            'file(COPY_FILE "${CMAKE_SOURCE_DIR}/src/ordinary.hpp" "${generated}")',
            'file(COPY "${CMAKE_SOURCE_DIR}/src/ordinary.hpp" DESTINATION "${CMAKE_BINARY_DIR}")',
        ):
            with self.subTest(command=command):
                output = self.build / ("ordinary.hpp" if command.startswith('file(COPY ') else "generated.hpp")
                output.write_text("configured or copied content", encoding="utf-8")
                (self.root / "CMakeLists.txt").write_text(
                    'set(generated "${CMAKE_BINARY_DIR}/generated.hpp")\n' + command, encoding="utf-8")
                def scan(entry):
                    return {entry["file"]} | ({output} if entry["file"] == self.a else {self.header})
                with patch.object(tus, "dependencies", side_effect=scan):
                    selected, report = self.select([self.other])
                self.assertEqual([e["file"] for e in selected], [self.a])
                self.assertFalse(report["full_selection"])

    def test_copy_mapping_chain_includes_direct_and_indirect_consumers(self):
        intermediate = self.build / "intermediate.hpp"
        intermediate.write_text("intermediate", encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text(
            'configure_file("${CMAKE_SOURCE_DIR}/src/ordinary.hpp" "${CMAKE_BINARY_DIR}/intermediate.hpp" COPYONLY)\n'
            'file(COPY_FILE "${CMAKE_BINARY_DIR}/intermediate.hpp" "${CMAKE_BINARY_DIR}/generated.hpp")\n', encoding="utf-8")
        with patch.object(tus, "dependencies", side_effect=lambda e: {
                e["file"], self.other if e["file"] == self.a else self.generated}):
            selected, report = self.select([self.other])
        self.assertEqual(len(selected), 2)
        self.assertFalse(report["full_selection"])

    def test_unknown_generated_relationship_widens_even_a_direct_header_match(self):
        with patch.object(tus, "dependencies", side_effect=lambda e: {
                e["file"], self.other if e["file"] == self.a else self.generated}):
            selected, report = self.select([self.other])
        self.assertEqual(len(selected), 2)
        self.assertIn("generated dependency has no proven input mapping", report["selection_fallback"])

    def test_unresolved_copy_variables_do_not_establish_a_mapping(self):
        (self.root / "CMakeLists.txt").write_text(
            'configure_file("${unknown}/ordinary.hpp" "${CMAKE_BINARY_DIR}/generated.hpp")', encoding="utf-8")
        selected, report = self.select([self.other])
        self.assertEqual(len(selected), 2)
        self.assertTrue(report["full_selection"])

    def test_ambiguous_copy_syntax_widens_even_a_direct_match(self):
        for text in (
            'file(COPY "${CMAKE_SOURCE_DIR}/src" DESTINATION "${CMAKE_BINARY_DIR}")',
            'configure_file("src/ordinary.hpp" "generated(with-parens).hpp")',
            'configure_file("${unknown}/ordinary.hpp" "${CMAKE_BINARY_DIR}/generated.hpp")',
        ):
            with self.subTest(text=text):
                (self.root / "CMakeLists.txt").write_text(text, encoding="utf-8")
                with patch.object(tus, "dependencies", side_effect=lambda e: {e["file"], self.other}):
                    selected, report = self.select([self.other])
                self.assertEqual(len(selected), 2)
                self.assertIn("unresolved configure/copy relationships", report["selection_fallback"])

    def assert_unproven_cmake_selects_full_scope(self, text):
        (self.root / "CMakeLists.txt").write_text(text, encoding="utf-8")
        # The direct consumer makes the changed input appear matched even if a
        # bad mapping incorrectly drops the generated-header consumer.
        with patch.object(tus, "dependencies", side_effect=lambda e: {
                e["file"], self.header if e["file"] == self.a else self.generated}):
            selected, report = self.select([self.header])
        self.assertEqual([e["file"] for e in selected], [self.a, self.b])
        self.assertTrue(report["full_selection"])
        self.assertIn("unresolved configure/copy relationships", report["selection_fallback"])
        self.assertEqual(tus.configured_header_inputs(self.root, self.build), ({}, True))

    def test_if_off_override_cannot_drop_generated_header_consumer(self):
        self.assert_unproven_cmake_selects_full_scope(
            'set(input "${CMAKE_SOURCE_DIR}/src/transitive header.hpp")\n'
            'if(OFF)\n'
            '  set(input "${CMAKE_SOURCE_DIR}/src/ordinary.hpp")\n'
            'endif()\n'
            'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)\n')

    def test_control_flow_assignments_and_copies_never_establish_provenance(self):
        for opening, closing in (
            ("if(OFF)", "endif()"),
            ("if(OFF)\nelseif(ON)", "endif()"),
            ("if(OFF)\nelse()", "endif()"),
            ("foreach(item IN ITEMS first second)", "endforeach()"),
            ("while(OFF)", "endwhile()"),
            ("function(generate)", "endfunction()"),
            ("macro(generate)", "endmacro()"),
        ):
            for statement in (
                'set(input "${CMAKE_SOURCE_DIR}/src/ordinary.hpp")',
                'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)',
                'file(COPY_FILE "${input}" "${CMAKE_BINARY_DIR}/generated.hpp")',
            ):
                with self.subTest(opening=opening, statement=statement):
                    self.assert_unproven_cmake_selects_full_scope(
                        'set(input "${CMAKE_SOURCE_DIR}/src/transitive header.hpp")\n'
                        + opening + '\n' + statement + '\n' + closing + '\n'
                        'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)\n')

    def test_unsupported_mutations_and_syntax_invalidate_all_script_mappings(self):
        for unsupported in (
            'unset(input)', 'list(POP_BACK input)',
            'string(REPLACE header ordinary input "${input}")',
            'include(overrides.cmake)', 'override_input()',
            'set(input changed.hpp CACHE STRING "input" FORCE)',
            'set(input)', 'set(input changed.hpp PARENT_SCOPE)',
            'set(input "${unknown}")', 'set(input "[=[quoted]=]")',
            'set(input "unterminated)', 'set(input nested(value))',
            'set(input "escaped\\;value")', 'trailing garbage',
            'file(READ input contents)',
            'configure_file(input output UNSUPPORTED)',
        ):
            for before in (False, True):
                with self.subTest(unsupported=unsupported, before=before):
                    supported = (
                        'set(input "${CMAKE_SOURCE_DIR}/src/transitive header.hpp")\n'
                        'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)\n')
                    self.assert_unproven_cmake_selects_full_scope(
                        unsupported + '\n' + supported if before else supported + unsupported)

    def test_unsupported_other_script_invalidates_cross_script_provenance(self):
        (self.root / "overrides.cmake").write_text('override_input()\n', encoding="utf-8")
        self.assert_unproven_cmake_selects_full_scope(
            'configure_file("${CMAKE_SOURCE_DIR}/src/transitive header.hpp" '
            '"${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)\n')

    def test_short_parent_scope_form_cannot_override_local_input(self):
        # With no value, PARENT_SCOPE removes the parent's variable and leaves
        # this scope's input unchanged. Quoting does not disable the keyword.
        (self.root / "PARENT_SCOPE").write_text("unrelated literal file", encoding="utf-8")
        for value in ("PARENT_SCOPE", '"PARENT_SCOPE"'):
            with self.subTest(value=value):
                self.assert_unproven_cmake_selects_full_scope(
                    'set(input "${CMAKE_SOURCE_DIR}/src/transitive header.hpp")\n'
                    f'set(input {value})\n'
                    'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY)\n')

    def test_literal_zero_and_quoted_hash_are_valid_mapping_inputs(self):
        source = self.root / "0"
        source.write_text("literal input", encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text(
            '# if(OFF)\nset(input 0)\nset(label "literal # comment")\n'
            'configure_file("${input}" "${CMAKE_BINARY_DIR}/generated.hpp" COPYONLY) # end\n', encoding="utf-8")
        self.assertEqual(tus.configured_header_inputs(self.root, self.build),
                         ({self.generated: {source}}, False))

    def test_configure_output_directory_outside_build_requires_full_scope(self):
        output_dir = self.root / "include"
        output_dir.mkdir()
        generated = output_dir / self.header.name
        generated.write_text("generated content", encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text(
            'configure_file("${CMAKE_SOURCE_DIR}/src/transitive header.hpp" '
            '"${CMAKE_SOURCE_DIR}/include" COPYONLY)\n', encoding="utf-8")
        with patch.object(tus, "dependencies", side_effect=lambda e: {
                e["file"], self.header if e["file"] == self.a else generated}):
            selected, report = self.select([self.header])
        self.assertEqual([e["file"] for e in selected], [self.a, self.b])
        self.assertTrue(report["full_selection"])
        self.assertIn("unresolved configure/copy relationships", report["selection_fallback"])
        self.assertEqual(tus.configured_header_inputs(self.root, self.build), ({}, True))

    def test_engine_version_script_requires_full_scope_for_control_flow(self):
        declaration = (ROOT / "cmake/engine_version.cmake").read_text(encoding="utf-8")
        self.assertIn('"${CMAKE_SOURCE_DIR}/src/luminumbra_common/core/EngineVersion.h.in"', declaration)
        self.assertIn("if(Git_FOUND)", declaration)
        mappings, incomplete = tus.configured_header_inputs(ROOT, self.build)
        self.assertEqual(mappings, {})
        self.assertTrue(incomplete)

    def test_non_utf8_cmake_script_requires_full_scope(self):
        (self.root / "external.cmake").write_bytes(b"# legacy comment: \x92\n")
        self.assertEqual(tus.configured_header_inputs(self.root, self.build), ({}, True))
        selected, report = self.select([self.header])
        self.assertEqual([e["file"] for e in selected], [self.a, self.b])
        self.assertTrue(report["full_selection"])
        self.assertIn("unresolved configure/copy relationships", report["selection_fallback"])

    def test_cmake_fallback_reason_is_printed_and_inputs_are_unchanged(self):
        self.assert_unproven_cmake_selects_full_scope('if(OFF)\nendif()\n')
        before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
        stream = io.StringIO()
        with patch.object(tus, "changed_paths", return_value={self.header}), patch.object(tus, "run_checks"):
            with redirect_stdout(stream):
                self.assertEqual(tus.main(["compile", "--root", str(self.root),
                                           "--build-dir", str(self.build)]), 0)
        report = json.loads(stream.getvalue().splitlines()[0])
        self.assertTrue(report["full_selection"])
        self.assertIn("unresolved configure/copy relationships", report["selection_fallback"])
        self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()})

    def test_deleted_source_selects_remaining_tree_and_stale_entry_fails(self):
        self.a.unlink()
        self.raw = [self.raw[1]]
        self.save_db()
        selected, report = self.select([self.a])
        self.assertEqual([e["file"] for e in selected], [self.b])
        self.assertTrue(report["full_selection"])
        self.raw.append(self.raw_entry(self.a))
        self.save_db()
        with self.assertRaisesRegex(tus.SelectionError, "incomplete|deleted"):
            self.select([self.a])

    def test_deleted_header_conservatively_selects_all_or_fails_scan(self):
        self.header.unlink()
        with patch.object(tus, "dependencies", side_effect=lambda e: {e["file"]}):
            selected, report = self.select([self.header])
        self.assertEqual(len(selected), 2)
        self.assertTrue(report["full_selection"])
        with self.assertRaisesRegex(tus.SelectionError, "incomplete"):
            self.select([self.header])

    def test_deleted_source_still_scans_when_a_deferred_full_selection_would_skip(self):
        # An included .cpp that is deleted must not ride the deferred-selection shortcut:
        # the dependents that still include it have to be found, or the scan must fail.
        self.a.unlink()
        self.raw = [self.raw[1]]
        self.save_db()
        entries = self.entries()
        with patch.object(tus, "dependencies", side_effect=lambda e: {e["file"]}) as scan:
            selected, report = tus.select(self.root, entries, {self.a}, 2, self.build, scan_full=False)
        self.assertEqual(scan.call_count, 1)
        self.assertFalse(report["scan_skipped"])
        self.assertEqual(report["scan_variants"], 1)
        self.assertEqual([e["file"] for e in selected], [self.b])
        failure = tus.SelectionError("incomplete dependency scan: still includes the deleted source")
        with patch.object(tus, "dependencies", side_effect=failure):
            with self.assertRaisesRegex(tus.SelectionError, "incomplete dependency scan"):
                tus.select(self.root, entries, {self.a}, 2, self.build, scan_full=False)
        # Control: a full selection that changed no source keeps the shortcut.
        with patch.object(tus, "dependencies", side_effect=failure) as scan:
            _, report = tus.select(self.root, entries, {self.root / "CMakeLists.txt"}, 2, self.build,
                                   scan_full=False)
        scan.assert_not_called()
        self.assertTrue(report["scan_skipped"])

    def test_build_flags_dependency_and_unknown_edits_select_all(self):
        for name in ("CMakeLists.txt", "vendor/CMakeLists.txt", "CMakePresets.json", "toolchain", "scripts/flags.sh"):
            selected, report = self.select([self.root / name])
            self.assertEqual(len(selected), 2, name)
            self.assertTrue(report["full_selection"])

    def test_documentation_python_only_select_no_native_work(self):
        selected, report = self.select([self.root / "docs/usage.md", self.root / "tools/audio/bank_validate.py"])
        self.assertEqual(selected, [])
        self.assertEqual(report["scan_variants"], 0)

    def test_missing_database_entries_report_disabled_configuration(self):
        missing = self.src / "OptionalBackend.cpp"
        missing.write_text("optional", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "disabled configuration"):
            self.select([missing])

    def test_profile_only_fixture_uses_excluded_source_full_selection(self):
        fixture = self.root / "test/core/profiler_enabled_compile.cpp"
        fixture.parent.mkdir(parents=True)
        fixture.write_text("// enabled configuration only\n", encoding="utf-8")
        selected, report = self.select([fixture])
        self.assertEqual({entry["file"] for entry in selected}, {self.a, self.b})
        self.assertTrue(report["full_selection"])
        self.assertEqual(report["scan_variants"], 2)
        self.assertEqual(report["included_sources"], [])
        # Exemption is exact: disabled and unknown fixtures still need commands.
        for name in ("profiler_disabled_compile.cpp", "unknown_enabled_compile.cpp"):
            sibling = fixture.with_name(name)
            sibling.write_text("// needs a database command\n", encoding="utf-8")
            with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
                self.select([sibling])
        # An excluded source cannot bypass empty or failed dependency scans.
        with patch.object(tus, "dependencies", side_effect=tus.SelectionError("scan failed")):
            with self.assertRaisesRegex(tus.SelectionError, "scan failed"):
                self.select([fixture])
        self.raw = []
        self.save_db()
        with self.assertRaisesRegex(tus.SelectionError, "incomplete selection"):
            self.select([fixture])

    def test_standalone_static_scene_test_uses_excluded_source_full_selection(self):
        fixture = self.root / "test/static_scene/static_scene_test.cpp"
        fixture.parent.mkdir(parents=True)
        fixture.write_text("// standalone tools/static_scene build only\n", encoding="utf-8")
        selected, report = self.select([fixture])
        self.assertEqual({entry["file"] for entry in selected}, {self.a, self.b})
        self.assertTrue(report["full_selection"])
        self.assertEqual(report["included_sources"], [])
        # Exemption is exact: a sibling source still needs a database command.
        sibling = fixture.with_name("static_scene_other_test.cpp")
        sibling.write_text("// needs a database command\n", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
            self.select([sibling])

    def test_power_loss_shim_uses_excluded_source_full_selection(self):
        fixture = self.root / "tools/persistence/powerloss_shim.c"
        fixture.parent.mkdir(parents=True)
        fixture.write_text("/* compiled by the recovery qualification runner only */\n", encoding="utf-8")
        selected, report = self.select([fixture])
        self.assertEqual({entry["file"] for entry in selected}, {self.a, self.b})
        self.assertTrue(report["full_selection"])
        self.assertEqual(report["included_sources"], [])
        # Exemption is exact: a sibling source still needs a database command.
        sibling = fixture.with_name("other_shim.c")
        sibling.write_text("/* needs a database command */\n", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
            self.select([sibling])

    def test_diligent_exclusions_match_optional_backend_sources(self):
        manifest = (ROOT / "src/luminumbra_client/sources.cmake").read_text(encoding="utf-8")
        backend = manifest.split("set(CLIENT_RHI_VULKAN_SOURCES", 1)[1].split(")", 1)[0]
        prefix = "src/luminumbra_client/rendering/rhi/diligent/"
        expected = {prefix + name for name in re.findall(r"/diligent/(\w+\.cpp)", backend)}
        self.assertIn(prefix + "LineDraw.cpp", expected)
        self.assertEqual({path for path in tus._CONFIGURATION_ONLY_SOURCES
                          if path.startswith(prefix)}, expected)

    def test_vulkan_test_exclusions_match_the_diligent_block(self):
        manifest = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        block = manifest.split("if(LUMINUMBRA_ENABLE_DILIGENT)", 1)[1].split("\nendif()", 1)[0]
        gated = {"test/" + path for path in re.findall(r"rendering/rhi_vulkan_\w+_test\.cpp", block)}
        self.assertIn("test/rendering/rhi_vulkan_capture_test.cpp", gated)
        self.assertEqual({path for path in tus._CONFIGURATION_ONLY_SOURCES
                          if path.startswith("test/rendering/rhi_vulkan_")}, gated)
        # The rewrite rules run even without a device. Losing their command must fail.
        rewrite = self.root / "test/rendering/rhi_vulkan_rewrite_test.cpp"
        rewrite.parent.mkdir(parents=True)
        rewrite.write_text("// always built\n", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
            self.select([rewrite])

    def test_optional_sources_are_checked_when_configured(self):
        for relative in ("test/rendering/rhi_vulkan_capture_test.cpp",
                         "test/rendering/rhi_pilot_flip_test.cpp",
                         "test/rendering/matlib_render_test.cpp",
                         "test/rendering/shader_scene_render_test.cpp",
                         "test/rendering/shaderball_render_test.cpp",
                         "test/rendering/static_preview_render_test.cpp",
                         "test/static_preview/viewport_protocol_test.cpp",
                         "tools/static_preview/ViewportProtocol.cpp",
                         "tools/static_preview/ViewportServe.cpp",
                         "tools/static_preview/main.cpp",
                         "tools/perf/profkit/selftest/marker_writer.cpp",
                         "tools/perf/profkit/selftest/planted.cpp"):
            with self.subTest(source=relative):
                fixture = self.root / relative
                fixture.parent.mkdir(parents=True, exist_ok=True)
                fixture.write_text("// optional source\n", encoding="utf-8")
                self.raw = [self.raw_entry(self.a), self.raw_entry(self.b)]
                self.save_db()
                selected, report = self.select([fixture])
                self.assertTrue(report["full_selection"])
                self.assertEqual({entry["file"] for entry in selected}, {self.a, self.b})

                self.raw.append(self.raw_entry(fixture))
                self.save_db()
                selected, report = self.select([fixture])
                self.assertFalse(report["full_selection"])
                self.assertEqual([entry["file"] for entry in selected], [fixture])

    def test_diligent_only_units_use_excluded_source_full_selection(self):
        # The fast databases configure LUMINUMBRA_ENABLE_DILIGENT=OFF.
        # Changes to these units must still select fully.
        for relative in ("src/luminumbra_client/rendering/rhi/Device.cpp",
                         "src/luminumbra_client/rendering/rhi/diligent/DeviceVk.cpp",
                         "src/luminumbra_client/rendering/rhi/diligent/FrameProfiler.cpp",
                         "src/luminumbra_client/rendering/rhi/diligent/FullscreenDevice.cpp",
                         "src/luminumbra_client/rendering/rhi/diligent/GpuTimestamps.cpp",
                         "src/luminumbra_client/rendering/rhi/diligent/LineDraw.cpp",
                         "test/rendering/rhi_vulkan_device_test.cpp",
                         "test/rendering/rhi_vulkan_pass_test.cpp",
                         "test/rendering/rhi_vulkan_profiling_test.cpp",
                         "test/rendering/dual_backend_diligent.cpp",
                         "test/rendering/rhi_device_bringup_test.cpp"):
            fixture = self.root / relative
            fixture.parent.mkdir(parents=True, exist_ok=True)
            fixture.write_text("// Diligent configuration only\n", encoding="utf-8")
            selected, report = self.select([fixture])
            self.assertEqual({entry["file"] for entry in selected}, {self.a, self.b})
            self.assertTrue(report["full_selection"])
            self.assertEqual(report["included_sources"], [])
            # Exemption is exact: a sibling source still needs a database command.
            sibling = fixture.with_name("Other" + fixture.name)
            sibling.write_text("// needs a database command\n", encoding="utf-8")
            with self.assertRaisesRegex(tus.SelectionError, "missing compile database"):
                self.select([sibling])

    def test_native_python_generators_invalidate_selection(self):
        selected, report = self.select([self.root / "tools/config_codegen.py"])
        self.assertEqual(len(selected), 2)
        self.assertTrue(report["full_selection"])

    def test_empty_database_cannot_prove_header_selection(self):
        self.raw = []
        self.save_db()
        with self.assertRaisesRegex(tus.SelectionError, "incomplete selection"):
            self.select([self.header])

    def test_failed_scan_never_silently_omits_tu(self):
        self.mock_execute.side_effect = tus.SelectionError("scan failed")
        with self.assertRaisesRegex(tus.SelectionError, "scan failed"):
            self.select([self.header])

    def test_malformed_or_incomplete_dependency_output_fails(self):
        for output in ("not a rule", "target: missing.hpp", f"target: {self.other}"):
            self.mock_execute.side_effect = None
            self.mock_execute.return_value = subprocess.CompletedProcess([], 0, output, "")
            with self.assertRaises(tus.SelectionError):
                self.select([self.header])

    def test_paths_with_spaces_hash_and_dollar(self):
        unusual = self.src / "a #$ file.cpp"
        unusual.write_text("unusual", encoding="utf-8")
        self.raw = [self.raw_entry(unusual)]
        self.save_db()
        output = "target: " + str(unusual).replace("$", "$$").replace(" ", "\\ ").replace("#", "\\#")
        self.mock_execute.side_effect = None
        self.mock_execute.return_value = subprocess.CompletedProcess([], 0, output, "")
        selected, report = self.select([self.header])
        self.assertEqual([e["file"] for e in selected], [unusual])
        self.assertTrue(report["full_selection"])

    @unittest.skipUnless(os.name == "posix", "Windows forbids newline characters in filenames")
    def test_newline_filename_is_selected_on_posix(self):
        newline = self.src / "new\nline.cpp"
        newline.write_text("source", encoding="utf-8")
        self.raw = [self.raw_entry(newline)]
        self.save_db()
        # Selection preserves pathname bytes when a dependency graph is known.
        # Make output cannot encode this name unambiguously; scanning refuses it.
        with patch.object(tus, "dependencies", return_value={newline}):
            selected, _ = self.select([newline])
        self.assertEqual(selected[0]["file"], newline)
        with self.assertRaisesRegex(tus.SelectionError, "incomplete dependency scan"):
            self.select([newline])

    def test_relative_database_source_and_shell_quoted_command(self):
        self.raw[0]["file"] = os.path.relpath(self.a, self.build)
        self.raw[0]["command"] = shlex.join(self.raw[0].pop("arguments"))
        self.save_db()
        self.assertEqual(self.entries()[0]["file"], self.a)

    def test_malformed_commands_and_unsafe_options_fail_before_execution(self):
        for arguments in ([], [1], "g++ source.cpp", ["sh", "-c", "anything"],
                          ["g++", "@response"], ["g++", "-o"], ["g++", "-fplugin=plugin"],
                          ["g++", "-save-temps"], ["g++", "-Wp,-MD,escape"], ["g++", str(self.b)]):
            self.raw[0]["arguments"] = arguments
            self.save_db()
            with self.assertRaises(tus.SelectionError, msg=str(arguments)):
                self.entries()
        self.assertEqual(self.commands, [])

    def test_windows_and_versioned_compilers_preserve_executable_paths(self):
        for compiler in ("gcc.exe", "clang.exe", "g++.exe", "clang++.exe", "g++-14", "clang++-18",
                         "G++-14.EXE", "CLANG++-18.EXE",
                         "x86_64-w64-mingw32-g++-14.exe",
                         r"C:\msys64\ucrt64\bin\g++.exe",
                         r"C:\Program Files\LLVM\bin\clang++.exe"):
            for command_string in (False, True):
                with self.subTest(compiler=compiler, command_string=command_string):
                    self.raw = [self.raw_entry(self.a)]
                    self.raw[0]["arguments"][0] = compiler
                    if command_string:
                        arguments = self.raw[0].pop("arguments")
                        self.raw[0]["command"] = (subprocess.list2cmdline(arguments)
                                                  if compiler.lower().endswith(".exe")
                                                  else shlex.join(arguments))
                        if compiler.lower().endswith(".exe"):
                            self.raw[0]["command_platform"] = "windows"
                    self.save_db()
                    entry = self.entries()[0]
                    command = tus.check_arguments(entry, "msvc-approx")
                    self.assertEqual(command[0], compiler)
                    self.assertIn("-Wshadow-all" if "clang" in compiler.lower()
                                  else "-Wshadow", command)
                    self.assertIn("-Wnarrowing", command)
        self.assertEqual(self.commands, [])

    def test_quoted_windows_command_preserves_paths_and_embedded_quotes(self):
        for compiler in (r"C:\msys64\ucrt64\bin\g++.exe",
                         r"C:\Program Files\LLVM\bin\clang++.exe"):
            with self.subTest(compiler=compiler):
                arguments = [compiler, '-DVALUE=a"b', r'-DPATH=C:\some\path\\',
                             "-c", str(self.a)]
                self.raw = [{"file": str(self.a), "directory": str(self.build),
                             "command_platform": "windows",
                             "command": subprocess.list2cmdline(arguments)}]
                self.save_db()
                self.assertEqual(self.entries()[0]["arguments"], arguments)
        self.assertEqual(self.commands, [])

    def test_posix_exe_command_keeps_shell_quoted_source(self):
        for compiler in ("g++.exe", "clang++.exe"):
            arguments = [compiler, "-c", str(self.a)]
            self.raw = [{"file": str(self.a), "directory": str(self.build),
                         "command_platform": "posix", "command": shlex.join(arguments)}]
            self.save_db()
            self.assertEqual(self.entries()[0]["arguments"], arguments)

    def test_windows_warning_profiles_ignore_compiler_directory_names(self):
        for compiler, shadow, cxx in ((r"C:\clang++\gcc.exe", "-Wshadow", False),
                                      (r"C:\gcc\clang.exe", "-Wshadow-all", False),
                                      (r"C:\msys64\G++.EXE", "-Wshadow", True),
                                      (r"C:\LLVM\CLANG++-18.EXE", "-Wshadow-all", True)):
            with self.subTest(compiler=compiler):
                entry = {"file": self.src / "plain.c", "directory": self.build,
                         "arguments": [compiler, str(self.src / "plain.c")]}
                flags = tus.profile_flags(entry, "msvc-approx")
                self.assertEqual(flags[0], shadow)
                self.assertEqual("-Wnarrowing" in flags, cxx)
        self.assertEqual(self.commands, [])

    def test_windows_wrappers_and_driver_names_use_shared_normalization(self):
        for wrapper in ("ccache.exe", "sccache.exe", r"C:\Tools\CCACHE.EXE"):
            with self.subTest(wrapper=wrapper):
                self.assertEqual(tus.clean_arguments([wrapper, "G++.EXE", str(self.a)]),
                                 ["G++.EXE", str(self.a)])
        with patch.object(tus.os, "name", "nt"):
            self.assertEqual(tus.executable_name(r"C:\Tools\CLANG++-18"), "clang++-18")
            self.assertEqual(tus.executable_name("SCCACHE"), "sccache")

    def test_non_compiler_and_unsupported_windows_drivers_are_rejected(self):
        for compiler in ("not-a-compiler.exe", r"C:\msys64\ucrt64\bin\cmd.exe",
                         "g++.exe.exe", "clang-cl.exe", "CL.EXE"):
            with self.subTest(compiler=compiler):
                self.raw = [self.raw_entry(self.a)]
                self.raw[0]["arguments"][0] = compiler
                self.save_db()
                with self.assertRaisesRegex(tus.SelectionError, "unsupported compiler"):
                    self.entries()
        self.assertEqual(self.commands, [])

    def test_configured_codegen_options_preserve_exact_source_operand(self):
        flags = shlex.split(
            "-fPIC -fexceptions -ffast-math -ffp-contract=off -ffp-model=precise "
            "-flto=auto -flto=thin -fno-fast-math -fno-fat-lto-objects -fno-lto "
            "-fno-rtti -fno-stack-protector -fpch-instantiate-templates -fvisibility=hidden "
            "-mavx2 -mavx512dq -mavx512f -mbmi -mf16c -mfma -mfpmath=sse "
            "-mlzcnt -mpopcnt -msse3 -msse4.1 -msse4.2 -mssse3 -W")
        for compiler in ("g++", "clang++"):
            with self.subTest(compiler=compiler):
                self.raw = [self.raw_entry(self.a, [*flags, "-isystem", str(self.src),
                                                    "-MT", str(self.b)])]
                self.raw[0]["arguments"][0] = compiler
                self.save_db()
                entry = self.entries()[0]
                cleaned, operands = tus.parse_arguments(entry["arguments"])
                self.assertEqual(operands, [str(self.a)])
                self.assertEqual([flag for flag in cleaned if flag in flags],
                                 ["-ffp-contract=off", *flags])
                self.assertNotIn(str(self.b), cleaned)
                # A source-looking option value cannot repair a wrong operand.
                args = self.raw[0]["arguments"]
                args[args.index("-c") + 1] = str(self.b)
                args.extend(["-include", str(self.a)])
                self.save_db()
                with self.assertRaisesRegex(tus.SelectionError, "exactly one database source"):
                    self.entries()
        self.assertEqual(self.commands, [])

    def test_codegen_dangerous_neighbours_still_refused_without_writes(self):
        for flags in (["-fplugin=x.so"], ["-specs=x"], ["-B/x"], ["-B", "/x"],
                      ["-wrapper", "x"], ["@rsp"], ["-load", "x.so"],
                      ["-fprofile-use=data"], ["-flto=plugin.so"], ["-mfoo"],
                      ["-mno-foo"], ["-mbmi20"], ["-mmovbe-extra"],
                      ["-mbmi2=x.so"], ["-mno-bmi2=x.so"],
                      ["-mmovbe=x.so"], ["-mno-movbe=x.so"],
                      ["-Xclang", "-load", "-Xclang", "x.so"]):
            with self.subTest(flags=flags):
                self.raw = [self.raw_entry(self.a, flags)]
                self.save_db()
                before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
                with self.assertRaisesRegex(tus.SelectionError, "unsupported"):
                    self.entries()
                self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()})
        self.assertEqual(self.commands, [])

    def test_explicit_x86_disable_forms_are_preserved(self):
        flags = ["-mno-bmi", "-mno-avx512f", "-mno-f16c", "-mno-popcnt"]
        self.assertEqual(tus.clean_arguments(["g++", *flags, str(self.a)]),
                         ["g++", *flags, str(self.a)])

    def test_bmi2_and_movbe_enable_and_disable_forms_are_preserved(self):
        flags = ["-mbmi2", "-mmovbe", "-mno-bmi2", "-mno-movbe"]
        for compiler in ("g++", "clang++", "g++.exe", "clang++.exe"):
            with self.subTest(compiler=compiler):
                command = [compiler, *flags, str(self.a)]
                self.assertEqual(tus.clean_arguments(command), command)

    def test_cmake_startup_database_reaches_compile_and_tidy_plans(self):
        text = (ROOT / "cmake/runtime_isa.cmake").read_text(encoding="utf-8")
        # Read both bitness branches and the complete shared suffix from the
        # shipping producer, so adding another startup flag exercises replay.
        architectures = [value.split(";") for value in
                         re.findall(r'set\(_startup_arch "([^"]+)"\)', text)
                         if value.startswith("-")]
        suffixes = [value.split(";")[1:] for value in
                    re.findall(r'COMPILE_OPTIONS "(\$\{_startup_arch\};[^"]+)"', text)
                    if value.startswith("${_startup_arch};-")]
        self.assertEqual(len(architectures), 2)
        self.assertEqual(len(suffixes), 1)
        self.assertEqual({flags[0] for flags in architectures}, {"-march=x86-64", "-march=i686"})
        inherited = [*self.cmake_warning_flags(), "-flto=auto", "-mavx2", "-mbmi",
                     "-mfma", "-mfpmath=sse", "-fno-omit-frame-pointer"]
        for compiler in ("g++", "clang++", r"C:\msys64\ucrt64\bin\g++.exe",
                         r"C:\LLVM\bin\clang++.exe"):
            for architecture in architectures:
                flags = [*inherited, *architecture, *suffixes[0]]
                startup = self.raw_entry(self.a, flags)
                arguments = startup.pop("arguments")
                arguments[0] = compiler
                windows = "\\" in compiler
                startup["command_platform"] = "windows" if windows else "posix"
                startup["command"] = (subprocess.list2cmdline(arguments) if windows
                                      else shlex.join(arguments))
                self.raw = [startup, self.raw_entry(self.b)]
                self.save_db()
                for mode in ("compile", "tidy"):
                    for changed in (self.a, self.b):
                        with self.subTest(compiler=compiler, architecture=architecture,
                                          mode=mode, changed=changed.name):
                            self.commands.clear()
                            replayed = []

                            def execute(command, directory, check=True):
                                if "-p" in command:
                                    database = Path(command[command.index("-p") + 1]) / "compile_commands.json"
                                    replayed.append(json.loads(database.read_text(encoding="utf-8"))[0]["arguments"])
                                elif "-M" not in command:
                                    replayed.append(command)
                                return self.fake_execute(command, directory, check)

                            output, errors = io.StringIO(), io.StringIO()
                            with patch.object(tus, "changed_paths", return_value={changed}), \
                                    patch.object(tus.shutil, "which", return_value="clang-tidy-18"), \
                                    patch.object(tus, "execute", side_effect=execute), \
                                    redirect_stdout(output), redirect_stderr(errors):
                                code = tus.main([mode, "--root", str(self.root),
                                                 "--build-dir", str(self.build)])
                            self.assertEqual(code, 0, errors.getvalue())
                            report = json.loads(output.getvalue().splitlines()[0])
                            self.assertEqual(report["selected"], [str(changed.relative_to(self.root))])
                            self.assertEqual(report["scan_variants"], 2)
                            scans = [command for command, _ in self.commands if "-M" in command]
                            self.assertEqual(len(scans), 4)
                            startup_scans = [command for command in scans if str(self.a) in command]
                            self.assertEqual(len(startup_scans), 2)
                            for command in startup_scans:
                                self.assertEqual([flag for flag in command if flag in flags], flags)
                            self.assertEqual(len(replayed), 1)
                            self.assertIn(str(changed), replayed[0])
                            self.assertEqual([flag for flag in replayed[0] if flag in flags],
                                             flags if changed == self.a else [])

    def test_pilot_reflection_compile_database_without_optional_slangc(self):
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        declaration = cmake[cmake.index("find_program(LUMINUMBRA_SLANGC "):
                            cmake.index("# Backend parsing and injected startup run without a graphics library or display.")]
        registration = re.search(
            r"if\(LUMINUMBRA_PILOT_SHADER_TEST_AVAILABLE\).*?endif\(\)", cmake, re.S)
        self.assertIsNotNone(registration)
        expected_sources = ["rendering/pilot_shader_reflection_test.cpp",
                            "../src/luminumbra_client/rendering/ShaderReflection.cpp",
                            "../src/luminumbra_client/rendering/rhi/gl/ShaderReflection.cpp",
                            "../src/luminumbra_client/rendering/ShaderReflectionSpirv.cpp",
                            "../src/luminumbra_client/rendering/PassShaderLayouts.cpp"]
        commands = ("target_compile_definitions", "target_include_directories",
                    "target_link_libraries", "add_dependencies", "add_custom_command",
                    "add_custom_target")
        # Evaluate the shipping control flow, not a second implementation of its
        # optional-tool guard. Script-mode recorders replace target/generator APIs;
        # no configure, compiler, shader tool, network or native test is run.
        script = ["cmake_minimum_required(VERSION 3.20)",
                  'set(WIN32 "${FIXTURE_WINDOWS}")',
                  'set(APPLE "${FIXTURE_APPLE}")',
                  'set(OPENGL_LIBRARIES fixture-apple-opengl)',
                  'function(find_program name)',
                  '  set(${name} "${OPTIONAL_SLANGC}" PARENT_SCOPE)',
                  'endfunction()',
                  'function(find_package)', 'endfunction()',
                  'function(add_executable target)',
                  '  set(sources ${ARGN})',
                  '  list(FIND sources EXCLUDE_FROM_ALL excluded)',
                  '  if(excluded EQUAL -1)', '    set(excluded FALSE)',
                  '  else()', '    set(excluded TRUE)', '  endif()',
                  '  list(REMOVE_ITEM sources EXCLUDE_FROM_ALL)',
                  '  file(WRITE "${CMAKE_BINARY_DIR}/sources.txt" "${sources}")',
                  '  file(WRITE "${CMAKE_BINARY_DIR}/excluded.txt" "${excluded}")',
                  'endfunction()',
                  'function(set_target_properties target keyword property value)',
                  '  if(NOT property STREQUAL "EXCLUDE_FROM_ALL")',
                  '    message(FATAL_ERROR "unexpected target property: ${property}")',
                  '  endif()',
                  '  file(WRITE "${CMAKE_BINARY_DIR}/excluded.txt" "${value}")',
                  'endfunction()']
        for command in commands:
            script += [f'file(WRITE "${{CMAKE_BINARY_DIR}}/{command}.txt" "")',
                       f'function({command})',
                       f'  file(APPEND "${{CMAKE_BINARY_DIR}}/{command}.txt" "${{ARGV}}\n")',
                       'endfunction()']
        script += [declaration, registration[0],
                   'file(WRITE "${CMAKE_BINARY_DIR}/registered.txt" "${LUMINUMBRA_GTEST_TARGETS}")']
        test_dir = self.root / "test"
        test_dir.mkdir()
        pilot = test_dir / expected_sources[0]
        for platform, library in (("Windows", "opengl32"), ("Apple", "fixture-apple-opengl"),
                                  ("Linux", "OpenGL::GL")):
            for tool in ("", "LUMINUMBRA_SLANGC-NOTFOUND", "unavailable-slangc"):
                available = tool == "unavailable-slangc"
                with self.subTest(platform=platform, slangc=tool):
                    work = self.build / (platform + (tool or "empty"))
                    work.mkdir()
                    fixture = work / "contract.cmake"
                    fixture.write_text("\n".join(script) + "\n", encoding="utf-8")
                    result = subprocess.run(
                        ["cmake", f"-DFIXTURE_WINDOWS={'ON' if platform == 'Windows' else 'OFF'}",
                         f"-DFIXTURE_APPLE={'ON' if platform == 'Apple' else 'OFF'}",
                         f"-DOPTIONAL_SLANGC={tool}", "-P", str(fixture)],
                        cwd=work, capture_output=True, text=True, timeout=HANG_GUARD_SECONDS, encoding="utf-8")
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    sources_file = work / "sources.txt"
                    self.assertTrue(sources_file.is_file(), "optional tool removed the compile target")
                    self.assertEqual(sources_file.read_text(encoding="utf-8").split(";"), expected_sources)
                    self.assertEqual((work / "excluded.txt").read_text(encoding="utf-8"), "FALSE" if available else "TRUE")
                    self.assertEqual((work / "registered.txt").read_text(encoding="utf-8"),
                                     "pilot_shader_reflection_test" if available else "")
                    for command, count in (("add_custom_command", 2), ("add_custom_target", 1),
                                           ("add_dependencies", 1)):
                        self.assertEqual(len((work / f"{command}.txt").read_text(encoding="utf-8").splitlines()),
                                         count if available else 0)
                    definitions = (work / "target_compile_definitions.txt").read_text(encoding="utf-8").strip().split(";")[2:]
                    self.assertEqual(definitions, [f'LUMINUMBRA_SOURCE_ROOT="{work.as_posix()}"',
                                                  f'PILOT_SHADER_REFLECT_DIR="{work.as_posix()}/pilot_shaders"'])
                    self.assertEqual((work / "target_include_directories.txt").read_text(encoding="utf-8").strip(),
                                     'pilot_shader_reflection_test;PRIVATE;../src;../src/luminumbra_client')
                    links = (work / "target_link_libraries.txt").read_text(encoding="utf-8").splitlines()
                    self.assertEqual(links, ["pilot_shader_reflection_test;PRIVATE;gtest_main;glfw;glad;"
                                             "nlohmann_json::nlohmann_json",
                                             f"pilot_shader_reflection_test;PRIVATE;{library}"])
                    # Model database emission from the recorded target sources.
                    # Real generator output remains a native CI qualification.
                    self.raw = []
                    for source in sources_file.read_text(encoding="utf-8").split(";"):
                        path = (test_dir / source).resolve()
                        path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_text("// fixture\n", encoding="utf-8")
                        self.raw.append(self.raw_entry(path, ["-D" + value for value in definitions]))
                    self.save_db()
                    self.commands.clear()
                    self.assertEqual(self.run_ci(changed={pilot}, tracked=[pilot]), 0)
                    self.assertEqual(sum(command[0] == "ccache" for command, _ in self.commands), 1)
                    self.assertEqual(sum("-p" in command for command, _ in self.commands), 1)
                    self.assertEqual(sum("--files0-from" in command for command, _ in self.commands), 1)

    def test_clang_pch_replays_textual_header_without_binary_cache(self):
        header = self.build / "cmake_pch.hxx"
        header.write_text('#include "ordinary.hpp"\n', encoding="utf-8")
        binary = Path(str(header) + ".pch")
        # The recipe need not build dependency PCH binaries for local checks.
        self.assertFalse(binary.exists())
        for binary_args in (["-Xclang", "-include-pch", "-Xclang", str(binary)],
                            ["-include-pch", str(binary)]):
            for text_args in (["-Xclang", "-include", "-Xclang", str(header)],
                              ["-include", str(header)]):
                with self.subTest(binary_args=binary_args, text_args=text_args):
                    self.assert_pch_replays_text(binary_args, text_args, header, binary)

    def assert_pch_replays_text(self, binary_args, text_args, header, binary):
        self.commands.clear()
        self.raw = [self.raw_entry(self.a, [*binary_args, *text_args])]
        self.raw[0]["arguments"][0] = "clang++"
        self.save_db()
        selected, _ = self.select([self.header])
        self.assertEqual([entry["file"] for entry in selected], [self.a])
        tus.run_checks(self.arguments(), self.root, selected, self.build)
        databases = []

        def inspect_tidy(command, directory, check=True):
            database = Path(command[command.index("-p") + 1]) / "compile_commands.json"
            databases.append(json.loads(database.read_text(encoding="utf-8"))[0]["arguments"])
            return self.fake_execute(command, directory, check)

        with patch.object(tus.shutil, "which", return_value="clang-tidy"), \
                patch.object(tus, "execute", side_effect=inspect_tidy):
            tus.run_checks(self.arguments("tidy", also_ci_gate=True), self.root, selected, self.build)
        self.assertEqual(len(databases), 2)
        for command in [c for c, _ in self.commands[:3]] + databases:
            self.assertNotIn("-Xclang", command)
            self.assertNotIn(str(binary), command)
            self.assertIn(str(header), command)
        _, operands = tus.parse_arguments(selected[0]["arguments"])
        self.assertEqual(operands, [str(self.a)])

    def test_gcc_cmake_pch_text_header_is_bounded_and_preserved(self):
        header = self.build / "cmake_pch.hxx"
        header.write_text("// textual header\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, ["-include", str(header)])]
        self.save_db()
        command = tus.compile_command(self.entries()[0], self.build / "isolated.o")
        self.assertIn(str(header), command)
        outside = self.src / "cmake_pch.hxx"
        outside.write_text("// not in the build tree\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, ["-include", str(outside)])]
        self.save_db()
        with self.assertRaisesRegex(tus.SelectionError, "PCH reference escapes"):
            self.entries()
        self.assertEqual(self.commands, [])

    def test_pch_values_do_not_count_as_source_operands(self):
        for source in (None, self.b):
            with self.subTest(source=source):
                self.raw = [self.raw_entry(self.a)]
                self.raw[0]["arguments"] = ["clang++", "-Xclang", "-include", "-Xclang",
                                           str(self.a)] + ([str(source)] if source else [])
                # Locate this database alongside the source so the forced
                # include passes containment and reaches operand verification.
                (self.src / "compile_commands.json").write_text(json.dumps(self.raw), encoding="utf-8")
                with self.assertRaisesRegex(tus.SelectionError, "exactly one database source"):
                    tus.read_database(self.root, self.src)
        self.assertEqual(self.commands, [])

    def test_adjacent_binary_pch_files_and_directories_are_refused(self):
        for compiler in ("g++", "clang++"):
            for name in ("cmake_pch.h", "cmake_pch.hxx", "ordinary.hpp"):
                header = self.build / name
                header.write_text("// current textual header\n", encoding="utf-8")
                forms = [["-include", str(header)], ["-imacros", str(header)]]
                if compiler == "clang++":
                    forms += [["-Xclang", "-include", "-Xclang", str(header)],
                              ["-include-pch", str(header) + ".pch", "-include", str(header)]]
                for suffix in (".gch", ".pch"):
                    for directory in (False, True):
                        binary = Path(str(header) + suffix)
                        if directory:
                            binary.mkdir()
                            (binary / "cached").write_bytes(b"stale binary header")
                        else:
                            binary.write_bytes(b"stale binary header")
                        for flags in forms:
                            with self.subTest(compiler=compiler, header=name, suffix=suffix,
                                              directory=directory, flags=flags):
                                self.raw = [self.raw_entry(self.a, flags)]
                                self.raw[0]["arguments"][0] = compiler
                                self.save_db()
                                before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
                                with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                                    self.entries()
                                self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob("*")
                                                          if p.is_file()})
                        if directory:
                            (binary / "cached").unlink()
                            binary.rmdir()
                        else:
                            binary.unlink()
        self.assertEqual(self.commands, [])

    def test_ordinary_include_binary_cache_is_refused_in_every_search_root(self):
        self.a.write_text('#include "nested/current.hpp"\n', encoding="utf-8")
        search = self.build / "header search"
        for flags, directory in (([], self.src), (["-I", str(search)], search),
                                 (["-I" + str(search)], search),
                                 (["-iquote", str(search)], search),
                                 (["-isystem", str(search)], search),
                                 (["-idirafter", str(search)], search)):
            nested = directory / "nested"
            nested.mkdir(parents=True, exist_ok=True)
            (nested / "current.hpp").write_text("// edited header\n", encoding="utf-8")
            self.raw = [self.raw_entry(self.a, flags)]
            self.save_db()
            entry = self.entries()[0]
            for is_directory in (False, True):
                binary = nested / "current.hpp.gch"
                if is_directory:
                    binary.mkdir()
                else:
                    binary.write_bytes(b"stale binary header")
                actions = [self.entries, lambda: tus.dependencies(entry),
                           lambda: tus.run_checks(self.arguments(), self.root, [entry], self.build),
                           lambda: tus.run_checks(self.arguments("tidy"), self.root, [entry], self.build)]
                with patch.object(tus.shutil, "which", return_value="clang-tidy"):
                    for index, action in enumerate(actions):
                        with self.subTest(flags=flags, directory=is_directory, action=index):
                            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                                action()
                if is_directory:
                    binary.rmdir()
                else:
                    binary.unlink()
            self.assertEqual(tus.replay_arguments(entry), tus.clean_arguments(entry["arguments"]))
        self.assertEqual(self.commands, [])

    def test_unrelated_binary_cache_outside_search_roots_does_not_block_replay(self):
        (self.build / "unrelated.hpp.gch").write_bytes(b"unrelated cache")
        entry = self.entries()[0]
        self.assertEqual(tus.replay_arguments(entry), tus.clean_arguments(entry["arguments"]))

    def test_forced_system_and_relative_project_headers_use_compiler_search(self):
        search = self.root / "compiler headers"
        search.mkdir()
        system = search / "cstdint"
        system.write_text("// system header\n", encoding="utf-8")
        relative = self.build / "relative.hpp"
        relative.write_text("// working directory header\n", encoding="utf-8")
        cases = [("cstdint", [], system), (relative.name, [], relative)]
        for option in (["-I", str(self.src)], ["-I" + str(self.src)],
                       ["-isystem", str(self.src)], ["-iquote", str(self.src)],
                       ["-idirafter", str(self.src)]):
            cases.append((self.other.name, option, self.other))
        for compiler in ("g++", "clang++", "G++.EXE", "CLANG++.EXE"):
            for forced in ("-include", "-imacros"):
                for name, flags, header in cases:
                    with self.subTest(compiler=compiler, forced=forced, flags=flags, name=name):
                        self.raw = [self.raw_entry(self.a, [*flags, forced, name])]
                        self.raw[0]["arguments"][0] = compiler
                        self.save_db()
                        tus._compiler_header_roots.cache_clear()
                        result = subprocess.CompletedProcess([], 0, "",
                            '#include "..." search starts here:\r\n ' + str(self.src)
                            + '\r\n#include <...> search starts here:\r\n ' + str(search)
                            + '\r\nEnd of search list.\r\n')
                        with patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                                patch.object(tus._DEPS, "run_process", return_value=result) as probe:
                            entry = self.entries()[0]
                            self.assertEqual(tus.replay_arguments(entry), tus.clean_arguments(entry["arguments"]))
                            self.assertEqual(probe.call_count, 1)
                            binary = Path(str(header) + ".pch")
                            binary.write_bytes(b"stale cache")
                            try:
                                for action in (self.entries, lambda: tus.dependencies(entry),
                                               lambda: tus.compile_command(entry, self.build / "isolated.o"),
                                               lambda: tus.run_checks(self.arguments("tidy"), self.root,
                                                                      [entry], self.build)):
                                    with patch.object(tus.shutil, "which", return_value="clang-tidy"), \
                                            self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                                        action()
                            finally:
                                binary.unlink()
        self.assertEqual(self.commands, [])

    def test_forced_header_search_preserves_working_directory_and_driver_order(self):
        first, second = self.root / "z headers", self.root / "a headers"
        first.mkdir()
        second.mkdir()
        for root in (self.build, first, second):
            (root / "forced.hpp").write_text("// header\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, ["-include", "forced.hpp"])]
        self.save_db()
        result = subprocess.CompletedProcess([], 0, "", '#include "..." search starts here:\n '
            + str(first) + '\n#include <...> search starts here:\n ' + str(second)
            + '\nEnd of search list.\n')
        # A cache beside a shadowed header must not change forced-header lookup.
        (second / "forced.hpp.pch").write_bytes(b"shadowed cache")
        with patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                patch.object(tus._DEPS, "run_process", return_value=result) as probe:
            self.entries()
            probe.assert_not_called()
            (first / "forced.hpp.pch").write_bytes(b"shadowed cache")
            self.entries()
            (self.build / "forced.hpp").unlink()
            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                self.entries()
            (first / "forced.hpp.pch").unlink()
            self.entries()
            self.assertEqual(probe.call_count, 1)

    def test_missing_forced_headers_refuse_even_with_known_search_paths(self):
        (self.src / "missing.hpp").mkdir()
        for forced in ("-include", "-imacros"):
            for roots in ((), (self.src, self.build / "missing directory")):
                for name in ("missing.hpp", str(self.root / "missing.hpp")):
                    with self.subTest(forced=forced, roots=roots, name=name), \
                            patch.object(tus, "compiler_header_roots", return_value=roots):
                        self.raw = [self.raw_entry(self.a, [forced, name])]
                        self.save_db()
                        with self.assertRaisesRegex(tus.SelectionError, "cannot locate textual forced include"):
                            self.entries()
        self.assertEqual(self.commands, [])

    def test_forced_header_resolution_refuses_unknown_search_and_unreadable_paths(self):
        self.raw = [self.raw_entry(self.a, ["-include", "cstdint"])]
        self.save_db()
        results = [OSError("unavailable compiler"), subprocess.TimeoutExpired("compiler", 1800),
                   subprocess.CompletedProcess([], 0, "", ""),
                   subprocess.CompletedProcess([], 0, "", '#include <...> search starts here:\n '
                       + str(self.src) + '\n'),
                   subprocess.CompletedProcess([], 1, "", '#include <...> search starts here:\n '
                       + str(self.src) + '\nEnd of search list.\n')]
        for result in results:
            with self.subTest(result=result), \
                    patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                    patch.object(tus._DEPS, "run_process", side_effect=[result]), \
                    self.assertRaisesRegex(tus.SelectionError, "compiler header search paths"):
                self.entries()
        is_file = Path.is_file

        def readable(path):
            if same_path(path, self.src / "cstdint"):
                raise PermissionError("unreadable header")
            return is_file(path)

        with patch.object(tus, "compiler_header_roots", return_value=(self.src,)), \
                patch.object(Path, "is_file", autospec=True, side_effect=readable), \
                self.assertRaisesRegex(OSError, "unreadable header"):
            self.entries()
        self.assertEqual(self.commands, [])

    def test_environment_header_roots_are_checked_before_every_replay(self):
        search = self.root / "environment headers"
        nested = search / "nested"
        nested.mkdir(parents=True)
        (nested / "current.hpp").write_text("// edited header\n", encoding="utf-8")
        self.a.write_text("#include <nested/current.hpp>\n", encoding="utf-8")
        for variable in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH"):
            # Cover multiple components, relative paths and empty components
            # (which GCC interprets as the command's working directory).
            for value, root in ((os.pathsep.join(["missing", os.path.relpath(search, self.build)]), nested),
                                ("missing" + os.pathsep, self.build)):
                with self.subTest(variable=variable, value=value), patch.dict(os.environ, {variable: value}):
                    entry = self.entries()[0]
                    for is_directory in (False, True):
                        binary = root / "current.hpp.gch"
                        if is_directory:
                            binary.mkdir()
                        else:
                            binary.write_bytes(b"stale cache")
                        try:
                            actions = [self.entries, lambda: tus.dependencies(entry),
                                       lambda: tus.compile_command(entry, self.build / "isolated.o"),
                                       lambda: tus.run_checks(self.arguments("tidy"), self.root, [entry], self.build)]
                            with patch.object(tus.shutil, "which", return_value="clang-tidy"):
                                for action in actions:
                                    with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                                        action()
                        finally:
                            binary.rmdir() if is_directory else binary.unlink()
        self.assertEqual(self.commands, [])

    def test_compiler_default_and_system_header_roots_are_checked_at_replay(self):
        search = self.root / "compiler system headers"
        search.mkdir()
        header = search / "current.hpp"
        header.write_text("// edited header\n", encoding="utf-8")
        self.a.write_text("#include <current.hpp>\n", encoding="utf-8")
        for compiler in ("g++", "clang++"):
            self.raw = [self.raw_entry(self.a, ["--sysroot", "sdk", "--target=x86_64-linux-gnu",
                                               "-include", str(self.other)])]
            self.raw[0]["arguments"][0] = compiler
            self.save_db()
            entry = self.entries()[0]
            result = subprocess.CompletedProcess([], 0, "", '#include "..." search starts here:\r\n'
                '#include <...> search starts here:\r\n ' + str(search) + '\r\nEnd of search list.\r\n')
            with patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                    patch.object(tus._DEPS, "run_process", return_value=result) as probe:
                self.assertEqual(tus.replay_arguments(entry), tus.clean_arguments(entry["arguments"]))
                for is_directory in (False, True):
                    binary = Path(str(header) + ".gch")
                    if is_directory:
                        binary.mkdir()
                    else:
                        binary.write_bytes(b"stale cache")
                    try:
                        for action in (lambda: tus.dependencies(entry),
                                       lambda: tus.compile_command(entry, self.build / "isolated.o"),
                                       lambda: tus.run_checks(self.arguments("tidy"), self.root, [entry], self.build)):
                            with patch.object(tus.shutil, "which", return_value="clang-tidy"):
                                with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                                    action()
                    finally:
                        binary.rmdir() if is_directory else binary.unlink()
                self.assertEqual(probe.call_count, 1)
                for call in probe.call_args_list:
                    command = call.args[0]
                    self.assertEqual(command[0], compiler)
                    self.assertEqual(command[-5:], ["-E", "-v", "-x", "c++", "-"])
                    self.assertIn("--sysroot", command)
                    self.assertIn("sdk", command)
                    self.assertIn("--target=x86_64-linux-gnu", command)
                    self.assertNotIn(str(self.a), command)
                    self.assertNotIn(str(self.other), command)
                    self.assertNotIn("-include", command)
                    self.assertEqual(call.kwargs["env"]["LC_ALL"], "C")
                    self.assertEqual(call.kwargs["cwd"], self.build)
                    self.assertEqual(call.kwargs["stdin"], subprocess.DEVNULL)
        self.assertEqual(self.commands, [])

    def test_equivalent_variants_reuse_compiler_roots_and_pch_scans(self):
        search = self.root / "compiler headers"
        (search / "nested").mkdir(parents=True)
        self.raw = [self.raw_entry(self.a), self.raw_entry(self.b, ["-DENABLE_FEATURE"])]
        self.save_db()
        entries = self.entries()
        result = subprocess.CompletedProcess([], 0, "", '#include <...> search starts here:\n '
            + str(search) + '\nEnd of search list.\n')
        temporary_directory = tempfile.TemporaryDirectory

        @contextmanager
        def cleanup_with_walk(**kwargs):
            with temporary_directory(**kwargs) as name:
                yield name
                # Windows cleanup also walks directories. Its OS calls must
                # not be mistaken for another compiler header search.
                for _ in os.walk(name):
                    pass

        with patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                patch.object(tus._DEPS, "run_process", return_value=result) as probe, \
                patch.object(tus, "walk_header_directories", wraps=os.walk) as walk, \
                patch.object(tus.tempfile, "TemporaryDirectory", side_effect=cleanup_with_walk), \
                patch.object(os, "walk", wraps=os.walk) as cleanup_walk:
            tus.dependencies(entries[0])
            self.assertGreater(walk.call_count, 0)
            first_scans = walk.call_count
            tus.dependencies(entries[1])
            tus.compile_command(entries[1], self.build / "isolated.o")
            with patch.object(tus.shutil, "which", return_value="clang-tidy"):
                tus.run_checks(self.arguments("tidy"), self.root, entries, self.build)
            self.assertEqual(walk.call_count, first_scans)
            self.assertGreater(cleanup_walk.call_count, 0)
            self.assertEqual(probe.call_count, 1)
            # Reuse must not conceal caches added below an already scanned root.
            binary = search / "nested/current.hpp.gch"
            binary.mkdir()
            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                tus.dependencies(entries[1])
            self.assertGreater(walk.call_count, first_scans)
            refused_scans = walk.call_count
            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                tus.dependencies(entries[0])
            self.assertEqual(walk.call_count, refused_scans)
            binary.rmdir()
            tus.dependencies(entries[1])
            self.assertEqual(probe.call_count, 1)

    def test_compiler_search_probe_refuses_unavailable_or_unknown_defaults(self):
        entry = self.entries()[0]
        results = [OSError("compiler unavailable"),
                   subprocess.TimeoutExpired("compiler", 1800),
                   subprocess.CompletedProcess([], 1, "", "unsupported target"),
                   subprocess.CompletedProcess([], 0, "", "unrecognized search output"),
                   subprocess.CompletedProcess([], 0, "", '#include <...> search starts here:\n /headers\n')]
        for result in results:
            with self.subTest(result=result), \
                    patch.object(tus, "compiler_header_roots", side_effect=COMPILER_HEADER_ROOTS), \
                    patch.object(tus._DEPS, "run_process", side_effect=[result]):
                with self.assertRaisesRegex(tus.SelectionError, "compiler header search paths"):
                    tus.replay_arguments(entry)
        self.assertEqual(self.commands, [])

    def test_pch_cache_tracks_dangling_directory_symlink_targets(self):
        search = self.root / "header search"
        link = search / "linked headers"
        source = search / "unit.cpp"
        entry = {"arguments": ["g++", "-c", str(source)], "directory": self.build}
        stamp = tus.directory_stamp(self.src)
        target_stamp = None
        frames = [(str(search), [], [source.name, link.name])]

        def entries(path, names=None):
            for current, children, files in frames:
                if same_path(current, path):
                    return tuple((name, stat.S_IFLNK if name == link.name else
                                  stat.S_IFDIR if name in children else stat.S_IFREG, 1, 1)
                                 for name in sorted(children + files))
            self.fail(f"unexpected directory: {path}")

        # Model os.walk's dangling-link classification on every platform,
        # including Windows hosts without permission to create symlinks.
        with patch.object(tus, "directory_stamp", side_effect=lambda path:
                          target_stamp if same_path(path, link) else stamp), \
                patch.object(Path, "is_symlink", autospec=True,
                             side_effect=lambda path: same_path(path, link)), \
                patch.object(tus, "directory_entries", side_effect=entries), \
                patch.object(tus, "walk_header_directories", side_effect=lambda *args, **kwargs: iter(frames)) as walk:
            tus.replay_arguments(entry)
            tus.replay_arguments(entry)
            self.assertEqual(walk.call_count, 1)
            for is_directory in (False, True):
                with self.subTest(directory=is_directory):
                    # Only the target appears: the parent stamp and membership
                    # are unchanged, so the link's target must invalidate reuse.
                    target_stamp = stamp
                    binary = "current.hpp.gch"
                    frames = [(str(search), [link.name], [source.name]),
                              (str(link), [binary] if is_directory else [],
                               [] if is_directory else [binary])]
                    with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                        tus.replay_arguments(entry)
                    target_stamp = None
                    frames = [(str(search), [], [source.name, link.name])]
                    tus.replay_arguments(entry)
                    scans = walk.call_count
                    tus.replay_arguments(entry)
                    self.assertEqual(walk.call_count, scans)
        self.assertEqual(self.commands, [])

    def test_pch_cache_detects_changes_with_identical_directory_timestamps(self):
        search = self.root / "compiler headers"
        (search / "nested").mkdir(parents=True)
        entry = self.entries()[0]
        stamp = tus.directory_stamp
        snapshots = {}

        def same_tick(path):
            if path not in snapshots:
                snapshots[path] = stamp(path)
            return snapshots[path]

        with patch.object(tus, "compiler_header_roots", return_value={search}), \
                patch.object(tus, "directory_stamp", side_effect=same_tick), \
                patch.object(tus.time, "time_ns", return_value=search.stat().st_mtime_ns):
            tus.replay_arguments(entry)
            for is_directory in (False, True):
                with self.subTest(directory=is_directory):
                    binary = search / "nested/current.hpp.gch"
                    if is_directory:
                        binary.mkdir()
                    else:
                        binary.write_bytes(b"stale cache")
                    with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                        tus.replay_arguments(entry)
                    binary.rmdir() if is_directory else binary.unlink()
                    tus.replay_arguments(entry)
        self.assertEqual(self.commands, [])

    def test_pch_cache_detects_same_tick_insertion_on_delayed_replay(self):
        tick = 10_000_000_000
        entry = self.entries()[0]
        original_stamp = tus.directory_stamp
        for compiler in ("g++", "clang++"):
            for is_directory in (False, True):
                with self.subTest(compiler=compiler, directory=is_directory):
                    search = self.root / f"headers-{compiler}-{is_directory}"
                    (search / "nested").mkdir(parents=True)
                    snapshots = {}

                    def same_tick(path):
                        if path not in snapshots:
                            stamp = original_stamp(path)
                            snapshots[path] = (*stamp[:4], tick, tick) if stamp else None
                        return snapshots[path]

                    variant = {**entry, "arguments": [compiler, *entry["arguments"][1:]]}
                    with patch.object(tus, "compiler_header_roots", return_value={search}), \
                            patch.object(tus, "directory_stamp", side_effect=same_tick), \
                            patch.object(tus.time, "time_ns", return_value=tick + 500_000_000) as clock:
                        tus.replay_arguments(variant)
                        binary = search / "nested/current.hpp.gch"
                        binary.mkdir() if is_directory else binary.write_bytes(b"stale cache")
                        # The insertion shared the walk's timestamp tick, but
                        # no replay occurs until that tick has already closed.
                        clock.return_value = tick + 2_000_000_001
                        with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                            tus.replay_arguments(variant)
        self.assertEqual(self.commands, [])

    def test_pch_cache_promotes_only_after_membership_check_outside_tick(self):
        search = self.root / "header search"
        search.mkdir()
        tick = 10_000_000_000
        stamp = (*tus.directory_stamp(search)[:4], tick, tick)
        with patch.object(tus, "directory_stamp", return_value=stamp), \
                patch.object(tus.time, "time_ns", return_value=tick + 500_000_000) as clock, \
                patch.object(tus.os, "listdir", wraps=os.listdir) as membership, \
                patch.object(tus, "walk_header_directories", wraps=os.walk) as walk:
            tus.check_pch_search_roots("g++", {search})
            self.assertEqual(membership.call_count, 0)
            tus.check_pch_search_roots("g++", {search})
            self.assertEqual(membership.call_count, 1)
            clock.return_value = tick + 2_000_000_000
            tus.check_pch_search_roots("g++", {search})
            self.assertEqual(membership.call_count, 2)
            tus.check_pch_search_roots("g++", {search})
            self.assertEqual(membership.call_count, 2)
            self.assertEqual(walk.call_count, 1)

    def test_pch_cache_trusts_walk_taken_after_tick_closes(self):
        search = self.root / "header search"
        search.mkdir()
        tick = 10_000_000_000
        stamp = (*tus.directory_stamp(search)[:4], tick, tick)
        with patch.object(tus, "directory_stamp", return_value=stamp), \
                patch.object(tus.time, "time_ns", return_value=tick + 2_000_000_000), \
                patch.object(tus.os, "listdir", wraps=os.listdir) as membership, \
                patch.object(tus, "walk_header_directories", wraps=os.walk) as walk:
            tus.check_pch_search_roots("g++", {search})
            tus.check_pch_search_roots("g++", {search})
            self.assertEqual(membership.call_count, 0)
            self.assertEqual(walk.call_count, 1)

    def test_compiler_search_probe_uses_effective_language(self):
        result = subprocess.CompletedProcess([], 0, "", '#include <...> search starts here:\nEnd of search list.\n')
        for compiler in ("gcc", "g++", "clang", "clang++"):
            for suffix in (".c", ".cpp"):
                for language in (None, "c", "c++"):
                    source = self.src / ("unit" + suffix)
                    arguments = [compiler, *(["-x", language] if language else []), str(source)]
                    expected = language or ("c++" if "++" in compiler or suffix == ".cpp" else "c")
                    for trailing in ([], ["-x", "c"], ["-x", "c++"]):
                        # Exercise each probe independently; equivalent probes
                        # are intentionally memoized during normal replay.
                        tus._compiler_header_roots.cache_clear()
                        with self.subTest(arguments=arguments, trailing=trailing), \
                                patch.object(tus._DEPS, "run_process", return_value=result) as run:
                            self.assertEqual(COMPILER_HEADER_ROOTS(arguments + trailing, self.build), ())
                            self.assertEqual(run.call_args.args[0][-3:], ["-x", expected, "-"])

    def test_msvc_pch_replay_is_refused_before_execution(self):
        for compiler in ("cl", "cl.exe", "clang-cl", "g++", "clang++"):
            for flags in (["/Yu", "header.hpp"], ["/Yuheader.hpp"],
                          ["/Fp", "cached.pch"], ["/Fpcached.pch"],
                          ["/Yu", "header.hpp", "/Fp", "cached.pch"],
                          ["/Yuheader.hpp", "/Fpcached.pch"]):
                with self.subTest(compiler=compiler, flags=flags):
                    self.raw = [self.raw_entry(self.a, flags)]
                    self.raw[0]["arguments"][0] = compiler
                    self.save_db()
                    with self.assertRaisesRegex(tus.SelectionError, "unsupported"):
                        self.entries()
        self.assertEqual(self.commands, [])

    def test_binary_pch_created_after_database_read_is_refused_by_every_replay(self):
        header = self.build / "cmake_pch.hxx"
        header.write_text("// current textual header\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, ["-include", str(header)])]
        self.save_db()
        entry = self.entries()[0]
        actions = [lambda: tus.dependencies(entry),
                   lambda: tus.run_checks(self.arguments(), self.root, [entry], self.build),
                   lambda: tus.run_checks(self.arguments("tidy", also_ci_gate=True),
                                          self.root, [entry], self.build)]
        for suffix in (".gch", ".pch"):
            binary = Path(str(header) + suffix)
            binary.mkdir()
            with patch.object(tus.shutil, "which", return_value="clang-tidy"):
                for index, action in enumerate(actions):
                    with self.subTest(suffix=suffix, replay=index):
                        with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                            action()
            binary.rmdir()
        self.assertEqual(self.commands, [])
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_forced_include_search_cannot_bypass_binary_cache_check(self):
        header = self.src / "ordinary.hpp"
        Path(str(header) + ".gch").write_bytes(b"stale binary header")
        for option in ("-include", "-imacros"):
            with self.subTest(option=option), \
                    patch.object(tus, "compiler_header_roots", return_value=(self.src,)):
                self.raw = [self.raw_entry(self.a, [option, header.name])]
                self.save_db()
                with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                    self.entries()
        self.assertEqual(self.commands, [])

    def test_relative_textual_forced_include_is_checked_beside_command_directory(self):
        header = self.build / "ordinary.hpp"
        header.write_text("// current textual header\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, ["-include", header.name])]
        self.save_db()
        self.assertIn(header.name, self.entries()[0]["arguments"])
        Path(str(header) + ".gch").mkdir()
        with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
            self.entries()
        self.assertEqual(self.commands, [])

    def test_pch_refusals_are_bounded_and_leave_state_unchanged(self):
        header = self.build / "cmake_pch.hxx"
        header.write_text("// textual header\n", encoding="utf-8")
        cases = [
            ["-Xclang"], ["-Xclang", "-include"], ["-Xclang", "-include", "-Xclang"],
            ["-Xclang", "-include", "-Xclang", ""],
            ["-Xclang", "-include", "-Xclang", "@rsp"],
            ["-Xclang", "-include", "-Xclang", "0"],
            ["-Xclang", "-include", "-Xclang", str(self.other)],
            ["-Xclang", "-include", "-Xclang", str(self.build / "missing.hxx")],
            ["-include-pch"], ["-include-pch", str(header) + ".pch"],
            ["-include-pch", str(self.other) + ".pch"],
            ["-include-pch", str(header) + ".gch", "-Xclang", "-include", "-Xclang", str(header)],
            ["-include-pch", str(self.build / "different.pch"),
             "-Xclang", "-include", "-Xclang", str(header)],
        ]
        for flags in cases:
            with self.subTest(flags=flags):
                self.raw = [self.raw_entry(self.a, flags)]
                self.save_db()
                before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
                with self.assertRaises(tus.SelectionError):
                    self.entries()
                self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()})
        self.assertEqual(self.commands, [])

    def test_output_options_are_removed_or_rejected_before_any_execution(self):
        outside = str(self.root / "outside")
        rejected = [
            ["-serialize-diagnostics", outside], ["--serialize-diagnostics", outside],
            ["-serialize-diagnostics=" + outside], ["--serialize-diagnostics=" + outside],
            ["-foptimization-record-file=" + outside], ["-fsave-optimization-record"],
            ["-save-temps"], ["-save-temps=obj"], ["-ftime-trace"], ["-ftime-trace=" + outside],
            ["-fprofile-generate"], ["-fprofile-generate=" + outside],
            ["-fprofile-instr-generate"], ["-fprofile-instr-generate=" + outside],
            ["-instr-generate=" + outside], ["-fdump-tree-all"], ["-fdump-tree-all=" + outside],
            ["-unknown-future-output=" + outside], ["-Xclang", "-emit-pch"],
            ["-Wp,-MD," + outside], ["--output=" + outside], ["-fcoverage-notes-file=" + outside],
            ["-x", "c++-header"],
        ]
        for extra in rejected:
            with self.subTest(extra=extra):
                self.raw[0] = self.raw_entry(self.a, extra)
                self.save_db()
                with self.assertRaisesRegex(tus.SelectionError, "unsupported"):
                    self.entries()
        for extra in (["-o", outside], ["-o" + outside], ["-MF", outside], ["-MF" + outside],
                      ["-MD", "-MF", outside], ["-MMD", "-MF", outside],
                      ["-MJ", outside], ["-MT", outside], ["-MQ" + outside]):
            with self.subTest(extra=extra):
                cleaned = tus.clean_arguments(["g++", *extra, str(self.a)])
                self.assertEqual(cleaned, ["g++", str(self.a)])
        for flag in ("-o", "-MF", "-MT", "-MQ", "-MJ", "-I", "-include", "-x"):
            with self.subTest(truncated=flag):
                with self.assertRaisesRegex(tus.SelectionError, "missing value"):
                    tus.clean_arguments(["g++", flag])
        self.assertEqual(self.commands, [])
        self.assertFalse(Path(outside).exists())

    def test_option_values_never_count_as_database_source_operands(self):
        for compiler in ("g++", "clang++"):
            for option in sorted(option for option, policy in tus.VALUE_OPTIONS.items()
                                 if policy != "refuse" and option != "-x"):
                with self.subTest(compiler=compiler, option=option):
                    # The database source is only an option value; b is the
                    # actual positional source. This must fail before scanning.
                    self.raw = [self.raw_entry(self.a)]
                    self.raw[0]["arguments"] = [compiler, option, str(self.a), str(self.b)]
                    self.save_db()
                    before = (self.build / "compile_commands.json").read_bytes()
                    with self.assertRaisesRegex(tus.SelectionError, "exactly one database source"):
                        self.entries()
                    self.assertEqual((self.build / "compile_commands.json").read_bytes(), before)
        self.assertEqual(self.commands, [])

    def test_positional_source_after_include_and_language_values_is_accepted(self):
        for compiler in ("g++", "clang++"):
            for option in ("-imacros", "-include"):
                with self.subTest(compiler=compiler, option=option):
                    self.raw = [self.raw_entry(self.b)]
                    self.raw[0]["arguments"] = [compiler, option, str(self.a), "-x", "c++",
                                                os.path.relpath(self.b, self.build)]
                    self.save_db()
                    selected, _ = self.select([self.b])
                    self.assertEqual([entry["file"] for entry in selected], [self.b])
                    command = tus.compile_command(selected[0], self.build / "isolated.o")
                    self.assertEqual(command[1:5], [option, str(self.a), "-x", "c++"])
        self.assertEqual(len(self.commands), 8)
        self.assertTrue(all("-M" in command for command, _ in self.commands))

    def test_database_requires_one_source_and_refuses_ambiguous_value_options(self):
        for arguments in (
            ["g++", "-imacros", str(self.a)],
            ["g++", str(self.a), str(self.b)],
            ["g++", str(self.a), str(self.a)],
            ["g++", "-x", str(self.a), str(self.b)],
            ["g++", "-unknown-value-option", str(self.a), str(self.b)],
            *(["clang++", flag, str(self.a), str(self.b)] for flag in (
                "-include-pch", "-Xclang", "/Fo", "/Fi", "/FI", "/I")),
            *([compiler, "/Fo", str(self.a), "/Fi" + str(self.a), str(self.b)]
              for compiler in ("clang-cl", "cl", "cl.exe")),
        ):
            with self.subTest(arguments=arguments):
                self.raw = [self.raw_entry(self.a)]
                self.raw[0]["arguments"] = arguments
                self.save_db()
                with self.assertRaises(tus.SelectionError):
                    self.entries()
        for flag in sorted(tus.INPUT_VALUE_OPTIONS):
            with self.subTest(truncated=flag):
                with self.assertRaisesRegex(tus.SelectionError, "missing value"):
                    tus.clean_arguments(["g++", flag])
        self.assertEqual(self.commands, [])

    def test_literal_zero_option_value_is_preserved_without_becoming_a_source(self):
        command, operands = tus.parse_arguments(["g++", "-D", "0", str(self.a)])
        self.assertEqual(command, ["g++", "-D", "0", str(self.a)])
        self.assertEqual(operands, [str(self.a)])

    def test_cli_source_operand_refusal_prints_reason_without_writes(self):
        self.raw[0]["arguments"] = ["g++", "-imacros", str(self.a), str(self.b)]
        self.save_db()
        database = self.build / "compile_commands.json"
        before = database.read_bytes()
        stream = io.StringIO()
        with patch.object(tus, "changed_paths", return_value={self.a}), redirect_stderr(stream):
            self.assertEqual(tus.main(["compile", "--root", str(self.root),
                                       "--build-dir", str(self.build)]), 1)
        self.assertIn("exactly one database source", stream.getvalue())
        self.assertEqual(database.read_bytes(), before)
        self.assertEqual(self.commands, [])
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_compile_rewrites_outputs_preserves_configuration_and_never_links(self):
        entry = self.entries()[0]
        entry["arguments"] += ["-MMD", "-MTold", "-MQold", "-MJ", "old.json", "-oother.o"]
        output = self.build / "isolated object.o"
        command = tus.compile_command(entry, output, True)
        self.assertEqual(command[:2], ["ccache", "/usr/bin/g++"])
        self.assertEqual(command[-3:], ["-c", "-o", str(output)])
        for flag in ("-O3", "-DNDEBUG", "-ffp-contract=off"):
            self.assertIn(flag, command)
        for removed in ("original.o", "original.d", "old.json", "-oother.o", "-MMD"):
            self.assertNotIn(removed, command)
        self.assertNotIn("-Wconversion", command)

    def cmake_warning_flags(self):
        text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        policy = re.search(r"function\(luminumbra_configure_first_party_target\b(.*?)endfunction\(\)",
                           text, re.S)
        self.assertIsNotNone(policy)
        # Read every explicit GCC/Clang warning option, including all exceptions,
        # from the same helper CI configures with warnings-as-errors enabled.
        return re.findall(r"(?<!\S)-W[a-zA-Z0-9=-]+", policy[1])

    def cmake_policy_marker(self):
        text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        helper = re.search(r"function\(luminumbra_configure_first_party_target\b(.*?)endfunction\(\)",
                           text, re.S)[1]
        definitions = re.search(r"target_compile_definitions\(\$\{TARGET_NAME\} PRIVATE(.*?)\)",
                                helper, re.S)
        self.assertIsNotNone(definitions)
        self.assertIn("LUMINUMBRA_FIRST_PARTY_WARNING_POLICY=1", definitions[1].split())
        # The private marker applies to both compiler branches and every config.
        self.assertLess(definitions.end(), helper.index("if(MSVC)"))
        return "-DLUMINUMBRA_FIRST_PARTY_WARNING_POLICY=1"

    def warning_options(self, command):
        return [arg for arg in command if arg.startswith("-W") or arg in {"-w", "-pedantic", "-pedantic-errors"}]

    def test_client_exclusion_and_strict_target_match_cmake_warning_definitions(self):
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        routed = re.search(r"foreach\(FIRST_PARTY_TARGET IN ITEMS(.*?)\)\s*"
                           r"luminumbra_configure_first_party_target\(\$\{FIRST_PARTY_TARGET\}\)", cmake, re.S)
        self.assertIsNotNone(routed)
        targets = routed[1].split()
        self.assertIn("asset_processor", targets)
        for target in ("luminumbra_client", "luminumbra_client_engine", "luminumbra_client_qa"):
            self.assertNotIn(target, targets)
            self.assertIn(f"luminumbra_enable_coverage({target})", cmake)
            for script in ("CMakeLists.txt", "src/CMakeLists.txt"):
                self.assertNotRegex((ROOT / script).read_text(encoding="utf-8"),
                                    r"luminumbra_configure_first_party_target\(\s*" + target + r"\s*\)")
        strict_flags = self.cmake_warning_flags()
        self.assertIn("-Wall", strict_flags)
        self.assertIn("-Wextra", strict_flags)
        self.assertIn("-Werror", strict_flags)
        client = self.src / "luminumbra_client/audio/MiniaudioManager.cpp"
        client.parent.mkdir(parents=True)
        client.write_text("// client policy fixture\n", encoding="utf-8")
        strict = self.root / "tools/asset_processor.cpp"
        strict.parent.mkdir()
        strict.write_text("// strict policy fixture\n", encoding="utf-8")
        self.raw = [self.raw_entry(client), self.raw_entry(strict, strict_flags)]
        self.save_db()
        selected, _ = self.select([client, strict])
        tus.run_checks(self.arguments(), self.root, selected, self.build)
        self.assertEqual(len(self.check_commands()), 2)
        for command, _ in self.check_commands():
            self.assertEqual(self.warning_options(command), [] if str(client) in command else strict_flags)

    def test_warning_exceptions_match_all_explicit_ci_definitions(self):
        flags = self.cmake_warning_flags()
        definitions = "\n".join((ROOT / path).read_text(encoding="utf-8")
                                for path in ("CMakeLists.txt", ".github/workflows/ci.yml"))
        expected = set(re.findall(r"-Wno-error(?:=[a-zA-Z0-9-]+)?", definitions))
        # The GCC Debug ASan maybe-uninitialized demotion (a libstdc++ std::regex
        # false positive at -O1) never reaches the fast-gcc/fast-clang replay
        # databases, so it is pinned separately instead of joining the strict set.
        # It is scoped to the single strict translation unit that compiles
        # std::regex, never to the shared first-party helper.
        helper = re.search(r"function\(luminumbra_configure_first_party_target\b(.*?)endfunction\(\)",
                           (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"), re.S)[1]
        self.assertNotIn("maybe-uninitialized", re.sub(r"(?m)^\s*#.*$", "", helper))
        demotion = "$<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:GNU>>:-Wno-error=maybe-uninitialized>"
        tests_cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        scoped = re.search(
            r"if\(LUMINUMBRA_ENABLE_ASAN AND NOT MSVC\)\s*"
            r"set_source_files_properties\(rendering/diagnostic_bundle_test\.cpp PROPERTIES\s*"
            r"COMPILE_OPTIONS\s*\"([^\"]+)\"\)\s*endif\(\)", tests_cmake)
        self.assertIsNotNone(scoped)
        self.assertEqual(scoped[1], demotion)
        self.assertEqual(tests_cmake.count("-Wno-error=maybe-uninitialized"), 1)
        self.assertEqual({f for f in flags if f.startswith("-Wno-error")}, expected)
        # Preserve the exact nonfatal unused-parameter policy for the strict
        # target; a switch warning remains absent for the excluded client.
        self.a.write_text("void callback(int unused_named_parameter) {}\n", encoding="utf-8")
        self.raw = [self.raw_entry(self.a, flags)]
        self.save_db()
        command = tus.compile_command(self.entries()[0], self.build / "a.o")
        self.assertEqual(self.warning_options(command), flags)
        self.assertIn("-Wno-error=unused-parameter", command)
        self.assertNotIn("-Werror=unused-parameter", command)
        self.assertGreater(command.index("-Wno-error=unused-parameter"), command.index("-Werror"))

    def test_each_variant_preserves_every_warning_flag_and_override_order(self):
        flags = self.cmake_warning_flags() + [
            "-Wno-switch", "-Wswitch", "-Wno-error=switch", "-Werror=switch",
            "-Wshadow=global", "-Wconversion", "-Wsign-conversion", "-Wnarrowing",
            "-Wunused", "-Wmissing-field-initializers", "-Wno-error=deprecated-declarations",
            "-w", "-pedantic", "-pedantic-errors"]
        self.raw = [self.raw_entry(self.a), self.raw_entry(self.a, flags)]
        self.save_db()
        selected, _ = self.select([self.a])
        tus.run_checks(self.arguments(), self.root, selected, self.build)
        self.assertEqual([self.warning_options(c) for c, _ in self.compile_commands_by_variant()], [[], flags])

    def test_c_source_does_not_receive_cxx_narrowing_option(self):
        source = self.src / "plain.c"
        source.write_text("C source", encoding="utf-8")
        entry = {"file": source, "directory": self.build, "arguments": ["gcc", str(source)]}
        command = tus.compile_command(entry, self.build / "plain.o")
        self.assertFalse(any("narrowing" in flag for flag in command))

    def test_warning_profile_and_clean_prefix_options_parse(self):
        for profile in ("none", "msvc-approx"):
            options = ["--warning-profile", profile]
            if profile == "msvc-approx":
                options += ["--conversion-clean-prefix", "src"]
            with self.subTest(profile=profile), patch.object(tus, "changed_paths", return_value={self.a}):
                with redirect_stdout(io.StringIO()):
                    self.assertEqual(tus.main(["compile", "--root", str(self.root),
                                               "--build-dir", str(self.build), *options]), 0)

    def test_profile_mapping_is_complete_documented_and_stably_layered_per_variant(self):
        docs = (ROOT / "docs/ci/local-checks.md").read_text(encoding="utf-8")
        self.assertEqual([row["warning"] for row in tus.MSVC_APPROX],
                         ["C4456", "C4457", "C4458", "C4459", "C4244", "C4267"])
        for row in tus.MSVC_APPROX:
            self.assertIn(row["warning"], docs)
            self.assertTrue(row["rationale"])
            self.assertTrue(row["gcc"])
            self.assertTrue(row["clang"])
        self.raw = [self.raw_entry(self.a, self.cmake_warning_flags()),
                    self.raw_entry(self.a, ["-DFEATURE", "-Wno-error"])]
        self.save_db()
        selected, _ = self.select([self.a])
        def reverse_parallel(function, items, jobs):
            return [function(item) for item in reversed(items)][::-1]

        with patch.object(tus, "parallel", side_effect=reverse_parallel):
            tus.run_checks(self.arguments(warning_profile="msvc-approx"), self.root, selected, self.build)
        commands = self.compile_commands_by_variant()
        self.assertEqual([int(Path(command[-1]).stem) for command, _ in commands], [0, 1])
        for entry, (command, _) in zip(selected, commands):
            replay = tus.clean_arguments(entry["arguments"])
            self.assertEqual(command[:len(replay)], replay)
            self.assertEqual(command[len(replay):len(replay) + 4],
                             ["-Wshadow", "-Wconversion", "-Wnarrowing", "-Wsign-conversion"])
            self.assertEqual(command[-3], "-c")
        self.assertEqual(len(commands), 2)

    def test_profile_preserves_target_exceptions_and_existing_warning_families(self):
        for flags in ([], self.cmake_warning_flags(), ["-Wno-error"],
                      ["-Wno-shadow"], ["-Wno-error=shadow-local"], ["-Wshadow=local"],
                      ["-Wno-conversion"], ["-Wno-error=sign-conversion"],
                      ["-Wno-implicit-int-conversion"], ["-Wno-shorten-64-to-32"],
                      ["-Wno-error=c++11-narrowing"], ["-Wconversion"],
                      ["-Werror=conversion"], ["-w"], ["-Wno-everything"]):
            with self.subTest(flags=flags):
                entry = self.entries()[0]
                entry["arguments"] += flags
                replay = tus.clean_arguments(entry["arguments"])
                command = tus.compile_command(entry, self.build / "a.o", warning_profile="msvc-approx")
                self.assertEqual(command[:len(replay)], replay)
                additions = command[len(replay):-3]
                self.assertFalse(any(f == "-Werror" or f.startswith("-Werror=") for f in additions))
                for family in ("shadow", "conversion"):
                    if any(tus.warning_family(f) == family for f in flags):
                        self.assertFalse(any(tus.warning_family(f) == family for f in additions))
                if "-w" in flags or "-Wno-everything" in flags:
                    self.assertEqual(tus.profile_flags(entry, "msvc-approx"), [])

    def test_profile_language_and_compiler_mapping_including_explicit_overrides(self):
        for compiler in ("gcc", "g++", "clang", "clang++"):
            for extension in (".c", ".cpp"):
                for language in (None, "c", "c++"):
                    with self.subTest(compiler=compiler, extension=extension, language=language):
                        source = self.src / ("plain" + extension)
                        entry = {"file": source, "directory": self.build,
                                 "arguments": [compiler] + (["-x", language] if language else []) + [str(source)]}
                        flags = tus.profile_flags(entry, "msvc-approx")
                        cxx = language == "c++" if language else extension == ".cpp" or "++" in compiler
                        self.assertEqual("-Wnarrowing" in flags, cxx)
                        self.assertEqual(flags[0], "-Wshadow-all" if "clang" in compiler else "-Wshadow")
        # Language overrides affect only subsequent input files, and values of
        # other flags must not be mistaken for the translation-unit operand.
        entry = {"file": self.src / "plain.c", "directory": self.build,
                 "arguments": ["gcc", "-include", str(self.src / "plain.c"),
                               "-x", "c++", str(self.src / "plain.c"), "-x", "c"]}
        self.assertIn("-Wnarrowing", tus.profile_flags(entry, "msvc-approx"))
        entry["arguments"] = ["gcc", str(entry["file"]), "-x", "c++"]
        self.assertNotIn("-Wnarrowing", tus.profile_flags(entry, "msvc-approx"))

    def test_profile_identifies_generic_compiler_aliases_and_refuses_unknown_drivers(self):
        for driver in ("cc", "c++", "aarch64-linux-gnu-cc"):
            for version, expected in (("Apple clang version 18", "-Wshadow-all"),
                                      ("cc 14\nCopyright Free Software Foundation", "-Wshadow")):
                with self.subTest(driver=driver, version=version):
                    entry = self.entries()[0]
                    entry["arguments"][0] = driver
                    self.mock_execute.reset_mock()
                    self.mock_execute.side_effect = None
                    self.mock_execute.return_value = subprocess.CompletedProcess([], 0, version, "")
                    command = tus.check_arguments(entry, "msvc-approx")
                    self.assertIn(expected, command)
                    tus.check_arguments(entry, "msvc-approx")
                    self.mock_execute.assert_called_once_with([driver, "--version"], self.build)
        entry = self.entries()[0]
        entry["arguments"][0] = "cc"
        self.mock_execute.return_value = subprocess.CompletedProcess([], 0, "unknown driver", "")
        with self.assertRaisesRegex(tus.SelectionError, "cannot identify"):
            tus.check_arguments(entry, "msvc-approx")

    def diagnostic_result(self, option="conversion", message="value may change", line=1,
                          source=None, returncode=1, clang=False):
        flag = "-Werror,-W" if clang else "-Werror="
        text = f"{source or self.a}:{line}:3: error: {message} [{flag}{option}]\n"
        return subprocess.CompletedProcess([], returncode, "", text)

    def baseline_records(self, entry, result=None):
        records, errors, unknown = tus.profile_diagnostics(
            result or self.diagnostic_result(), entry, "msvc-approx", self.root, ())
        self.assertEqual(records, errors)
        self.assertFalse(unknown)
        return records

    def test_calibration_accepts_only_exact_baseline_profile_diagnostics(self):
        entry = self.entries()[0]
        entry["arguments"] += self.cmake_warning_flags()
        baseline = self.baseline_records(entry)
        args = self.arguments(warning_profile="msvc-approx", baseline_records=baseline)
        self.mock_execute.return_value = self.diagnostic_result()
        self.mock_execute.side_effect = None
        with redirect_stdout(io.StringIO()) as output:
            tus.run_checks(args, self.root, [entry], self.build)
        self.assertIn("Accepted 1 calibrated", output.getvalue())
        mutations = [self.diagnostic_result(message="a new conversion"),
                     self.diagnostic_result(option="shadow"), self.diagnostic_result(line=2),
                     self.diagnostic_result(option="unused-parameter"),
                     self.diagnostic_result(source=self.b),
                     self.diagnostic_result(returncode=2)]
        for result in mutations:
            with self.subTest(result=result):
                self.mock_execute.return_value = result
                with self.assertRaises(tus.SelectionError):
                    tus.run_checks(args, self.root, [entry], self.build)
        self.mock_execute.return_value = self.diagnostic_result()
        for mutation in ("source", "variant"):
            with self.subTest(mutation=mutation):
                if mutation == "source":
                    self.a.write_text("// edited offending line\n", encoding="utf-8")
                else:
                    self.a.write_text("// fixture\n", encoding="utf-8")
                    entry["arguments"].append("-DSECOND_VARIANT")
                with self.assertRaises(tus.SelectionError):
                    tus.run_checks(args, self.root, [entry], self.build)
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_calibration_never_hides_additional_or_unknown_compiler_errors(self):
        entry = self.entries()[0]
        baseline = self.baseline_records(entry)
        args = self.arguments(warning_profile="msvc-approx", baseline_records=baseline)
        for suffix in (self.diagnostic_result(message="new diagnostic").stderr,
                       "cc1plus: fatal error: missing input\n", "error: unsupported flag\n",
                       f"{self.a}:1:3: error: syntax error\n"):
            result = self.diagnostic_result()
            result.stderr += suffix
            self.mock_execute.side_effect = None
            self.mock_execute.return_value = result
            with self.subTest(suffix=suffix), self.assertRaises(tus.SelectionError):
                tus.run_checks(args, self.root, [entry], self.build)

    def test_calibration_rejects_partial_streams_and_checks_native_policy_on_replay(self):
        entry = self.entries()[0]
        baseline = self.baseline_records(entry)
        args = self.arguments(warning_profile="msvc-approx", baseline_records=baseline)
        self.mock_execute.side_effect = tus.SelectionError("native policy failed")
        with self.assertRaisesRegex(tus.SelectionError, "native policy failed"):
            tus.run_checks(args, self.root, [entry], self.build)
        self.assertEqual(self.mock_execute.call_count, 1)
        for options, partial in ((["-Wfatal-errors"], True),
                                 (["-Wfatal-errors", "-Wno-fatal-errors"], False),
                                 (["-Wno-fatal-errors", "-Wfatal-errors"], True)):
            variant = dict(entry, arguments=entry["arguments"] + options)
            with self.subTest(options=options):
                _, errors, unknown = tus.profile_diagnostics(
                    self.diagnostic_result(), variant, "msvc-approx", self.root, ())
                self.assertEqual(len(errors), 1)
                self.assertEqual(unknown, partial)
        result = self.diagnostic_result()
        result.stderr += "fatal error: too many errors emitted, stopping now [-ferror-limit=]\n"
        self.assertTrue(tus.profile_diagnostics(result, entry, "msvc-approx", self.root, ())[2])

    def test_diagnostic_location_boundaries_fail_closed(self):
        entry = self.entries()[0]
        for line in (0, 2):
            with self.subTest(line=line):
                records, errors, unknown = tus.profile_diagnostics(
                    self.diagnostic_result(line=line), entry, "msvc-approx", self.root, ())
                self.assertEqual((records, errors, unknown), ([], [], True))
        zero = self.root / "0"
        zero.mkdir()
        self.assertEqual(tus.clean_prefixes(self.root, [Path("0"), Path("0")]), (zero,))
        records, _, unknown = tus.profile_diagnostics(
            self.diagnostic_result(), entry, "msvc-approx", self.root, (zero,))
        self.assertEqual(len(records), 1)
        self.assertFalse(unknown)

    def test_calibration_handles_clang_diagnostics_and_keeps_native_categories_blocking(self):
        entry = self.entries()[0]
        entry["arguments"][0] = "clang++"
        result = self.diagnostic_result(option="shorten-64-to-32", clang=True)
        self.assertEqual(self.baseline_records(entry, result)[0]["option"], "shorten-64-to-32")
        entry["arguments"].append("-Wno-error=sign-conversion")
        records, errors, unknown = tus.profile_diagnostics(result, entry, "msvc-approx", self.root, ())
        self.assertEqual((records, errors, unknown), ([], [], True))

    def test_clean_prefix_overrides_baseline_for_tu_and_included_header(self):
        entry = self.entries()[0]
        baseline = self.baseline_records(entry)
        self.mock_execute.side_effect = None
        self.mock_execute.return_value = self.diagnostic_result()
        args = self.arguments(warning_profile="msvc-approx", baseline_records=baseline,
                              clean_prefixes=tus.clean_prefixes(self.root, [Path("src")]))
        with self.assertRaises(tus.SelectionError):
            tus.run_checks(args, self.root, [entry], self.build)
        header_result = self.diagnostic_result(source=self.generated)
        records, errors, unknown = tus.profile_diagnostics(
            header_result, entry, "msvc-approx", self.root, args.clean_prefixes)
        self.assertEqual((records, errors, unknown), ([], [], True))
        # The clean conversion scope does not silently suppress shadow checks.
        records, errors, unknown = tus.profile_diagnostics(
            self.diagnostic_result(option="shadow"), entry, "msvc-approx", self.root, args.clean_prefixes)
        self.assertEqual(len(errors), 1)
        self.assertFalse(unknown)

    def test_calibration_capture_requires_native_policy_to_pass_and_cleans_failures(self):
        entry = self.entries()[0]
        args = self.arguments(warning_profile="msvc-approx", write_warning_baseline=self.build / "baseline.json")
        self.mock_execute.side_effect = [subprocess.CompletedProcess([], 0, "", ""), self.diagnostic_result()]
        with redirect_stdout(io.StringIO()):
            records = tus.run_checks(args, self.root, [entry], self.build)
        self.assertEqual(records, self.baseline_records(entry))
        calls = self.mock_execute.call_args_list
        self.assertNotIn("-Wconversion", calls[0].args[0])
        self.assertIn("-Wconversion", calls[1].args[0])
        self.mock_execute.reset_mock()
        self.mock_execute.side_effect = tus.SelectionError("native policy failed")
        with self.assertRaisesRegex(tus.SelectionError, "native policy failed"):
            tus.run_checks(args, self.root, [entry], self.build)
        self.assertEqual(self.mock_execute.call_count, 1)
        self.assertFalse(args.write_warning_baseline.exists())
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_profile_baseline_runs_real_execute_contract_and_preserves_nonfatal_targets(self):
        entry = self.entries()[0]
        args = self.arguments(warning_profile="msvc-approx", baseline_records=self.baseline_records(entry))
        with patch.object(tus, "execute", side_effect=EXECUTE), patch.object(tus._DEPS, "run_process") as run:
            run.side_effect = [subprocess.CompletedProcess([], 0, "", ""), self.diagnostic_result()]
            with redirect_stdout(io.StringIO()):
                tus.run_checks(args, self.root, [entry], self.build)
            self.assertEqual(run.call_count, 2)
            run.reset_mock()
            run.side_effect = [subprocess.CompletedProcess([], 1, "", "native policy error")]
            with self.assertRaisesRegex(tus.SelectionError, "native policy error"):
                tus.run_checks(args, self.root, [entry], self.build)
            self.assertEqual(run.call_count, 1)
            # A target without -Werror keeps added warnings advisory.
            result = self.diagnostic_result(returncode=0)
            result.stderr = result.stderr.replace(": error:", ": warning:").replace("-Werror=", "-W")
            run.side_effect = [result]
            with redirect_stdout(io.StringIO()) as output:
                tus.run_checks(self.arguments(warning_profile="msvc-approx"), self.root, [entry], self.build)
            self.assertIn(": warning:", output.getvalue())
            self.assertNotIn("Accepted", output.getvalue())

    def diagnostic_driver(self):
        # A real child chooses its diagnostic language from its received locale.
        # Translate only argv at the runner seam; preserve all launch kwargs.
        driver = self.build / "diagnostic driver.py"
        observations = self.build / "driver observations.jsonl"
        driver.write_text(
            "import json, os, pathlib, sys\n"
            "command = json.loads(sys.argv[1])\n"
            "with open(sys.argv[2], 'a', encoding='utf-8') as stream:\n"
            "    stream.write(json.dumps(dict(os.environ)) + '\\n')\n"
            "english = all(os.environ.get(key) == 'C' for key in "
            "('LC_ALL', 'LANG', 'LANGUAGE'))\n"
            "if '--version' in command:\n"
            "    print('gcc (Free Software Foundation)')\n"
            "elif '-M' in command:\n"
            "    source = next(arg for arg in command if arg.endswith('.cpp'))\n"
            "    print('selected-tu: ' + source.replace(' ', '\\\\ '))\n"
            "elif '-E' in command:\n"
            "    print('#include <...> search starts here:\\n ' + sys.argv[3] + "
            "'\\nEnd of search list.', file=sys.stderr)\n"
            "elif '-DFAIL_NATIVE' in command:\n"
            "    print('native policy failure', file=sys.stderr)\n"
            "    sys.exit(7)\n"
            "elif '-Wconversion' in command:\n"
            "    fatal = '-Werror' in command\n"
            "    severity = ('error' if fatal else 'warning') if english else 'avertissement'\n"
            "    option = '-Werror=conversion' if fatal else '-Wconversion'\n"
            "    source = next(arg for arg in command if arg.endswith('.cpp'))\n"
            "    print(f'{source}:1:3: {severity}: value may change [{option}]', file=sys.stderr)\n"
            "    sys.exit(1 if fatal else 0)\n", encoding="utf-8")
        run_process = tus._DEPS.run_process

        def run(command, **kwargs):
            return run_process([sys.executable, "-I", "-B", str(driver), json.dumps(command),
                                str(observations), str(self.src)], **kwargs)

        return run, observations

    def test_hostile_locale_reaches_english_baseline_capture_and_replay_in_real_child(self):
        caller = dict(os.environ, LC_ALL="fr_FR.invalid", LANG="de_DE.invalid",
                      LANGUAGE="fr:de", DIAGNOSTIC_SENTINEL="unchanged", CPATH=str(self.src))
        original = dict(caller)
        run, observations = self.diagnostic_driver()
        with patch.dict(os.environ, caller, clear=True), \
                patch.object(tus, "execute", side_effect=EXECUTE), \
                patch.object(tus._DEPS, "run_process", side_effect=run):
            global_before = dict(os.environ)
            for fatal in (False, True):
                with self.subTest(fatal=fatal):
                    self.raw[0] = self.raw_entry(self.a, ("-Werror",) if fatal else ())
                    self.save_db()
                    entry = self.entries()[0]
                    destination = self.build / f"baseline-{fatal}.json"
                    args = self.arguments(warning_profile="msvc-approx", write_warning_baseline=destination)
                    with redirect_stdout(io.StringIO()):
                        records = tus.run_checks(args, self.root, [entry], self.build)
                    self.assertEqual(len(records), 1)
                    self.assertEqual(records[0]["message"], "value may change")
                    tus.publish_warning_baseline(self.root, destination, records)
                    baseline = tus.read_warning_baseline(destination)
                    args = self.arguments(warning_profile="msvc-approx", baseline_records=baseline)
                    with redirect_stdout(io.StringIO()):
                        self.assertEqual(tus.run_checks(args, self.root, [entry], self.build), records)
                    if fatal:
                        with self.assertRaisesRegex(tus.SelectionError, "value may change"):
                            tus.run_checks(self.arguments(warning_profile="msvc-approx"),
                                           self.root, [entry], self.build)
                    before = destination.read_bytes()
                    entry["arguments"].insert(1, "-DFAIL_NATIVE")
                    with self.assertRaisesRegex(tus.SelectionError, "native policy failure"):
                        tus.run_checks(args, self.root, [entry], self.build)
                    self.assertEqual(destination.read_bytes(), before)
                    self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])
            self.assertEqual(dict(os.environ), global_before)
        self.assertEqual(caller, original)
        received = [json.loads(line) for line in observations.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(len(received), 11)
        for environment in received:
            for key in ("PATH", "CPATH", "DIAGNOSTIC_SENTINEL"):
                self.assertEqual(environment[key], caller[key])
            for key in ("LC_ALL", "LANG", "LANGUAGE"):
                self.assertEqual(environment[key], "C")

    def test_sibling_tool_invocations_share_real_child_locale_and_preserve_environment(self):
        run, observations = self.diagnostic_driver()
        caller = dict(os.environ, LC_ALL="hostile", LANG="hostile", LANGUAGE="hostile",
                      DIAGNOSTIC_SENTINEL="retained", CPLUS_INCLUDE_PATH=str(self.src))
        with patch.dict(os.environ, caller, clear=True), \
                patch.object(tus, "execute", side_effect=EXECUTE), \
                patch.object(tus._DEPS, "run_process", side_effect=run):
            entry = self.entries()[0]
            self.assertEqual(tus.dependencies(entry), {self.a})
            entry["arguments"][0] = "c++"
            self.assertEqual(tus.profile_compiler(entry), "gcc")
            tus._compiler_header_roots.cache_clear()
            self.addCleanup(tus._compiler_header_roots.cache_clear)
            self.assertEqual(COMPILER_HEADER_ROOTS(entry["arguments"], self.build), (self.src,))
            with patch.object(tus.shutil, "which", return_value="clang-tidy-18"), \
                    redirect_stdout(io.StringIO()):
                tus.run_checks(self.arguments(command="tidy"), self.root, [entry], self.build)
            self.assertEqual(dict(os.environ), caller)
        received = [json.loads(line) for line in observations.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(len(received), 5)
        for environment in received:
            for key in ("PATH", "CPLUS_INCLUDE_PATH", "DIAGNOSTIC_SENTINEL"):
                self.assertEqual(environment[key], caller[key])
            for key in ("LC_ALL", "LANG", "LANGUAGE"):
                self.assertEqual(environment[key], "C")

    def test_locale_setup_preserves_launch_failure_timeout_and_cancellation(self):
        caller = dict(os.environ, LC_ALL="hostile", LANG="hostile", LANGUAGE="hostile")
        failures = (OSError("unreadable driver"), subprocess.TimeoutExpired("driver", 1),
                    tus._DEPS.concurrent.futures.CancelledError())
        with patch.dict(os.environ, caller, clear=True):
            for failure in failures:
                with self.subTest(failure=type(failure)), \
                        patch.object(tus._DEPS, "run_process", side_effect=failure), \
                        self.assertRaises(type(failure)) as raised:
                    EXECUTE(["driver"], self.build)
                self.assertIs(raised.exception, failure)
                self.assertEqual(dict(os.environ), caller)

    def test_baseline_publication_is_exclusive_and_removes_temporary_on_failure(self):
        destination = self.build / "baseline.json"
        records = self.baseline_records(self.entries()[0])
        tus.publish_warning_baseline(self.root, destination, records)
        self.assertEqual(tus.read_warning_baseline(destination), records)
        original = destination.read_bytes()
        with self.assertRaises(tus.SelectionError):
            tus.publish_warning_baseline(self.root, destination, [])
        self.assertEqual(destination.read_bytes(), original)
        with patch.object(tus.os, "link", side_effect=OSError("publication failed")):
            with self.assertRaisesRegex(OSError, "publication failed"):
                tus.publish_warning_baseline(self.root, self.build / "failed.json", records)
        self.assertFalse((self.build / "failed.json").exists())
        self.assertEqual(list(self.build.glob("warning-baseline-*")), [])
        original_temporary = tus.tempfile.NamedTemporaryFile
        def failed_write(*args, **kwargs):
            stream = original_temporary(*args, **kwargs)
            stream.write = lambda text: (_ for _ in ()).throw(OSError("write failed"))
            return stream
        with patch.object(tus.tempfile, "NamedTemporaryFile", side_effect=failed_write):
            with self.assertRaisesRegex(OSError, "write failed"):
                tus.publish_warning_baseline(self.root, self.build / "failed.json", records)
        self.assertEqual(list(self.build.glob("warning-baseline-*")), [])
        with self.assertRaises(tus.SelectionError):
            tus.publish_warning_baseline(self.root, self.root / "scratch/../outside.json", records)

    def test_invalid_calibration_inputs_fail_before_selection(self):
        invalid = [
            ["--warning-baseline", "missing.json"],
            ["--warning-profile", "msvc-approx", "--warning-baseline", "missing.json"],
            ["--warning-profile", "msvc-approx", "--conversion-clean-prefix", "../src"],
            ["--warning-profile", "msvc-approx", "--conversion-clean-prefix", str(self.src)],
            ["--warning-profile", "msvc-approx", "--conversion-clean-prefix", "missing"],
            ["--warning-profile", "msvc-approx", "--write-warning-baseline", "public.json"],
        ]
        for options in invalid:
            with self.subTest(options=options), patch.object(tus, "changed_paths") as changed:
                with redirect_stderr(io.StringIO()):
                    self.assertEqual(tus.main(["compile", "--root", str(self.root),
                                               "--build-dir", str(self.build), *options]), 1)
                changed.assert_not_called()
        for data in ({}, {"version": 2, "diagnostics": []}, {"version": 1, "diagnostics": [0]},
                     {"version": 1, "diagnostics": [{"option": "conversion"}]}):
            destination = self.build / "invalid.json"
            destination.write_text(json.dumps(data), encoding="utf-8")
            with self.subTest(data=data), self.assertRaises(tus.SelectionError):
                tus.read_warning_baseline(destination)
        with patch.object(tus, "changed_paths") as changed, redirect_stderr(io.StringIO()):
            self.assertEqual(tus.main(["tidy", "--build-dir", str(self.build),
                                       "--warning-profile", "msvc-approx"]), 1)
            changed.assert_not_called()

    def test_main_capture_replay_and_fingerprint_cover_resolved_baseline_content(self):
        destination = self.build / "baseline.json"
        entry = self.entries()[0]
        baseline = self.baseline_records(entry)
        argv = ["compile", "--root", str(self.root), "--build-dir", str(self.build),
                "--warning-profile", "msvc-approx"]
        with patch.object(tus, "changed_paths", return_value={self.a}), \
                patch.object(tus, "run_checks", return_value=baseline):
            with redirect_stdout(io.StringIO()):
                self.assertEqual(tus.main([*argv, "--write-warning-baseline", str(destination)]), 0)
            self.assertEqual(tus.read_warning_baseline(destination), baseline)
            fingerprints = []
            for records in (baseline, [dict(baseline[0], message="different baseline content")]):
                destination.write_text(json.dumps({"version": 1, "diagnostics": records}), encoding="utf-8")
                with redirect_stdout(io.StringIO()) as output:
                    self.assertEqual(tus.main([*argv, "--warning-baseline", str(destination)]), 0)
                fingerprints.append(json.loads(output.getvalue().splitlines()[0])["command_fingerprint"])
            with redirect_stdout(io.StringIO()) as output:
                self.assertEqual(tus.main([*argv, "--warning-baseline", str(destination),
                                           "--conversion-clean-prefix", "src"]), 0)
            fingerprints.append(json.loads(output.getvalue().splitlines()[0])["command_fingerprint"])
            self.assertEqual(len(set(fingerprints)), 3)
        failed = self.build / "failed-baseline.json"
        with patch.object(tus, "changed_paths", return_value={self.a}), \
                patch.object(tus, "run_checks", side_effect=tus.SelectionError("variant failed")):
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                self.assertEqual(tus.main([*argv, "--write-warning-baseline", str(failed)]), 1)
        self.assertFalse(failed.exists())

    def test_compile_variants_get_unique_scratch_outputs_and_cleanup(self):
        self.raw.append(self.raw_entry(self.a, ["-DFEATURE"]))
        self.save_db()
        selected, _ = self.select([self.a])
        tus.run_checks(self.arguments(), self.root, selected, self.build)
        outputs = [Path(command[-1]) for command, _ in self.check_commands()]
        self.assertEqual(len(set(outputs)), 2)
        self.assertTrue(all(p.is_relative_to(self.root / "scratch") for p in outputs))
        self.assertTrue(all(not p.parent.exists() for p in outputs))

    def test_compile_diagnostics_keep_database_order_when_workers_finish_out_of_order(self):
        self.raw.append(self.raw_entry(self.a, ["-DSECOND"]))
        self.save_db()
        selected, _ = self.select([self.a])
        def parallel(function, items, jobs):
            completed = {index: function((index, entry)) for index, entry in reversed(items)}
            return [completed[index] for index, _ in items]
        def execute(command, directory):
            text = "second\n" if "-DSECOND" in command else "first\n"
            return subprocess.CompletedProcess(command, 0, text, "")
        stream = io.StringIO()
        with patch.object(tus, "parallel", side_effect=parallel), patch.object(tus, "execute", side_effect=execute):
            with redirect_stdout(stream):
                tus.run_checks(self.arguments(), self.root, selected, self.build)
        self.assertEqual(stream.getvalue(), "first\nsecond\n")

    def test_tidy_runs_repository_config_and_ci_gate_for_each_variant(self):
        self.raw.append(self.raw_entry(self.a, ["-DFEATURE"]))
        self.save_db()
        selected, _ = self.select([self.a])
        databases = []
        def inspect(command, directory):
            database = Path(command[command.index("-p") + 1]) / "compile_commands.json"
            databases.append(json.loads(database.read_text(encoding="utf-8")))
            return subprocess.CompletedProcess(command, 0, "", "")
        self.mock_execute.side_effect = inspect
        with patch.object(tus.shutil, "which", side_effect=lambda name: "/bin/clang-tidy-18" if name == "clang-tidy-18" else None):
            tus.run_checks(self.arguments("tidy", also_ci_gate=True), self.root, selected, self.build)
        self.assertEqual(len(databases), 4)
        self.assertEqual(sum("-DFEATURE" in db[0]["arguments"] for db in databases), 2)
        self.assertTrue(all("original.d" not in db[0]["arguments"] for db in databases))

    def test_curated_gate_matches_checks_thresholds_and_included_headers(self):
        regular = tus.gate_config(ROOT)
        self.assertEqual(regular["WarningsAsErrors"], "*")
        self.assertIn("bugprone-unchecked-optional-access", regular["Checks"])
        self.assertIn("clang-analyzer-core*", regular["Checks"])
        self.assertEqual(regular["CheckOptions"][0]["value"], "250")
        self.assertIn("cppcoreguidelines-avoid-non-const-global-variables", regular["Checks"].split(","))
        self.assertRegex((ROOT / "src/lib/api.h").as_posix(), regular["HeaderFilterRegex"])
        self.assertNotRegex((ROOT / "build/vendor/include/api.h").as_posix(), regular["HeaderFilterRegex"])

    def test_curated_file_filter_uses_ci_definition(self):
        text = (ROOT / "scripts/tidy.sh").read_text(encoding="utf-8")
        body = re.search(r"is_first_party_tu\(\) \{(.*?)\n\}", text, re.S)[1]
        accepted = set(re.findall(r"(?:src|test|tools)/\*\.(?:cxx|cpp|cc|c)\b", body))
        self.assertEqual(accepted, {f"{p}/*{s}" for p in ("src", "test", "tools") for s in tus.SOURCE_SUFFIXES})
        for prefix in ("src", "test", "tools", "include", "vendor", "src/luminumbra_client/ui/gl3"):
            for suffix in (*sorted(tus.SOURCE_SUFFIXES), ".hpp", ".CPP"):
                with self.subTest(prefix=prefix, suffix=suffix):
                    self.assertEqual(tus.ci_gate_file(ROOT, ROOT / prefix / ("nested/file" + suffix)),
                                     prefix in {"src", "test", "tools"} and suffix in tus.SOURCE_SUFFIXES)
        script = self.root / "scripts/tidy.sh"
        script.write_text(text.replace("tools/*.c|", "include/*.cpp|tools/*.c|"), encoding="utf-8")
        self.assertTrue(tus.ci_gate_file(self.root, self.root / "include/file.cpp"))

    def test_tidy_include_tu_runs_repo_config_but_skips_ci_gate(self):
        source = self.root / "include/a.cpp"
        source.parent.mkdir()
        source.write_text("// source", encoding="utf-8")
        self.raw = [self.raw_entry(source)]
        self.save_db()
        selected, _ = self.select([source])
        with patch.object(tus.shutil, "which", return_value="clang-tidy"):
            tus.run_checks(self.arguments("tidy", also_ci_gate=True), self.root, selected, self.build)
        self.assertEqual(len(self.check_commands()), 1)
        self.assertTrue(any(arg.startswith("--config-file=") for arg in self.check_commands()[0][0]))

    def test_suites_are_registered_and_retain_native_routing(self):
        commands = tus._PATHS.python_test_commands(ROOT)
        registration = (ROOT / "tools/ci/local_check_contracts.cmake").read_text(encoding="utf-8")
        self.assertIn('include("${CMAKE_CURRENT_SOURCE_DIR}/ci/local_check_contracts.cmake")',
                      (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8"))
        for name in ("changed_tus", "offline_deps"):
            self.assertIn((f"tools/ci/test_{name}.py",), commands)
            self.assertTrue(tus._PATHS.covered_python(f"tools/ci/{name}.py"))
            self.assertTrue(tus._PATHS.needs_cpp(f"tools/ci/{name}.py"))
            self.assertIn(f'${{_local_check_source_dir}}/test_{name}.py', registration)

    def test_unrecognized_gate_configuration_fails_closed(self):
        (self.root / "scripts/tidy.sh").write_text("gate_checks=dynamic\n", encoding="utf-8")
        with self.assertRaisesRegex(tus.SelectionError, "curated"):
            tus.gate_config(self.root)

    def test_unrecognized_gate_filter_fails_before_tidy_execution(self):
        script = self.root / "scripts/tidy.sh"
        script.write_text(script.read_text(encoding="utf-8").replace("tools/*.c|", "$dynamic/*.cpp|tools/*.c|"), encoding="utf-8")
        selected, _ = self.select([self.a])
        selection_commands = list(self.commands)
        with patch.object(tus.shutil, "which", return_value="clang-tidy"):
            with self.assertRaisesRegex(tus.SelectionError, "curated tidy file pattern"):
                tus.run_checks(self.arguments("tidy", also_ci_gate=True), self.root, selected, self.build)
        self.assertEqual(self.commands, selection_commands)
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_check_failures_propagate_and_cleanup(self):
        selected, _ = self.select([self.a])
        self.mock_execute.side_effect = tus.SelectionError("compile failed")
        with self.assertRaisesRegex(tus.SelectionError, "compile failed"):
            tus.run_checks(self.arguments(), self.root, selected, self.build)
        self.assertEqual(list((self.root / "scratch").glob("local-checks-*")), [])

    def test_subprocess_failures_and_diagnostics_propagate(self):
        with patch.object(tus._DEPS, "run_process", return_value=subprocess.CompletedProcess([], 2, "out", "diagnostic")):
            with self.assertRaisesRegex(tus.SelectionError, "command failed.*"):
                EXECUTE(["g++", "-c", str(self.a)], self.build)

    def test_git_selection_includes_merge_base_staged_unstaged_and_untracked(self):
        outputs = [b"a" * 40 + b"\n", b"src/committed.cpp\0", b"src/unstaged.hpp\0",
                   b"src/staged.cpp\0", "src/new name \u00fc file.hpp\0".encode()]
        with patch.object(tus.subprocess, "check_output", side_effect=outputs) as git:
            paths = tus.changed_paths(self.root, "local-base")
        self.assertEqual(paths, {self.root / name for name in (
            "src/committed.cpp", "src/unstaged.hpp", "src/staged.cpp", "src/new name \u00fc file.hpp")})
        commands = [call.args[0] for call in git.call_args_list]
        self.assertEqual(commands[0], ["git", "merge-base", "--", "local-base", "HEAD"])
        self.assertTrue(any("--cached" in c for c in commands))
        self.assertTrue(any("--others" in c for c in commands))
        self.assertFalse(any("fetch" in c for c in commands))

    def test_git_nul_records_preserve_filename_line_separators(self):
        # Exercise Git's byte protocol without asking the host filesystem to
        # accept names that Windows forbids. Real path validation is covered
        # by the selection and escape tests.
        names = [f"src/new{separator}file.hpp" for separator in ("\n", "\r", "\v", "\x1c", "\u2028")]
        payload = b"\0".join(os.fsencode(name) for name in names) + b"\0"
        with patch.object(tus.subprocess, "check_output", side_effect=[b"a" * 40, payload]), \
                patch.object(tus, "checked_resolve", side_effect=lambda path: path) as resolve:
            paths = tus.changed_paths(self.root, "base", False, False)
        expected = [self.root / name for name in names]
        self.assertEqual(paths, set(expected))
        self.assertEqual([call.args[0] for call in resolve.call_args_list], expected)

    def test_missing_local_merge_base_fails(self):
        with patch.object(tus.subprocess, "check_output", side_effect=subprocess.CalledProcessError(1, "git")):
            with self.assertRaises(subprocess.CalledProcessError):
                tus.changed_paths(self.root, "missing")

    def test_no_worktree_mode_uses_only_committed_diff(self):
        with patch.object(tus.subprocess, "check_output", side_effect=[b"a" * 40, b"src/a.cpp\0"]) as git:
            tus.changed_paths(self.root, "base", False, False)
        self.assertEqual(git.call_count, 2)

    def test_changed_path_escape_fails(self):
        with patch.object(tus.subprocess, "check_output", side_effect=[b"a" * 40, b"../escape.hpp\0"]):
            with self.assertRaisesRegex(tus.SelectionError, "escapes"):
                tus.changed_paths(self.root, "base")

    @unittest.skipIf(os.name == "nt", "POSIX directory symlinks")
    def test_scratch_symlink_escape_fails(self):
        escaped = self.root / "alias-root"
        escaped.mkdir()
        (escaped / "scratch").symlink_to(self.build, target_is_directory=True)
        with self.assertRaisesRegex(tus.SelectionError, "scratch escapes"):
            tus.run_checks(self.arguments(), escaped, [], self.build)
        # PCH containment must likewise inspect resolved paths, including an
        # intermediate symlink that stays in the checkout but leaves the build.
        alias = self.build / "pch alias"
        alias.symlink_to(self.src, target_is_directory=True)
        for flags in (["-Xclang", "-include", "-Xclang", str(alias / self.other.name)],
                      ["-include-pch", str(alias / "header.pch")]):
            with self.subTest(flags=flags):
                self.raw = [self.raw_entry(self.a, flags)]
                self.save_db()
                before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
                with self.assertRaisesRegex(tus.SelectionError, "PCH reference escapes"):
                    self.entries()
                self.assertEqual(before, {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()})
        self.assertEqual(self.commands, [])

    def test_main_failure_exit_and_command_fingerprint(self):
        with patch.object(tus, "changed_paths", return_value={self.a}), patch.object(tus, "run_checks"):
            reports = []
            for flags in ([], self.cmake_warning_flags(), ["-Wno-error=switch"]):
                self.raw = [self.raw_entry(self.a, flags)]
                self.save_db()
                stream = io.StringIO()
                with redirect_stdout(stream):
                    code = tus.main(["compile", "--root", str(self.root), "--build-dir", str(self.build)])
                self.assertEqual(code, 0)
                report = json.loads(stream.getvalue().splitlines()[0])
                self.assertEqual(report["warning_source"], "compile_commands.json")
                reports.append(report)
            self.assertEqual(len({r["command_fingerprint"] for r in reports}), 3)
        with patch.object(tus, "changed_paths", side_effect=tus.SelectionError("incomplete")):
            self.assertEqual(tus.main(["compile", "--build-dir", str(self.build)]), 1)

    def test_ninja_regeneration_refuses_compile_and_tidy_before_selection(self):
        (self.build / "build.ninja").touch()
        stale = subprocess.CompletedProcess([], 0, "[0/1] Re-running CMake...\n", "")
        for command in ("compile", "tidy"):
            with self.subTest(command=command), patch.object(tus, "changed_paths", return_value={self.a}), \
                    patch.object(tus, "run_bounded", return_value=stale) as query, \
                    redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()) as err:
                code = tus.main([command, "--root", str(self.root), "--build-dir", str(self.build)])
                self.assertEqual(code, 2, err.getvalue())
                self.assertEqual(self.commands, [])
                self.assertEqual(out.getvalue(), "")
                self.assertEqual(len(err.getvalue().splitlines()), 1)
                self.assertIn("stale", err.getvalue())
                self.assertIn(shlex.join(["cmake", "-S", str(self.root), "-B", str(self.build)]), err.getvalue())
                self.assertEqual(query.call_args.args[:2], (["ninja", "-n", "build.ninja"], self.build))

    def test_unavailable_or_ambiguous_ninja_query_uses_tracked_cmake_mtimes(self):
        manifest = self.build / "build.ninja"
        manifest.touch()
        module = self.src / "source list.cmake"
        module.touch()
        os.utime(self.root / "CMakeLists.txt", (100, 100))
        os.utime(module, (200, 200))
        tracked = b"CMakeLists.txt\0src/source list.cmake\0"
        glob = subprocess.CompletedProcess([], 0, "[0/2] Re-checking globbed directories...\n"
                                                  "[1/2] Re-running CMake...\n", "")
        args = ["compile", "--root", str(self.root), "--build-dir", str(self.build)]
        for result in (FileNotFoundError(), subprocess.CompletedProcess([], 1, "", "error"), glob):
            with self.subTest(result=result), patch.object(tus, "run_bounded", side_effect=[result] * 2), \
                    patch.object(tus.subprocess, "check_output", return_value=tracked) as git, \
                    patch.object(tus, "changed_paths", return_value=set()), redirect_stdout(io.StringIO()):
                os.utime(manifest, (100, 100))
                with redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(tus.main(args), 2)
                    self.assertIn("stale", err.getvalue())
                git.assert_called_once_with(
                    ["git", "ls-files", "-z", "--", "CMakeLists.txt", "*/CMakeLists.txt", "*.cmake"], cwd=self.root)
                os.utime(manifest, (200, 200))
                with redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(tus.main(args), 0, err.getvalue())
                    self.assertEqual(err.getvalue(), "")

    def test_ci_stale_clang_database_stops_before_either_scan(self):
        clang = self.budget_databases()
        for build in (self.build, clang):
            (build / "build.ninja").touch()
        fresh = subprocess.CompletedProcess([], 0, "ninja: no work to do.\n", "")
        stale = subprocess.CompletedProcess([], 0, "[0/1] Re-running CMake...\n", "")
        with patch.object(tus, "run_bounded", side_effect=[fresh, stale]):
            self.assertEqual(self.run_ci(clang_build_dir=clang), 2, self.ci_log)
        self.assertEqual(self.commands, [])
        self.assertIn(str(clang), self.ci_log)
        self.assertEqual(self.ci_evidence()["status"], "failed")
        self.assertIn("stale", self.ci_evidence()["error"])
        with patch.object(tus, "run_bounded", return_value=fresh):
            self.assertEqual(self.run_ci(clang_build_dir=clang), 0, self.ci_log)
        self.assertEqual(self.ci_evidence()["status"], "passed")
        self.assertNotIn("ninja:", self.ci_log)

    def ci_args(self, **updates):
        values = dict(jobs=2, build_dir=self.build, clang_build_dir=self.build,
                      base_ref="base", full_selection=False, summary_file=self.root / "summary.md",
                      evidence_file=self.root / "evidence.json")
        values.update(updates)
        return argparse.Namespace(**values)

    def run_ci(self, changed=None, missing_tools=(), tracked=None, **updates):
        helper = self.root / "tools/ci/check_tidy_suppressions.py"
        helper.parent.mkdir(parents=True, exist_ok=True)
        helper.touch()
        failure = changed if isinstance(changed, Exception) else None
        paths = set([self.a] if changed is None else changed) if failure is None else set()
        with patch.object(tus, "changed_paths", return_value=paths, side_effect=failure), \
                patch.object(tus.subprocess, "check_output", return_value=b"".join(
                    os.fsencode(p.relative_to(self.root)) + b"\0" for p in (tracked or [self.a]))), \
                patch.object(tus.shutil, "which", side_effect=lambda name: None if name in missing_tools else "/bin/" + name), \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()) as log:
            code = tus.ci_checks(self.ci_args(**updates), self.root)
        self.ci_log = log.getvalue()
        return code

    def test_ci_tidy_retains_local_replay_and_configuration_admission(self):
        work = self.root / "tidy work"
        work.mkdir()
        entry = self.entries()[0]
        for point in ("configuration", "replay"):
            self.commands.clear()
            failure = tus.SelectionError("reparse point refused")
            with self.subTest(point=point), \
                    patch.object(tus.shutil, "which", return_value="clang-tidy-18"), \
                    patch.object(tus, "checked_resolve", side_effect=failure if point == "configuration" else None,
                                 wraps=tus.checked_resolve), \
                    patch.object(tus, "replay_arguments", side_effect=failure) as replay:
                with self.assertRaisesRegex(tus.SelectionError, "reparse point"):
                    tus.ci_tidy(self.root, [entry], work, 2)
                self.assertEqual(replay.call_count, 0 if point == "configuration" else 1)
                self.assertEqual(self.commands, [])
                self.assertEqual(list(work.iterdir()), [])

    def test_ci_rejects_reparse_roots_and_builds_before_resolution(self):
        real_lstat = os.lstat
        entries = self.entries()
        for target in (self.root, self.build):
            def metadata(path, *args, **kwargs):
                info = real_lstat(path, *args, **kwargs)
                fields = {name: getattr(info, name) for name in dir(info) if name.startswith("st_")}
                fields["st_file_attributes"] = 0x400 if same_path(path, target) else 0
                return SimpleNamespace(**fields)

            with self.subTest(target=target), \
                    patch.object(tus._DEPS._PATH_SAFETY, "WINDOWS", True), \
                    patch.object(os, "lstat", side_effect=metadata):
                if target == self.root:
                    for command in ("route", "ci"):
                        with patch.object(tus, "ci_route") as route, \
                                patch.object(tus, "ci_checks") as checks, redirect_stderr(io.StringIO()):
                            self.assertEqual(tus.main([command, "--root", str(self.root)]), 1)
                        route.assert_not_called()
                        checks.assert_not_called()
                else:
                    for label in ("build_dir", "clang_build_dir"):
                        # Stub dependency selection so admission can reach
                        # the second context without launching any tool.
                        safe = self.root / "safe build"
                        safe.mkdir(exist_ok=True)
                        (safe / "compile_commands.json").write_text("[]", encoding="utf-8")
                        with patch.object(tus, "select", return_value=([], {})), \
                                patch.object(tus, "read_database", return_value=entries) as read:
                            options = {"build_dir": safe, "clang_build_dir": safe, label: self.build}
                            self.assertEqual(self.run_ci(**options), 1)
                        self.assertEqual(read.call_count, 0 if label == "build_dir" else 1)
                        self.assertIn("reparse point", (self.root / "summary.md").read_text(encoding="utf-8"))
                self.assertEqual(self.commands, [])

    def test_ci_route_only_proven_docs_python_skip_and_uncertainty_validates(self):
        output = self.root / "route.txt"
        args = self.ci_args(output=output)
        cases = [({self.root / "docs/guide.md", self.root / "tools/audio/bank_validate.py"}, False),
                 ({self.a}, True), ({self.root / "unreviewed.py"}, True),
                 ({self.root / "tools/ci/changed_tus.py"}, True), (set(), True)]
        for paths, native in cases:
            output.write_text("", encoding="utf-8")
            with patch.object(tus, "changed_paths", return_value=paths), redirect_stdout(io.StringIO()):
                self.assertEqual(tus.ci_route(args, self.root), 0)
            self.assertIn(f"native={str(native).lower()}", output.read_text(encoding="utf-8"))
        with patch.object(tus, "changed_paths", side_effect=tus.SelectionError("history unavailable")), \
                redirect_stdout(io.StringIO()):
            self.assertEqual(tus.ci_route(args, self.root), 0)
        self.assertTrue(output.read_text(encoding="utf-8").endswith("native=true\nfull=true\n"))
        self.assertIn("uncertain diff", args.summary_file.read_text(encoding="utf-8"))
        self.assertIn("No native work", args.summary_file.read_text(encoding="utf-8"))
        self.assertEqual(self.commands, [])

    def test_ci_non_policy_commands_replay_normal_flags_for_both_drivers(self):
        for driver in ("g++", "clang++"):
            for flags in ([], ["-Werror"], self.cmake_warning_flags(),
                          ["-w"], ["-Wno-everything"], ["-Wno-error=conversion"]):
                with self.subTest(driver=driver, flags=flags):
                    entry = self.entries()[0]
                    entry["arguments"][0] = driver
                    entry["arguments"] += flags
                    before = list(entry["arguments"])
                    command = tus.compile_command(entry, self.build / "ci.o", True,
                                                  "msvc-approx", True)
                    self.assertEqual(command, ["ccache", *tus.clean_arguments(before),
                                               "-c", "-o", str(self.build / "ci.o")])
                    self.assertEqual(entry["arguments"], before)
                    self.assertEqual(self.commands, [])

    def test_ci_policy_marker_uses_definitions_and_refuses_unknown_metadata(self):
        marker = self.cmake_policy_marker()[2:]
        for flags in (["-D" + marker], ["-D", marker]):
            with self.subTest(flags=flags):
                entry = dict(self.entries()[0])
                entry["arguments"] = [*entry["arguments"], *flags]
                self.assertTrue(tus.first_party_warning_policy(entry))
                command = tus.compile_command(entry, self.build / "ci.o", fatal_profile=True)
                self.assertIn("-Werror=conversion", command)
        for flags in (["-DOTHER=" + marker], ["-I", marker],
                      ["-DLUMINUMBRA_FIRST_PARTY_WARNING_POLICY_EXTRA=1"]):
            with self.subTest(flags=flags):
                entry = self.entries()[0]
                entry["arguments"] += flags
                self.assertFalse(tus.first_party_warning_policy(entry))
        name = marker.split("=", 1)[0]
        for definition in (name, name + "=", name + "=0", name + "=2", name + "=1=2"):
            for flags in (["-D" + definition], ["-D", definition]):
                with self.subTest(flags=flags):
                    entry = self.entries()[0]
                    entry["arguments"] += ["-D" + marker, *flags]
                    before = list(entry["arguments"])
                    with self.assertRaisesRegex(tus.SelectionError, "unsupported first-party warning policy"):
                        tus.compile_command(entry, self.build / "ci.o", fatal_profile=True)
                    self.assertEqual(entry["arguments"], before)
        for flags in (["-U" + name], ["-U", name], ["-D"], ["-I", "-D" + marker]):
            with self.subTest(flags=flags):
                entry = self.entries()[0]
                entry["arguments"] += flags
                with self.assertRaises(tus.SelectionError):
                    tus.compile_command(entry, self.build / "ci.o", fatal_profile=True)
        self.assertEqual(self.commands, [])

    def test_ci_mixed_policy_variants_of_same_source_are_both_replayed(self):
        self.raw = [self.raw_entry(self.a),
                    self.raw_entry(self.a, [self.cmake_policy_marker(), *self.cmake_warning_flags()])]
        self.save_db()
        self.assertEqual(self.run_ci(), 0)
        compiles = [c for c, _ in self.commands if c[0] == "ccache"]
        self.assertEqual(len(compiles), 2)
        normal = [c for c in compiles if self.cmake_policy_marker() not in c]
        strict = [c for c in compiles if self.cmake_policy_marker() in c]
        self.assertEqual(len(normal), 1)
        self.assertEqual(len(strict), 1)
        self.assertEqual(normal[0][1:-3], tus.clean_arguments(self.raw[0]["arguments"]))
        self.assertIn("-Werror=conversion", strict[0])
        self.assertEqual(sum("--files0-from" in c for c, _ in self.commands), 2)
        # Cache identity covers the effective command and the policy marker.
        entries = self.entries()
        normal_key = tus.ci_cache_key(self.root, entries[:1], [])
        strict_key = tus.ci_cache_key(self.root, entries[1:], [])
        self.assertNotEqual(normal_key, strict_key)

    def test_ci_unknown_policy_refuses_before_compilation(self):
        clang_build = self.root / "clang build"
        clang_build.mkdir()
        for context in ("gcc", "clang"):
            with self.subTest(context=context):
                self.commands.clear()
                self.save_db()
                invalid = [dict(raw, arguments=[*raw["arguments"],
                           "-DLUMINUMBRA_FIRST_PARTY_WARNING_POLICY=2"]) for raw in self.raw]
                database = clang_build / "compile_commands.json"
                database.write_text(json.dumps(invalid if context == "clang" else self.raw), encoding="utf-8")
                if context == "gcc":
                    (self.build / "compile_commands.json").write_text(json.dumps(invalid), encoding="utf-8")
                namespace = os.environ.get("CCACHE_NAMESPACE")
                self.assertEqual(self.run_ci(clang_build_dir=clang_build), 1)
                self.assertIn("unsupported first-party warning policy", (self.root / "summary.md").read_text(encoding="utf-8"))
                self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))
                self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), namespace)
                self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])

    def test_ci_fatal_profile_adds_categories_without_changing_local_policy(self):
        entry = self.entries()[0]
        entry["arguments"].append(self.cmake_policy_marker())
        original = tus.compile_command(entry, self.build / "local.o", warning_profile="msvc-approx")
        strict = tus.compile_command(entry, self.build / "ci.o", True, "msvc-approx", True)
        self.assertEqual(strict[0], "ccache")
        for category in ("all", "extra", "pedantic", "shadow=global", "conversion", "sign-conversion",
                         "narrowing", "unused", "unused-parameter", "missing-field-initializers"):
            self.assertIn("-Werror=" + category, strict)
            self.assertNotIn("-Werror=" + category, original)
        self.assertNotIn("original.o", strict)
        self.assertNotIn("original.d", strict)
        self.assertIn("-ffp-contract=off", strict)
        for disabled in ("-w", "-Wno-everything"):
            bad = dict(entry, arguments=entry["arguments"] + [disabled])
            with self.assertRaisesRegex(tus.SelectionError, "warning-disabled"):
                tus.compile_command(bad, self.build / "ci.o", True, "msvc-approx", True)

    def test_ci_enforces_every_category_with_preconfigured_warning_families(self):
        categories = ("all", "extra", "pedantic", "shadow=global", "conversion",
                      "sign-conversion", "narrowing", "unused", "unused-parameter", "missing-field-initializers")
        for flags in (["-Wconversion"], ["-Wsign-conversion"], ["-Wnarrowing"],
                      ["-Wshadow=local"], ["-Werror=conversion"],
                      ["-Wno-error"], ["-Wno-fatal-errors"],
                      ["-W" + category for category in categories]):
            with self.subTest(flags=flags):
                entry = self.entries()[0]
                entry["arguments"] += [self.cmake_policy_marker(), *flags]
                replay = tus.clean_arguments(entry["arguments"])
                local = tus.compile_command(entry, self.build / "local.o", warning_profile="msvc-approx")
                self.assertFalse(any(f.startswith("-Werror=") for f in local[len(replay):-3]))
                strict = tus.compile_command(entry, self.build / "ci.o", warning_profile="msvc-approx",
                                             fatal_profile=True)
                self.assertEqual(strict[:len(replay)], replay)
                for category in categories:
                    self.assertIn("-Werror=" + category, strict[len(replay):-3])
                self.assertEqual(self.commands, [])

    def test_ci_refuses_group_and_subgroup_demotions_without_changing_local_policy(self):
        # Specific subgroups can defeat a later group flag. Test both orders;
        # only the repository's exact unused-parameter demotion is accepted.
        for category in ("all", "extra", "pedantic", "shadow", "shadow-local", "conversion",
                         "sign-conversion", "float-conversion", "narrowing", "unused",
                         "unused-parameter", "unused-but-set-variable", "missing-field-initializers",
                         "sign-compare", "deprecated-declarations"):
            for prefix in ("-Wno-", "-Wno-error="):
                flag = prefix + category
                if flag == "-Wno-error=unused-parameter":
                    continue
                for flags in ([flag, "-Wconversion", "-Wunused"], ["-Wconversion", "-Wunused", flag]):
                    with self.subTest(flags=flags):
                        entry = self.entries()[0]
                        entry["arguments"] += [self.cmake_policy_marker(), *flags]
                        before = list(entry["arguments"])
                        local = tus.compile_command(entry, self.build / "local.o",
                                                    warning_profile="msvc-approx")
                        self.assertIn(flag, local)
                        with self.assertRaisesRegex(tus.SelectionError, re.escape(flag)):
                            tus.compile_command(entry, self.build / "ci.o", True, "msvc-approx", True)
                        self.assertEqual(entry["arguments"], before)
                        self.assertEqual(self.commands, [])

    def test_ci_warning_enforcement_refusal_reports_failure_before_compiling(self):
        self.raw[0]["arguments"] += [self.cmake_policy_marker(), "-Wno-error=unused-but-set-variable"]
        self.save_db()
        namespace = os.environ.get("CCACHE_NAMESPACE")
        self.assertEqual(self.run_ci(), 1)
        summary = (self.root / "summary.md").read_text(encoding="utf-8")
        self.assertIn('"status": "failed"', summary)
        self.assertIn("CI cannot enforce fatal warning categories with -Wno-error=unused-but-set-variable", summary)
        self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))
        self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), namespace)
        self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])

    def test_ci_real_cmake_warning_policy_compiles_and_runs_both_tidy_configs(self):
        flags = self.cmake_warning_flags()
        self.assertEqual(flags, ["-Wall", "-Wextra", "-Wpedantic", "-Werror",
                                 "-Wno-error=unused-parameter"])
        for raw in self.raw:
            raw["arguments"] = self.raw_entry(Path(raw["file"]),
                                              [self.cmake_policy_marker(), *flags])["arguments"]
        self.save_db()
        original = [list(raw["arguments"]) for raw in self.raw]
        namespace = os.environ.get("CCACHE_NAMESPACE")
        for full in (False, True):
            with self.subTest(full_selection=full):
                self.commands.clear()
                self.assertEqual(self.run_ci(full_selection=full), 0)
                compiles = [c for c, _ in self.commands if c[0] == "ccache"]
                self.assertEqual(len(compiles), 2 if full else 1)
                for command in compiles:
                    self.assertEqual(self.warning_options(command)[:len(flags)], flags)
                    self.assertGreater(command.index("-Werror=unused-parameter"),
                                       command.index("-Wno-error=unused-parameter"))
                self.assertEqual(sum("-p" in c for c, _ in self.commands), len(compiles))
                self.assertEqual(sum("--files0-from" in c for c, _ in self.commands), len(compiles))
                self.assertIn('"status": "passed"', (self.root / "summary.md").read_text(encoding="utf-8"))
                self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), namespace)
                self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])
        self.assertEqual([raw["arguments"] for raw in self.raw], original)
        for entry in self.entries():
            local = tus.compile_command(entry, self.build / "local.o", warning_profile="msvc-approx")
            self.assertIn("-Wno-error=unused-parameter", local)
            self.assertNotIn("-Werror=unused-parameter", local)

    def test_ci_replays_duplicate_variants_and_both_tidy_configs_and_cleans(self):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        databases = []
        manifests = []
        def execute(command, directory, check=True):
            if "-p" in command:
                db = Path(command[command.index("-p") + 1]) / "compile_commands.json"
                databases.append(json.loads(db.read_text(encoding="utf-8")))
            if "--files0-from" in command:
                manifests.append(Path(command[-1]).read_bytes())
                self.assertEqual(command[command.index("--jobs") + 1], "1")
            return self.fake_execute(command, directory, check)
        with patch.object(tus, "execute", side_effect=execute):
            self.assertEqual(self.run_ci(), 0)
        compiles = [c for c, _ in self.commands if c[0] == "ccache"]
        self.assertEqual(len(compiles), 2)
        self.assertEqual(len({c[-1] for c in compiles}), 2)
        self.assertTrue(all(not Path(c[-1]).exists() for c in compiles))
        self.assertEqual(len(databases), 2)
        self.assertTrue(all(len(db) == 1 for db in databases))
        self.assertNotEqual(databases[0][0]["arguments"], databases[1][0]["arguments"])
        self.assertEqual(manifests, [os.fsencode(self.a) + b"\0"] * 2)
        summary = (self.root / "summary.md").read_text(encoding="utf-8")
        for field in ("scan_seconds", "compile_seconds", "tidy_seconds", "command_variants",
                      "unsupported_configurations", "msvc-approx", "passed"):
            self.assertIn(field, summary)
        self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])

    def test_ci_union_includes_each_compiler_context_and_all_target_variants(self):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        entries = self.entries()
        def select(root, database, changed, jobs, build, **options):
            count = getattr(select, "count", 0)
            select.count = count + 1
            return ([entries[0]] if count == 0 else [entries[1]]), {}
        with patch.object(tus, "select", side_effect=select), \
                patch.object(tus, "read_database", side_effect=[entries, entries[:2]]):
            self.assertEqual(self.run_ci(), 0)
        self.assertEqual(len([c for c, _ in self.commands if c[0] == "ccache"]), 3)
        self.assertEqual(json.loads((self.root / "evidence.json").read_text(encoding="utf-8"))["selected_count"], 5)

    def budget_databases(self, clang_variants=3):
        self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
        self.save_db()
        clang = self.root / "clang build"
        clang.mkdir()
        raw = [dict(record, arguments=["clang++", *record["arguments"][1:]])
               for record in self.raw[:clang_variants]]
        (clang / "compile_commands.json").write_text(json.dumps(raw), encoding="utf-8")
        return clang

    def ci_evidence(self):
        return json.loads((self.root / "evidence.json").read_text(encoding="utf-8"))

    def test_ci_included_source_selects_consumers_before_replay_or_deferral(self):
        included = self.src / "included.cpp"
        included.write_text("// included input\n", encoding="utf-8")
        dormant = self.src / "dormant.cpp"
        dormant.write_text("// unconfigured input\n", encoding="utf-8")
        clang = self.root / "clang build"
        clang.mkdir()
        execute = self.fake_execute

        def including_execute(command, directory, check=True):
            result = execute(command, directory, check)
            # Both ordinary and analyzer-only consumers count, across compilers.
            if "-M" in command and ((str(self.a) in command and "-D__clang_analyzer__" not in command)
                                    or (str(self.b) in command and "-D__clang_analyzer__" in command)):
                result.stdout = result.stdout.rstrip("\n") + " " + str(included).replace(" ", "\\ ") + "\n"
            return result

        for over_budget in (False, True):
            if over_budget:
                self.raw.append(self.raw_entry(self.a, ["-DENABLE_FEATURE"]))
                self.save_db()
            (clang / "compile_commands.json").write_text(json.dumps([
                dict(record, arguments=["clang++", *record["arguments"][1:]]) for record in self.raw]), encoding="utf-8")
            self.commands.clear()
            with self.subTest(over_budget=over_budget), \
                    patch.object(tus, "execute", side_effect=including_execute):
                self.assertEqual(self.run_ci([included], tracked=[self.a, self.b, included, dormant],
                                             clang_build_dir=clang), 0)
                report = self.ci_evidence()
                count = 6 if over_budget else 4
                self.assertEqual(report["status"], "deferred" if over_budget else "passed")
                self.assertEqual(report["selected_count"], count)
                self.assertEqual(sum("-M" in c for c, _ in self.commands), 2 * count)
                self.assertEqual(sum(c[0] == "ccache" for c, _ in self.commands), 0 if over_budget else 2)
                self.assertEqual(sum("-p" in c for c, _ in self.commands), 0 if over_budget else 2)
                for label in ("gcc", "clang"):
                    self.assertEqual(set(report["selected"][label]),
                                     {p.relative_to(self.root).as_posix() for p in (self.a, self.b)})
                    self.assertEqual(report[label + "_selection"]["included_sources"], ["src/included.cpp"])
                    self.assertIn({label + "_unconfigured_sources": ["src/dormant.cpp"]},
                                  report["unsupported_configurations"])
                self.assertRegex(report["command_fingerprint"], r"^[0-9a-f]{64}$")

    def test_ci_unconsumed_sources_refuse_even_with_over_budget_selection(self):
        source = self.src / "unconfigured.cpp"
        source.write_text("// changed input\n", encoding="utf-8")
        absent = self.src / "absent.cpp"
        clang = self.budget_databases()
        for included_by_absent in (False, True):
            if included_by_absent:
                absent.write_text('#include "unconfigured.cpp"\n', encoding="utf-8")
            for over_budget in (False, True):
                self.commands.clear()
                with self.subTest(included_by_absent=included_by_absent, over_budget=over_budget):
                    # Full selection would choose six variants; admission must
                    # still fail before the budget can defer their replay.
                    self.assertEqual(self.run_ci([source], full_selection=over_budget,
                                                 clang_build_dir=clang), 1)
                    report = self.ci_evidence()
                    self.assertEqual(report["status"], "failed")
                    self.assertEqual(report["error"],
                                     "missing compile database entry (possibly disabled configuration): "
                                     + str(Path("src") / "unconfigured.cpp"))
                    self.assertEqual(sum("-M" in c for c, _ in self.commands), 6)
                    self.assertTrue(all("-M" in c for c, _ in self.commands))
                    self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])

    def test_ci_included_source_requires_complete_scans_in_each_compiler(self):
        included = self.src / "included.cpp"
        included.write_text("// included input\n", encoding="utf-8")
        clang = self.budget_databases()
        execute = self.fake_execute
        for failure in ("unconsumed", "partial", "unreadable", "deadline"):
            def scan(command, directory, check=True):
                result = execute(command, directory, check)
                if "-M" not in command:
                    return result
                if command[0] == "clang++":
                    if failure == "partial":
                        return subprocess.CompletedProcess(command, 0, "selected-tu: missing.hpp\n", "")
                    if failure == "unreadable":
                        raise PermissionError("unreadable included-source scan")
                    if failure == "deadline":
                        raise subprocess.TimeoutExpired("included-source scan", 1800)
                    return result
                result.stdout = result.stdout.rstrip("\n") + " " + str(included).replace(" ", "\\ ") + "\n"
                return result

            self.commands.clear()
            with self.subTest(failure=failure), patch.object(tus, "execute", side_effect=scan):
                self.assertEqual(self.run_ci([included], full_selection=True, clang_build_dir=clang), 1)
            report = self.ci_evidence()
            self.assertEqual(report["status"], "failed")
            self.assertIn("error", report)
            self.assertIn("gcc_selection", report)
            self.assertNotIn("clang_selection", report)
            self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))

    def test_local_compile_and_tidy_share_included_source_admission(self):
        included = self.src / "included.cpp"
        included.write_text("// included input\n", encoding="utf-8")
        absent = self.src / "absent.cpp"
        absent.write_text('#include "included.cpp"\n', encoding="utf-8")
        for command in ("compile", "tidy"):
            for consumed in (False, True):
                def dependencies(entry):
                    return {entry["file"]} | ({included} if consumed and entry["file"] == self.b else set())

                output, errors = io.StringIO(), io.StringIO()
                with self.subTest(command=command, consumed=consumed), \
                        patch.object(tus, "changed_paths", return_value={included}), \
                        patch.object(tus, "dependencies", side_effect=dependencies), \
                        patch.object(tus, "run_checks", return_value=[]) as replay, \
                        redirect_stdout(output), redirect_stderr(errors):
                    self.assertEqual(tus.main([command, "--root", str(self.root),
                                               "--build-dir", str(self.build)]), 0 if consumed else 1)
                    if consumed:
                        self.assertEqual([e["file"] for e in replay.call_args.args[2]], [self.b])
                        report = json.loads(output.getvalue().splitlines()[0])
                        self.assertEqual(report["included_sources"], ["src/included.cpp"])
                    else:
                        replay.assert_not_called()
                        self.assertIn("missing compile database entry (possibly disabled configuration)",
                                      errors.getvalue())

    def test_ci_over_budget_defers_after_scans_and_reports_success_evidence(self):
        clang = self.budget_databases()
        namespace = os.environ.get("CCACHE_NAMESPACE")
        # A source alongside a header still requires exhaustive admission.
        self.assertEqual(self.run_ci([self.a, self.header], clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "deferred")
        self.assertEqual(report["selected_count"], 6)
        self.assertEqual(report["replay_variant_budget"], 5)
        self.assertEqual(sum(len(records) for records in report["command_variants"].values()), 6)
        self.assertIn("deferred to the full required builds", report["reason"])
        self.assertEqual(sum("-M" in c for c, _ in self.commands), 12)
        self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))
        self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), namespace)
        self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])

        # Each compiler initially selects one different file. Only the union
        # and target expansion exceed the budget; counting earlier is unsafe.
        entries = self.entries()
        with patch.object(tus, "select", side_effect=[(entries[:1], {}), (entries[1:2], {})]):
            self.assertEqual(self.run_ci(clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "deferred")
        self.assertEqual(report["selected_count"], 6)
        self.assertTrue(all(len(records) == 3 for records in report["command_variants"].values()))

    def test_ci_at_budget_replays_every_variant_and_both_tidy_configurations(self):
        clang = self.budget_databases(clang_variants=2)
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "passed")
        self.assertEqual(report["selected_count"], report["replay_variant_budget"])
        self.assertEqual(report["selected_count"], 5)
        self.assertEqual(sum(c[0] == "ccache" for c, _ in self.commands), 3)
        self.assertEqual(sum("-p" in c for c, _ in self.commands), 2)
        self.assertEqual(sum("--files0-from" in c for c, _ in self.commands), 2)
        self.commands.clear()
        with patch.object(tus, "select", return_value=([], {})):
            self.assertEqual(self.run_ci(clang_build_dir=clang), 0)
        self.assertEqual(self.ci_evidence()["selected_count"], 0)
        self.assertEqual(self.ci_evidence()["status"], "No native work selected.")
        self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))

    def test_ci_over_budget_refusals_and_incomplete_inputs_still_fail(self):
        clang = self.budget_databases()
        gcc_database = self.build / "compile_commands.json"
        clang_database = clang / "compile_commands.json"
        original = gcc_database.read_text(encoding="utf-8")
        for failure in ("warning policy", "deferred warning policy", "clang metadata",
                        "malformed", "partial", "unreadable", "deadline", "fingerprint"):
            self.commands.clear()
            gcc_database.write_text(original, encoding="utf-8")
            clang_database.write_text(original, encoding="utf-8")
            patches = []
            if failure in {"warning policy", "deferred warning policy"}:
                invalid = json.loads(original)
                index = 0 if failure == "warning policy" else 1
                invalid[index]["arguments"] += [self.cmake_policy_marker(), "-Wno-error=conversion"]
                gcc_database.write_text(json.dumps(invalid), encoding="utf-8")
            elif failure == "clang metadata":
                invalid = json.loads(original)
                invalid[0]["arguments"].append("-DLUMINUMBRA_FIRST_PARTY_WARNING_POLICY=0")
                clang_database.write_text(json.dumps(invalid), encoding="utf-8")
            elif failure == "malformed":
                clang_database.write_text('[{"file":', encoding="utf-8")
            elif failure == "partial":
                def partial(command, directory, check=True):
                    if "-M" in command:
                        return subprocess.CompletedProcess(command, 0, "selected-tu: missing.hpp\n", "")
                    return self.fake_execute(command, directory, check)
                patches.append(patch.object(tus, "execute", side_effect=partial))
            elif failure in {"unreadable", "deadline"}:
                error = PermissionError("unreadable dependency") if failure == "unreadable" else \
                    subprocess.TimeoutExpired("dependency probe", 1800)
                patches.append(patch.object(tus, "dependencies", side_effect=error))
            else:
                patches.append(patch.object(tus, "ci_cache_key", side_effect=OSError("unreadable fingerprint input")))
            with self.subTest(failure=failure):
                for mocked in patches:
                    mocked.start()
                try:
                    self.assertEqual(self.run_ci([self.header], clang_build_dir=clang), 1)
                finally:
                    for mocked in reversed(patches):
                        mocked.stop()
                self.assertEqual(self.ci_evidence()["status"], "failed")
                self.assertIn("error", self.ci_evidence())
                self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))
        gcc_database.write_text(original, encoding="utf-8")
        original_read = Path.read_bytes
        for name in (".clang-tidy", "scripts/tidy.sh", "tools/ci/check_tidy_suppressions.py"):
            def unreadable(path):
                if same_path(path, self.root / name):
                    raise PermissionError("unreadable tidy fingerprint policy")
                return original_read(path)
            with self.subTest(policy=name), patch.object(Path, "read_bytes", unreadable):
                self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 1)
            self.assertEqual(self.ci_evidence()["status"], "failed")
            self.assertIn("unreadable tidy fingerprint policy", self.ci_evidence()["error"])

    def test_ci_over_budget_missing_database_entry_fails_before_deferral(self):
        clang = self.budget_databases()
        database = clang / "compile_commands.json"
        raw = json.loads(database.read_text(encoding="utf-8"))
        database.write_text(json.dumps([record for record in raw if record["file"] != str(self.b)]), encoding="utf-8")
        for paths, full in (([self.b], False), ([self.a], True)):
            with self.subTest(full=full):
                self.assertEqual(self.run_ci(paths, full_selection=full, clang_build_dir=clang), 1)
                report = self.ci_evidence()
                self.assertEqual(report["status"], "failed")
                self.assertIn("missing", report["error"])
                self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))

    def test_ci_deferred_summary_names_counts_budget_and_combined_fingerprint(self):
        clang = self.budget_databases()
        reports = []
        database = clang / "compile_commands.json"
        for changed in (False, True):
            if changed:
                raw = json.loads(database.read_text(encoding="utf-8"))
                raw[0]["arguments"].append("-DCLANG_ONLY_CHANGE=1")
                database.write_text(json.dumps(raw), encoding="utf-8")
            self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
            reports.append(self.ci_evidence())
        summary = (self.root / "summary.md").read_text(encoding="utf-8")
        for fragment in ('"status": "deferred"', '"selected_count": 6',
                         '"replay_variant_budget": 5', "exceeds the fast-lane budget of 5",
                         "deferred to the full required builds", "command_fingerprint"):
            self.assertIn(fragment, summary)
        self.assertRegex(reports[0]["command_fingerprint"], r"^[0-9a-f]{64}$")
        self.assertNotEqual(reports[0]["command_fingerprint"], reports[1]["command_fingerprint"])
        self.assertEqual(reports[0]["cache_namespace"], reports[1]["cache_namespace"])
        for name in (".clang-tidy", "scripts/tidy.sh", "tools/ci/check_tidy_suppressions.py"):
            policy = self.root / name
            original = policy.read_text(encoding="utf-8")
            policy.write_text(original + "\n# policy content changed\n", encoding="utf-8")
            self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
            self.assertNotEqual(reports[1]["command_fingerprint"], self.ci_evidence()["command_fingerprint"])
            policy.write_text(original, encoding="utf-8")
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
        self.assertEqual(reports[1]["command_fingerprint"], self.ci_evidence()["command_fingerprint"])

    def test_ci_atomic_evidence_closes_before_replace_and_preserves_previous_on_failure(self):
        destination = self.root / "evidence.json"
        with patch.object(tus.tempfile, "NamedTemporaryFile") as unopened:
            tus.publish_ci_evidence(None, {})
            unopened.assert_not_called()
        destination.write_text("previous evidence", encoding="utf-8")
        with self.assertRaises(TypeError):
            tus.publish_ci_evidence(destination, {"unsupported": object()})
        self.assertEqual(destination.read_text(encoding="utf-8"), "previous evidence")
        original_temporary = tempfile.NamedTemporaryFile
        original_replace = os.replace
        for failure in (None, "write", "close", "replace"):
            streams = []
            destination.write_text("previous evidence", encoding="utf-8")

            @contextmanager
            def temporary(**kwargs):
                with original_temporary(**kwargs) as stream:
                    streams.append(stream)
                    if failure == "write":
                        def partial_write(text):
                            stream.buffer.write(text[:3].encode())
                            raise OSError("partial evidence write")
                        with patch.object(stream, "write", side_effect=partial_write):
                            yield stream
                    else:
                        yield stream
                    if failure == "close":
                        raise OSError("evidence flush failed")

            def replace(source, target):
                self.assertTrue(all(stream.closed for stream in streams))
                self.assertEqual(destination.read_text(encoding="utf-8"), "previous evidence")
                self.assertEqual(Path(source).parent, destination.parent)
                if failure == "replace":
                    raise PermissionError("evidence replace failed")
                original_replace(source, target)

            with self.subTest(failure=failure), \
                    patch.object(tus.tempfile, "NamedTemporaryFile", side_effect=temporary), \
                    patch.object(tus.os, "replace", side_effect=replace):
                if failure is None:
                    tus.publish_ci_evidence(destination, {"status": "deferred"})
                    self.assertEqual(json.loads(destination.read_text(encoding="utf-8")), {"status": "deferred"})
                else:
                    with self.assertRaises(OSError):
                        tus.publish_ci_evidence(destination, {"status": "deferred"})
                    self.assertEqual(destination.read_text(encoding="utf-8"), "previous evidence")
                self.assertEqual(list(self.root.glob("fast-evidence-*")), [])

    def test_ci_publication_failure_overrides_results_and_pending_exceptions(self):
        # Exercise cleanup after the namespace was changed, through the public
        # entry point. A failed summary must still prevent evidence publication.
        # The database and dependency closure are immutable in this matrix.
        # Load/select them once; the replay, scratch cleanup and publication
        # control flow still run through ci_checks for every outcome.
        entries = self.entries()
        with patch.object(tus, "read_database", return_value=entries), \
                patch.object(tus, "select", return_value=(entries, {})), \
                patch.object(tus, "ci_cache_key", return_value="publication-test-namespace"):
            operations = (None, tus.SelectionError("replay refused"), RuntimeError("unexpected replay"),
                          KeyboardInterrupt(), SystemExit(73))
            failures = (None, ValueError("invalid report"), OSError("partial publication"),
                        TypeError("unknown report metadata"), RuntimeError("unexpected publisher"))
            for namespace in (None, "previous namespace"):
                for operation in operations:
                    for publisher in ("publish_ci_summary", "publish_ci_evidence"):
                        for failure in failures:
                            with self.subTest(namespace=namespace, operation=type(operation).__name__,
                                              publisher=publisher, failure=type(failure).__name__), \
                                    patch.dict(os.environ), \
                                    patch.object(tus, "ci_tidy", side_effect=operation), \
                                    patch.object(tus, "publish_ci_summary") as summary, \
                                    patch.object(tus, "publish_ci_evidence") as evidence:
                                os.environ.pop("CCACHE_NAMESPACE", None)
                                if namespace is not None:
                                    os.environ["CCACHE_NAMESPACE"] = namespace
                                publishers = {"publish_ci_summary": summary, "publish_ci_evidence": evidence}
                                publishers[publisher].side_effect = failure
                                propagated = (failure if isinstance(failure, RuntimeError) else
                                              operation if failure is None and isinstance(
                                                  operation, (RuntimeError, KeyboardInterrupt, SystemExit)) else None)
                                if propagated is not None:
                                    with self.assertRaises(type(propagated)) as caught:
                                        self.run_ci()
                                    self.assertIs(caught.exception, propagated)
                                else:
                                    self.assertEqual(self.run_ci(), int(failure is not None or operation is not None))
                                self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), namespace)
                                summary.assert_called_once()
                                self.assertEqual(evidence.call_count, int(publisher != "publish_ci_summary" or failure is None))
                                report = summary.call_args.args[1]
                                self.assertEqual(report["status"], "passed" if operation is None else "failed")
                                self.assertIn("tidy_seconds", report)

    def test_ci_over_budget_publication_failure_is_not_success(self):
        clang = self.budget_databases()
        destination = self.root / "evidence.json"
        destination.write_text("previous evidence", encoding="utf-8")
        for publisher in ("publish_ci_summary", "publish_ci_evidence"):
            with self.subTest(publisher=publisher), \
                    patch.object(tus, publisher, side_effect=OSError("publication failed")):
                self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 1)
            self.assertEqual(destination.read_text(encoding="utf-8"), "previous evidence")
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang,
                                     evidence_file=self.root / "missing" / "evidence.json"), 1)

    def test_ci_publication_failure_overrides_pending_exceptions_after_restoration(self):
        for original in (None, "caller namespace"):
            for pending in (OSError("selection failed"), RuntimeError("unexpected failure"),
                            KeyboardInterrupt(), SystemExit(7)):
                for failed_publisher in (None, "summary", "evidence"):
                    for failure_type in (ValueError, OSError, TypeError):
                        calls = []

                        def select(*args):
                            os.environ["CCACHE_NAMESPACE"] = "temporary namespace"
                            raise pending

                        def publish(name):
                            def action(destination, report):
                                self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), original)
                                self.assertGreaterEqual(report["scan_seconds"], 0)
                                calls.append(name)
                                if name == failed_publisher:
                                    raise failure_type("publication failed")
                            return action

                        with self.subTest(original=original, pending=type(pending).__name__,
                                          publisher=failed_publisher, failure=failure_type.__name__), \
                                patch.dict(os.environ), redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                            os.environ.pop("CCACHE_NAMESPACE", None)
                            if original is not None:
                                os.environ["CCACHE_NAMESPACE"] = original
                            with patch.object(tus, "changed_paths", side_effect=select), \
                                    patch.object(tus, "publish_ci_summary", side_effect=publish("summary")), \
                                    patch.object(tus, "publish_ci_evidence", side_effect=publish("evidence")):
                                if failed_publisher or isinstance(pending, OSError):
                                    self.assertEqual(tus.ci_checks(self.ci_args(), self.root), 1)
                                else:
                                    with self.assertRaises(type(pending)) as caught:
                                        tus.ci_checks(self.ci_args(), self.root)
                                    self.assertIs(caught.exception, pending)
                            self.assertEqual(os.environ.get("CCACHE_NAMESPACE"), original)
                            self.assertEqual(calls, ["summary"] if failed_publisher == "summary"
                                             else ["summary", "evidence"])

    def test_ci_failed_cleanup_clock_propagates_without_publication(self):
        failure = OSError("timer unavailable")
        with patch.object(tus.time, "monotonic", side_effect=[1.0, failure]), \
                patch.object(tus, "publish_ci_summary") as summary, \
                patch.object(tus, "publish_ci_evidence") as evidence, redirect_stderr(io.StringIO()):
            with self.assertRaises(OSError) as caught:
                tus.ci_checks(self.ci_args(jobs=0), self.root)
        self.assertIs(caught.exception, failure)
        summary.assert_not_called()
        evidence.assert_not_called()

    def test_ci_budget_disabled_negative_control_exposes_compile_failure(self):
        clang = self.budget_databases()
        def fail_compile(command, directory, check=True):
            if command[0] == "ccache":
                raise tus.SelectionError("compile failed without budget deferral")
            return self.fake_execute(command, directory, check)
        with patch.object(tus, "execute", side_effect=fail_compile):
            self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
            self.assertEqual(self.ci_evidence()["status"], "deferred")
            with patch.object(tus, "CI_REPLAY_VARIANT_BUDGET", 100):
                self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 1)
            self.assertEqual(self.ci_evidence()["status"], "failed")
            self.assertIn("compile failed without budget deferral", self.ci_evidence()["error"])

    def fake_clock(self, start=1000.0):
        clock = SimpleNamespace(now=start)
        patcher = patch.object(tus.time, "monotonic", side_effect=lambda: clock.now)
        patcher.start()
        self.addCleanup(patcher.stop)
        return clock

    def slow_execute(self, clock, marker, seconds):
        def slow(command, directory, check=True):
            if marker(command):
                clock.now += seconds
            return self.fake_execute(command, directory, check)
        return slow

    def test_ci_header_wide_change_replays_module_and_direct_includers_first(self):
        clock = self.fake_clock()
        module = self.src / "widget"
        module.mkdir()
        self.header = module / "shared.hpp"
        self.header.touch()
        local = module / "owner.cpp"
        local.write_text('#include "shared.hpp"\n', encoding="utf-8")
        direct = self.src / "direct.cpp"
        direct.write_text(" # include <widget/shared.hpp>\n", encoding="utf-8")
        indirect = [self.src / f"client{i}.cpp" for i in range(16)]
        for path in indirect:
            path.touch()
        files = [*indirect, direct, local]
        # The analyzer sees the header in every file. Exhaustive scanning
        # would take 1,440 seconds even before any replay.
        slow = self.slow_execute(clock, lambda c: "-M" in c, 20)
        scans, output = self.root / "scans.json", self.root / "output"
        for order in (files, list(reversed(files))):
            self.commands.clear()
            self.raw = [self.raw_entry(path) for path in order]
            self.save_db()
            with self.subTest(first=order[0]), patch.object(tus.os, "cpu_count", return_value=1), \
                    patch.object(tus, "execute", side_effect=slow), \
                    patch.object(tus, "scan_identity", return_value="same job"):
                code = self.run_ci([self.header], jobs=1, scan_file=scans, output=output)
            self.assertEqual(code, 0, self.ci_log)
            report = self.ci_evidence()
            self.assertEqual(report["status"], "partial")
            self.assertEqual(report["selected"]["gcc"], ["src/widget/owner.cpp", "src/direct.cpp"])
            self.assertEqual(self.tidied_files(), [local, direct])
            self.assertEqual(sum("--files0-from" in c for c, _ in self.commands), 2)
            self.assertEqual(sum(c[0] == "ccache" for c, _ in self.commands), 2)
            self.assertLess(report["progress"]["elapsed_seconds"], tus.CI_TIME_BUDGET_SECONDS)
            self.assertEqual(report["progress"]["phases"]["scan-headers"],
                             {"total": 36, "finished": 5})
            self.assertFalse(scans.exists())
            self.assertFalse(output.exists())
            coverage = report["header_coverage"]
            self.assertFalse(coverage["scan_complete"])
            self.assertEqual(coverage["compiled"], ["src/direct.cpp", "src/widget/owner.cpp"])
            self.assertEqual(coverage["left_for_full_build"],
                             sorted(p.relative_to(self.root).as_posix() for p in indirect))
            self.assertEqual(coverage["left_for_full_build_count"], 16)
            self.assertIn("not evaluated", str(report["unsupported_configurations"]))
        summary = (self.root / "summary.md").read_text(encoding="utf-8")
        self.assertIn("Compiled 2 files. Left 16 files for the full build.", summary)
        self.assertIn("src/client15.cpp", summary)
        self.assertNotIn('"status": "passed"', summary)

    def test_ci_header_scan_reserves_replay_time_before_finding_every_consumer(self):
        clock = self.fake_clock()
        slow = self.slow_execute(clock, lambda c: "-M" in c, 5)
        with patch.object(tus.os, "cpu_count", return_value=1), \
                patch.object(tus, "execute", side_effect=slow):
            code = self.run_ci([self.header], jobs=1, time_budget_seconds=290)
        self.assertEqual(code, 0, self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "partial")
        self.assertIn("reserving time for replay", report["selection_explanation"])
        self.assertEqual(report["progress"]["phases"]["scan-headers"], {"total": 4, "finished": 2})
        self.assertEqual(report["header_coverage"]["compiled"], ["src/a with spaces.cpp"])
        self.assertEqual(report["header_coverage"]["left_for_full_build"], ["src/b.cpp"])
        self.assertEqual(self.tidied_files(), [self.a])

    def test_ci_header_deadline_during_scan_publishes_unfinished_work(self):
        clock = self.fake_clock()

        def hang(command, **kwargs):
            clock.now += kwargs["timeout"]
            raise subprocess.TimeoutExpired(command, kwargs["timeout"])

        with patch.object(tus.os, "cpu_count", return_value=1), \
                patch.object(tus, "execute", EXECUTE), \
                patch.object(tus._DEPS, "run_process", side_effect=hang) as process:
            code = self.run_ci([self.header], jobs=1, time_budget_seconds=400)
        self.assertEqual(code, tus.CI_BUDGET_EXIT_STATUS)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "budget_exceeded")
        self.assertEqual(process.call_count, 1)
        self.assertIn("-M", process.call_args.args[0])
        self.assertEqual(report["progress"]["elapsed_seconds"], 400)
        self.assertEqual(len(report["unfinished"]["scan-headers"]), 4)
        self.assertEqual(report["header_coverage"]["compiled"], [])
        self.assertEqual(report["header_coverage"]["left_for_full_build_count"], 2)

    def test_ci_header_complete_scan_sizes_replay_to_remaining_job_time(self):
        clock = self.fake_clock()
        now = 1_700_000_000.0
        elapsed = tus.CI_JOB_TIMEOUT_SECONDS - tus.CI_JOB_RESERVE_SECONDS - 360
        slow = self.slow_execute(clock, lambda c: c[0] == "ccache", 60)
        with patch.object(tus.os, "cpu_count", return_value=4), \
                patch.object(tus.time, "time", return_value=now), \
                patch.object(tus, "execute", side_effect=slow):
            code = self.run_ci([self.header], jobs=1, job_started_epoch=now - elapsed)
        self.assertEqual(code, 0, self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["progress"]["budget_seconds"], 360)
        self.assertTrue(report["header_coverage"]["scan_complete"])
        self.assertEqual(report["status"], "partial")
        self.assertEqual(report["selected_count"], 2)
        self.assertEqual(report["compile_seconds"], 60)
        self.assertEqual(self.tidied_files(), [self.a])
        self.assertEqual(report["header_coverage"]["left_for_full_build"], ["src/b.cpp"])

    def test_ci_header_complete_scan_preserves_database_order_and_proven_selection(self):
        self.fake_clock()
        # This literal include is inactive. Probe it first, then use the real
        # dependency sets for selection and restore database order for reuse.
        self.b.write_text('#if 0\n#include "transitive header.hpp"\n#endif\n', encoding="utf-8")
        seen = []

        def scan(entry):
            seen.append(entry["file"])
            return {self.a, self.header} if entry["file"] == self.a else {self.b}

        with patch.object(tus.os, "cpu_count", return_value=1), \
                patch.object(tus, "dependencies", side_effect=scan), \
                patch.object(tus, "scan_identity", return_value="same job"), \
                patch.object(tus, "publish_ci_scans") as publish:
            code = self.run_ci([self.header], jobs=1, scan_file=self.root / "scans.json",
                               output=self.root / "output")
        self.assertEqual(code, 0, self.ci_log)
        self.assertEqual(seen, [self.b, self.b, self.a, self.a])
        publish.assert_called_once()
        for label in ("gcc", "clang"):
            self.assertEqual(publish.call_args.args[3][label], [{self.a, self.header}, {self.b}])
        report = self.ci_evidence()
        self.assertEqual(report["status"], "passed")
        self.assertEqual(report["header_coverage"]["compiled"], ["src/a with spaces.cpp"])
        self.assertEqual(report["header_coverage"]["left_for_full_build"], [])

    def test_ci_header_no_file_fits_reports_zero_compiles(self):
        self.fake_clock()
        code = self.run_ci([self.header], time_budget_seconds=200)
        self.assertEqual(code, 0, self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "deferred")
        self.assertEqual(report["header_coverage"]["compiled"], [])
        self.assertEqual(report["header_coverage"]["left_for_full_build"],
                         ["src/a with spaces.cpp", "src/b.cpp"])
        self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))

    def test_ci_header_variant_limit_keeps_each_file_whole(self):
        self.fake_clock()
        clang = self.budget_databases()
        self.assertEqual(self.run_ci([self.header], clang_build_dir=clang), 0, self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "partial")
        self.assertEqual(report["selected_count"], 4)
        self.assertEqual(report["header_coverage"]["compiled"], ["src/a with spaces.cpp"])
        self.assertEqual(report["header_coverage"]["left_for_full_build"], ["src/b.cpp"])
        self.assertEqual(sum(c[0] == "ccache" for c, _ in self.commands), 2)
        self.assertEqual(self.tidied_files(), [self.a, self.a])

    def test_ci_header_partial_replay_compile_error_fails_and_counts_only_successes(self):
        self.fake_clock()
        extra = self.src / "extra.cpp"
        extra.touch()
        self.raw.append(self.raw_entry(extra))
        self.save_db()

        def fail(command, directory, check=True):
            if command[0] == "ccache" and str(self.b) in command:
                raise tus.SelectionError("selected file did not compile")
            return self.fake_execute(command, directory, check)

        with patch.object(tus.os, "cpu_count", return_value=1), \
                patch.object(tus, "execute", side_effect=fail):
            code = self.run_ci([self.header], jobs=1)
        self.assertEqual(code, 1, self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "failed")
        self.assertIn("selected file did not compile", report["error"])
        self.assertEqual(report["header_coverage"]["compiled"], ["src/a with spaces.cpp"])
        self.assertEqual(report["header_coverage"]["left_for_full_build"],
                         ["src/b.cpp", "src/extra.cpp"])
        self.assertEqual(self.tidied_files(), [])

    def test_ci_over_budget_replay_ends_with_named_result_and_evidence(self):
        clang = self.budget_databases(clang_variants=2)
        clock = self.fake_clock()
        slow = self.slow_execute(clock, lambda command: command[0] == "ccache", 60)
        with patch.object(tus, "execute", side_effect=slow):
            code = self.run_ci(full_selection=True, clang_build_dir=clang, jobs=1,
                               time_budget_seconds=100)
        self.assertEqual(code, 3)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "budget_exceeded")
        self.assertIn("time budget of 100s exhausted during compile", report["reason"])
        self.assertEqual(len(report["unfinished"]["compile"]), 1)
        self.assertEqual(report["progress"]["phases"]["compile"], {"total": 3, "finished": 2})
        self.assertNotIn("tidy", report["progress"]["phases"])
        self.assertFalse(any("-p" in c for c, _ in self.commands))
        self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])
        # The replay is never silent: one progress line per finished unit.
        self.assertEqual(self.ci_log.count("compile 1/3 finished"), 1)
        self.assertEqual(self.ci_log.count("compile 2/3 finished"), 1)
        self.assertIn("budget_exceeded", self.ci_log)

    def test_ci_scans_use_the_runner_cpus_while_replay_keeps_its_jobs(self):
        for cpus, jobs, expected in ((8, 2, 4), (3, 2, 3), (1, 2, 2), (None, 1, 1)):
            with self.subTest(cpus=cpus, jobs=jobs), \
                    patch.object(tus.os, "cpu_count", return_value=cpus):
                self.run_ci(jobs=jobs)
                self.assertRegex(self.ci_log, rf"scan-gcc: \d+ units, {expected} jobs")

    def test_ci_over_budget_scan_ends_with_named_result_and_unfinished_scans(self):
        clang = self.budget_databases()
        clock = self.fake_clock()
        slow = self.slow_execute(clock, lambda command: "-M" in command, 30)
        # One CPU keeps the scans serial, so the unit left unfinished is deterministic.
        with patch.object(tus, "execute", side_effect=slow), \
                patch.object(tus.os, "cpu_count", return_value=1):
            code = self.run_ci(clang_build_dir=clang, jobs=1, time_budget_seconds=100)
        self.assertEqual(code, 3)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "budget_exceeded")
        self.assertEqual(len(report["unfinished"]["scan-gcc"]), 1)
        self.assertNotIn("scan-clang", report["progress"]["phases"])
        self.assertFalse(any("-c" in c or "-p" in c for c, _ in self.commands))

    def test_ci_over_budget_tidy_ends_with_named_result(self):
        clang = self.budget_databases(clang_variants=2)
        clock = self.fake_clock()
        slow = self.slow_execute(clock, lambda command: "-p" in command, 120)
        with patch.object(tus, "execute", side_effect=slow):
            code = self.run_ci(full_selection=True, clang_build_dir=clang, jobs=1,
                               time_budget_seconds=100)
        self.assertEqual(code, 3)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "budget_exceeded")
        self.assertEqual(len(report["unfinished"]["tidy"]), 1)
        self.assertEqual(report["progress"]["phases"]["compile"], {"total": 3, "finished": 3})

    def write_tidy_timings(self, seconds_by_file, text=None):
        path = self.root / "tools/ci/fast_tidy_timings.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text if text is not None else json.dumps(
            {"version": 1, "tidy_seconds": seconds_by_file}), encoding="utf-8")

    def tidied_files(self):
        return [Path(c[-1]) for c, _ in self.commands if "-p" in c and "-quiet" in c]

    def test_ci_slow_recorded_tidy_unit_after_a_long_scan_is_unjudged_not_budget_exceeded(self):
        # The #1806 shape: the scans use most of the budget, the compile is short
        # and the one slow tidy unit cannot fit what is left.
        clang = self.budget_databases(clang_variants=2)
        self.write_tidy_timings({"src/a with spaces.cpp": 400})
        clock = self.fake_clock()

        def slow(command, directory, check=True):
            if "-M" in command:
                clock.now += 50
            elif command[0] == "ccache":
                clock.now += 10
            elif "-p" in command and command[-1] == str(self.a):
                clock.now += 400
            return self.fake_execute(command, directory, check)

        with patch.object(tus, "execute", side_effect=slow):
            code = self.run_ci(full_selection=True, clang_build_dir=clang, jobs=1,
                               time_budget_seconds=700)
        report = self.ci_evidence()
        self.assertNotEqual(report["status"], "budget_exceeded")
        self.assertEqual(report["status"], "unjudged")
        self.assertEqual(code, tus.CI_UNJUDGED_EXIT_STATUS)
        self.assertTrue(report["reason"].startswith("unjudged: src/a with spaces.cpp [variant 0]:"))
        self.assertEqual([u["unit"] for u in report["unjudged"]], ["src/a with spaces.cpp [variant 0]"])
        self.assertEqual(report["unjudged"][0]["recorded_tidy_seconds"], 400)
        self.assertGreater(report["unjudged"][0]["remaining_seconds"], 0)
        self.assertLess(report["unjudged"][0]["remaining_seconds"], 400)
        self.assertIn("unjudged: src/a with spaces.cpp [variant 0]", self.ci_log)
        self.assertNotIn("budget_exceeded", self.ci_log)
        # The unjudged unit is never tidied; the others still are and keep their names.
        self.assertEqual(self.tidied_files(), [self.b])
        self.assertFalse(any(str(self.root / "scratch") in " ".join(map(str, c)) and "tidy-0" in " ".join(map(str, c))
                             for c, _ in self.commands))
        self.assertEqual(report["progress"]["phases"]["tidy"], {"total": 1, "finished": 1})
        self.assertEqual(list(report["progress"]["unit_seconds"]["tidy"]), ["src/b.cpp [variant 1]"])
        self.assertEqual(report["progress"]["phases"]["compile"], {"total": 3, "finished": 3})

    def test_ci_unjudged_is_never_reported_as_a_pass_even_when_every_tidy_unit_is_skipped(self):
        clang = self.budget_databases(clang_variants=2)
        self.write_tidy_timings({"src/a with spaces.cpp": 5000, "src/b.cpp": 5000})
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), tus.CI_UNJUDGED_EXIT_STATUS)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "unjudged")
        self.assertEqual(len(report["unjudged"]), 2)
        self.assertEqual(self.tidied_files(), [])
        self.assertEqual(report["progress"]["phases"]["tidy"], {"total": 0, "finished": 0})
        self.assertIn("unjudged: src/a with spaces.cpp [variant 0], src/b.cpp [variant 1]", report["reason"])

    def test_ci_recorded_tidy_time_that_fits_the_budget_is_still_tidied_and_passes(self):
        clang = self.budget_databases(clang_variants=2)
        self.write_tidy_timings({"src/a with spaces.cpp": 5, "src/b.cpp": 5})
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "passed")
        self.assertNotIn("unjudged", report)
        self.assertCountEqual(self.tidied_files(), [self.a, self.b])

    def test_ci_tidy_timings_file_is_validated_and_a_missing_one_records_nothing(self):
        self.assertEqual(tus.load_tidy_timings(self.root), {})
        for text in ("not json", "[]", '{"version": 2, "tidy_seconds": {}}', '{"version": 1}',
                     '{"version": 1, "tidy_seconds": {"src/a.cpp": 0}}',
                     '{"version": 1, "tidy_seconds": {"src/a.cpp": true}}',
                     '{"version": 1, "tidy_seconds": {"src/a.cpp": "5"}}',
                     '{"version": 1, "tidy_seconds": {"src/a.cpp": Infinity}}'):
            with self.subTest(text=text):
                self.write_tidy_timings(None, text)
                with self.assertRaisesRegex(tus.SelectionError, "fast_tidy_timings.json"):
                    tus.load_tidy_timings(self.root)
        self.write_tidy_timings(None, "not json")
        self.assertEqual(self.run_ci(), 1)
        self.assertIn("fast_tidy_timings.json", self.ci_evidence()["error"])

    def test_ci_checked_in_tidy_timings_record_the_slow_render_smoke_unit(self):
        timings = tus.load_tidy_timings(ROOT)
        self.assertIn("test/rendering/render_smoke_test.cpp", timings)
        self.assertTrue((ROOT / "test/rendering/render_smoke_test.cpp").is_file())
        # The #1806 numbers: 684 s of scans and a 74 s compile leave 441 s of 1200.
        self.assertGreaterEqual(timings["test/rendering/render_smoke_test.cpp"], 441)
        entry = {"file": ROOT / "test/rendering/render_smoke_test.cpp"}
        self.assertEqual(list(tus.tidy_unjudged(ROOT, [entry], timings, 1200 - 684 - 74)), [0])

    def test_ci_budget_kills_a_hung_tool_at_the_deadline(self):
        clock = self.fake_clock()
        timeouts = []
        def hang(command, **kwargs):
            timeouts.append(kwargs["timeout"])
            raise subprocess.TimeoutExpired(command, kwargs["timeout"])
        self.addCleanup(setattr, tus, "_ACTIVE_BUDGET", None)
        with patch.object(tus._DEPS, "run_process", side_effect=hang):
            tus._ACTIVE_BUDGET = None
            with self.assertRaises(subprocess.TimeoutExpired):
                EXECUTE(["tool"], self.root)
            self.assertEqual(timeouts, [1800])
            tus._ACTIVE_BUDGET = tus.CiBudget(100, clock.now)
            clock.now += 40
            with self.assertRaisesRegex(tus.BudgetExceeded, "exhausted while running tool"):
                EXECUTE(["tool"], self.root)
            self.assertEqual(timeouts[1], 60)
            clock.now += 61
            with self.assertRaisesRegex(tus.BudgetExceeded, "before starting tool"):
                EXECUTE(["tool"], self.root)
            self.assertEqual(len(timeouts), 2)

    def probe_result(self):
        return subprocess.CompletedProcess(
            [], 0, "", '#include <...> search starts here:\n/usr/include\nEnd of search list.\n')

    def test_compiler_header_probe_is_bounded_by_the_time_budget(self):
        clock = self.fake_clock()
        timeouts = []
        def probe(command, **kwargs):
            timeouts.append(kwargs["timeout"])
            raise subprocess.TimeoutExpired(command, kwargs["timeout"])
        tus._compiler_header_roots.cache_clear()
        self.addCleanup(tus._compiler_header_roots.cache_clear)
        self.addCleanup(setattr, tus, "_ACTIVE_BUDGET", None)
        with patch.object(tus._DEPS, "run_process", side_effect=probe):
            tus._ACTIVE_BUDGET = None
            with self.assertRaisesRegex(tus.SelectionError, "cannot query compiler header search paths"):
                tus._compiler_header_roots(("g++",), self.root, ())
            self.assertEqual(timeouts, [1800])
            tus._ACTIVE_BUDGET = tus.CiBudget(100, clock.now)
            clock.now += 40
            with self.assertRaisesRegex(tus.BudgetExceeded, "exhausted while running g"):
                tus._compiler_header_roots(("g++",), self.root, ())
            self.assertEqual(timeouts[1], 60)
            clock.now += 61
            with self.assertRaisesRegex(tus.BudgetExceeded, "before starting g"):
                tus._compiler_header_roots(("g++",), self.root, ())
            self.assertEqual(len(timeouts), 2)

    def test_compiler_header_probe_budget_overrun_ends_ci_with_the_named_result(self):
        clang = self.budget_databases()
        clock = self.fake_clock()
        timeouts = []
        def probe(command, **kwargs):
            timeouts.append(kwargs["timeout"])
            clock.now += 10
            if kwargs["timeout"] < 1800:
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])
            return self.probe_result()
        tus._compiler_header_roots.cache_clear()
        self.addCleanup(tus._compiler_header_roots.cache_clear)
        real = lambda arguments, directory: tus._compiler_header_roots(("g++",), directory, ())
        with patch.object(tus, "compiler_header_roots", side_effect=real), \
                patch.object(tus._DEPS, "run_process", side_effect=probe):
            code = self.run_ci(full_selection=True, clang_build_dir=clang, time_budget_seconds=100)
        self.assertEqual(code, 3)
        self.assertEqual(self.ci_evidence()["status"], "budget_exceeded")
        self.assertTrue(timeouts)
        self.assertLessEqual(max(timeouts), 100)

    def test_read_database_keeps_a_budget_overrun_during_admission(self):
        failure = tus.BudgetExceeded("time budget of 100s exhausted while running g++")
        with patch.object(tus, "validate_textual_includes", side_effect=failure):
            with self.assertRaises(tus.BudgetExceeded):
                self.entries()
        with patch.object(tus, "validate_textual_includes", side_effect=ValueError("bad include")):
            with self.assertRaises(tus.SelectionError) as caught:
                self.entries()
        self.assertNotIsInstance(caught.exception, tus.BudgetExceeded)

    def test_ci_time_budget_options_reject_values_that_never_expire(self):
        base = ["ci", "--root", str(self.root), "--build-dir", str(self.build),
                "--clang-build-dir", str(self.build)]
        for option in ("--time-budget-seconds", "--job-started-epoch"):
            for bad in ("nan", "NaN", "inf", "-inf", "1e999", "0", "-5", "", "soon"):
                with self.subTest(option=option, value=bad), \
                        patch.object(tus, "ci_checks", return_value=0) as ci, \
                        redirect_stderr(io.StringIO()) as error:
                    with self.assertRaises(SystemExit) as caught:
                        tus.main([*base, option, bad])
                ci.assert_not_called()
                self.assertEqual(caught.exception.code, 2)
                self.assertIn(option, error.getvalue())
            with self.subTest(option=option, value="good"), \
                    patch.object(tus, "ci_checks", return_value=0) as ci:
                self.assertEqual(tus.main([*base, option, "7.5"]), 0)
                self.assertEqual(getattr(ci.call_args.args[0], option[2:].replace("-", "_")), 7.5)

    def test_ci_budget_accounts_for_the_job_time_already_used(self):
        setup_deadline = tus.CI_JOB_TIMEOUT_SECONDS - tus.CI_JOB_RESERVE_SECONDS
        now = 1_700_000_000.0
        for elapsed, expected in ((0, tus.CI_TIME_BUDGET_SECONDS),
                                  (300, tus.CI_TIME_BUDGET_SECONDS),
                                  (setup_deadline - 900, 900),
                                  (setup_deadline - 60, 60)):
            with self.subTest(elapsed=elapsed), patch.object(tus.time, "time", return_value=now):
                self.assertEqual(self.run_ci(full_selection=True, job_started_epoch=now - elapsed), 0)
                self.assertEqual(self.ci_evidence()["progress"]["budget_seconds"], expected)
                self.assertIn(f"time budget {expected:g}s", self.ci_log)
        # No timestamp keeps the standalone behaviour.
        self.assertEqual(self.run_ci(full_selection=True), 0)
        self.assertEqual(self.ci_evidence()["progress"]["budget_seconds"], tus.CI_TIME_BUDGET_SECONDS)

    def test_ci_budget_stops_with_the_named_result_when_setup_used_the_job(self):
        now = 1_700_000_000.0
        used = tus.CI_JOB_TIMEOUT_SECONDS - tus.CI_JOB_RESERVE_SECONDS
        for elapsed in (used, used + 600, 10 * tus.CI_JOB_TIMEOUT_SECONDS):
            self.commands.clear()
            with self.subTest(elapsed=elapsed), patch.object(tus.time, "time", return_value=now):
                self.assertEqual(self.run_ci(full_selection=True, job_started_epoch=now - elapsed), 3)
                report = self.ci_evidence()
                self.assertEqual(report["status"], "budget_exceeded")
                self.assertIn("setup used the time left", report["reason"])
                self.assertEqual(self.commands, [])
        # A job start in the future (clock step) never extends the budget.
        with patch.object(tus.time, "time", return_value=now):
            self.assertEqual(self.run_ci(full_selection=True, job_started_epoch=now + 500), 0)
        self.assertEqual(self.ci_evidence()["progress"]["budget_seconds"], tus.CI_TIME_BUDGET_SECONDS)

    def test_ci_budget_reduced_by_setup_time_cuts_the_replay_short(self):
        clang = self.budget_databases(clang_variants=2)
        clock = self.fake_clock()
        now = 1_700_000_000.0
        elapsed = tus.CI_JOB_TIMEOUT_SECONDS - tus.CI_JOB_RESERVE_SECONDS - 100
        slow = self.slow_execute(clock, lambda command: command[0] == "ccache", 60)
        with patch.object(tus, "execute", side_effect=slow), patch.object(tus.time, "time", return_value=now):
            code = self.run_ci(full_selection=True, clang_build_dir=clang, jobs=1,
                               job_started_epoch=now - elapsed)
        self.assertEqual(code, 3)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "budget_exceeded")
        self.assertIn("time budget of 100s exhausted during compile", report["reason"])

    def test_ci_empty_selection_falls_back_without_scanning_a_deferred_tree(self):
        clang = self.budget_databases()
        with patch.object(tus, "CI_REPLAY_VARIANT_BUDGET", 1):
            self.assertEqual(self.run_ci([], clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "deferred")
        self.assertEqual(report["selection_reason"], "no changed paths; falling back to full selection")
        self.assertFalse(any("-M" in c for c, _ in self.commands))
        for label in ("gcc", "clang"):
            self.assertTrue(report[label + "_selection"]["scan_skipped"])
            self.assertEqual(report[label + "_selection"]["scan_variants"], 0)
        self.assertIn("falling back to full selection", self.ci_log)
        self.assertIn("scan_skipped=True", self.ci_log)

    def test_ci_full_selection_scans_when_a_changed_source_needs_proof_or_replay_runs(self):
        clang = self.budget_databases()
        dormant = self.src / "dormant.cpp"
        dormant.write_text("// unconfigured input\n", encoding="utf-8")
        with patch.object(tus, "CI_REPLAY_VARIANT_BUDGET", 1):
            self.assertEqual(self.run_ci([dormant], full_selection=True, clang_build_dir=clang,
                                         tracked=[self.a, dormant]), 1)
        self.assertTrue(any("-M" in c for c, _ in self.commands))
        self.assertIn("missing compile database entry", self.ci_evidence()["error"])
        self.commands.clear()
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
        self.assertEqual(self.ci_evidence()["gcc_selection"]["scan_variants"], 3)

    def test_ci_full_selection_forced_by_ci_files_defers_without_scanning(self):
        # #2999: a CI input next to native changes selected every unit, then
        # spent the whole budget scanning a tree it was going to defer.
        clang = self.budget_databases()
        workflow = self.root / ".github/workflows/ci.yml"
        with patch.object(tus, "CI_REPLAY_VARIANT_BUDGET", 1):
            self.assertEqual(self.run_ci([workflow, self.header, self.a], clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "deferred")
        self.assertEqual(report["selected_count"], 6)
        self.assertFalse(any("-M" in c or "-c" in c or "-p" in c for c, _ in self.commands))
        for text in ("This job compiled and linted none of them.",
                     "Every unit selected because of: .github/workflows/ci.yml.",
                     "Dependency scans skipped"):
            self.assertIn(text, report["reason"])
        self.assertIn("because of: .github/workflows/ci.yml", self.ci_log)

    def test_ci_suites_and_other_workflows_select_no_unit_and_say_so(self):
        clang = self.budget_databases()
        inert = [self.root / name for name in (
            ".github/workflows/release.yml", "tools/ci/test_tidy_shard.py",
            "tools/gates/test_server_discovery.py")]
        self.assertEqual(self.run_ci(inert, clang_build_dir=clang), 0)
        report = self.ci_evidence()
        self.assertEqual(report["status"], "No native work selected.")
        self.assertEqual(report["selected_count"], 0)
        self.assertFalse(any("-M" in c or "-c" in c or "-p" in c for c, _ in self.commands))
        for path in inert:
            self.assertIn(path.relative_to(self.root).as_posix(), report["selection_explanation"])
        for name in (".github/workflows/ci.yml", "tools/ci/changed_tus.py", "tools/ci/ci_paths.py",
                     "scripts/tidy.sh", ".clang-tidy", "tools/assets/test_matlib.py",
                     "test/CMakeLists.txt"):
            self.assertTrue(tus.requires_full_selection(Path(name)), name)

    def test_ci_logs_selection_count_first_entries_and_route_disagreement(self):
        clang = self.budget_databases(clang_variants=2)
        self.assertEqual(self.run_ci(full_selection=True, clang_build_dir=clang), 0)
        self.assertIn("selected 5 command variants (gcc 3, clang 2); replay budget 5; first entries: "
                      "gcc:src/a with spaces.cpp", self.ci_log)
        self.assertIn("full selection requested by the route step", self.ci_log)
        self.assertIn("route step always reports selected []", self.ci_log)
        for unit in ("compile 3/3", "tidy 2/2", "scan-gcc 3/3", "scan-clang 2/2"):
            self.assertIn(unit + " finished", self.ci_log)
        report = self.ci_evidence()
        self.assertEqual(report["progress"]["phases"]["tidy"], {"total": 2, "finished": 2})
        self.assertIn("full selection requested", report["selection_reason"])

    def test_ci_route_summary_explains_why_selected_is_empty(self):
        args = self.ci_args(output=self.root / "route.txt")
        with patch.object(tus, "changed_paths", return_value={self.a}), redirect_stdout(io.StringIO()):
            self.assertEqual(tus.ci_route(args, self.root), 0)
        summary = args.summary_file.read_text(encoding="utf-8")
        self.assertIn('"selected": []', summary)
        self.assertIn("never selects translation units", summary)

    def test_ci_time_budget_stays_safely_below_the_fast_job_timeout(self):
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        job = workflow.split("\n  fast-compile:\n", 1)[1].split("\n  tidy-shard:\n", 1)[0]
        minutes = int(re.search(r"^    timeout-minutes: (\d+)$", job, re.M).group(1))
        # The command derives its deadline from the job timeout, so the two cannot drift.
        self.assertEqual(tus.CI_JOB_TIMEOUT_SECONDS, minutes * 60)
        self.assertLess(tus.CI_JOB_RESERVE_SECONDS, tus.CI_TIME_BUDGET_SECONDS)
        self.assertLessEqual(tus.CI_TIME_BUDGET_SECONDS + tus.CI_JOB_RESERVE_SECONDS, minutes * 60)
        # The job start is recorded before checkout and handed to the replay command.
        record = job.index('echo "CI_JOB_STARTED_EPOCH=$(date +%s)" >> "$GITHUB_ENV"')
        self.assertLess(record, job.index("uses: actions/checkout@"))
        replay = job[job.index("changed_tus.py ci "):]
        self.assertIn('--job-started-epoch "$CI_JOB_STARTED_EPOCH"', replay.split("- name:", 1)[0])
        with patch.object(tus, "ci_checks", return_value=0) as ci:
            self.assertEqual(tus.main(["ci", "--root", str(self.root), "--build-dir", str(self.build),
                                       "--clang-build-dir", str(self.build)]), 0)
            self.assertEqual(ci.call_args.args[0].time_budget_seconds, tus.CI_TIME_BUDGET_SECONDS)
            self.assertIsNone(ci.call_args.args[0].job_started_epoch)
            tus.main(["ci", "--root", str(self.root), "--build-dir", str(self.build),
                      "--clang-build-dir", str(self.build), "--time-budget-seconds", "7"])
            self.assertEqual(ci.call_args.args[0].time_budget_seconds, 7)

    def test_ci_missing_cross_compiler_tu_and_malformed_db_fail_before_compile(self):
        entries = self.entries()
        with patch.object(tus, "read_database", side_effect=[entries, entries[:1]]), \
                patch.object(tus, "select", side_effect=[(entries, {}), (entries[:1], {})]):
            self.assertEqual(self.run_ci(), 1)
        self.assertIn("selected TU missing", (self.root / "summary.md").read_text(encoding="utf-8"))
        self.assertEqual(self.commands, [])
        for flag in ("-Xclang", "@response", "-include-pch"):
            self.raw[0] = self.raw_entry(self.a, [flag])
            self.save_db()
            self.assertEqual(self.run_ci(), 1)
            self.assertEqual(self.commands, [])

    def test_ci_failed_scan_compile_and_tidy_fail_and_cleanup(self):
        for stage in ("scan", "compile", "tidy"):
            self.commands.clear()
            def fail(command, directory, check=True):
                if ((stage == "scan" and "-M" in command)
                        or (stage == "compile" and command[0] == "ccache")
                        or (stage == "tidy" and ("-p" in command or "--files0-from" in command))):
                    raise tus.SelectionError("mock " + stage + " failure")
                return self.fake_execute(command, directory, check)
            with self.subTest(stage=stage), patch.object(tus, "execute", side_effect=fail):
                self.assertEqual(self.run_ci([self.header]), 1)
                self.assertIn("mock " + stage + " failure", (self.root / "summary.md").read_text(encoding="utf-8"))
                self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])
                if stage == "scan":
                    self.assertFalse(any(c[0] == "ccache" for c, _ in self.commands))

    def test_ci_cache_key_covers_profile_identity_config_and_resolved_build_content(self):
        policy = self.root / "CMakeLists.txt"
        pin = self.root / "vendor/CMakeLists.txt"
        pin.parent.mkdir()
        pin.write_text("dependency revision one", encoding="utf-8")
        entries = self.entries()
        entries[0]["arguments"].append(self.cmake_policy_marker())
        helper = self.root / "tools/ci/check_tidy_suppressions.py"
        helper.parent.mkdir(parents=True, exist_ok=True)
        helper.touch()
        tracked = [policy, pin, helper]
        key = tus.ci_cache_key(self.root, entries, tracked)
        self.assertTrue(key.startswith("fast-compile-msvc-approx-"))
        self.assertEqual(key, tus.ci_cache_key(self.root, entries, list(reversed(tracked))))
        helper.write_text("# updated header policy", encoding="utf-8")
        self.assertNotEqual(key, tus.ci_cache_key(self.root, entries, tracked))
        helper.write_text("", encoding="utf-8")
        pin.write_text("dependency revision two", encoding="utf-8")
        self.assertNotEqual(key, tus.ci_cache_key(self.root, entries, tracked))
        pin.write_text("dependency revision one", encoding="utf-8")
        for field, value in (("arguments", entries[0]["arguments"] + ["-DNEW_CONFIG"]),
                             ("directory", self.src)):
            variant = dict(entries[0], **{field: value})
            self.assertNotEqual(key, tus.ci_cache_key(self.root, [variant, entries[1]], tracked))
        with patch.object(tus, "profile_flags", return_value=["-Wshadow"]):
            self.assertNotEqual(key, tus.ci_cache_key(self.root, entries, tracked))
        with patch.object(tus, "execute", return_value=subprocess.CompletedProcess([], 0, "compiler v2", "")):
            self.assertNotEqual(key, tus.ci_cache_key(self.root, entries, tracked))

    def test_ci_bounds_full_selection_namespace_restoration_and_missing_tu(self):
        for jobs in (0, 5):
            self.assertEqual(self.run_ci(jobs=jobs), 1)
        for directory in ("build_dir", "clang_build_dir"):
            self.assertEqual(self.run_ci(**{directory: None}), 1)
        self.assertEqual(self.commands, [])
        with patch.dict(os.environ, {"CCACHE_NAMESPACE": "prior"}):
            self.assertEqual(self.run_ci(full_selection=True), 0)
            self.assertEqual(os.environ["CCACHE_NAMESPACE"], "prior")
        self.assertEqual(len([c for c, _ in self.commands if c[0] == "ccache"]), 2)
        for changed in ([], tus.SelectionError("unknown history")):
            self.commands.clear()
            self.assertEqual(self.run_ci(changed, full_selection=True), 0)
            self.assertEqual(len([c for c, _ in self.commands if c[0] == "ccache"]), 2)
        self.commands.clear()
        self.assertEqual(self.run_ci(tus.SelectionError("unknown history")), 1)
        self.assertEqual(self.commands, [])
        new = self.src / "new.cpp"
        new.write_text("new", encoding="utf-8")
        self.assertEqual(self.run_ci([new]), 1)
        self.assertIn("missing compile database", (self.root / "summary.md").read_text(encoding="utf-8"))
        self.assertEqual(self.run_ci([new], full_selection=True), 1)

    def test_ci_cli_dispatch_and_calibration_refusal(self):
        with patch.object(tus, "ci_route", return_value=0) as route:
            self.assertEqual(tus.main(["route", "--root", str(self.root)]), 0)
            self.assertEqual(route.call_args.args[1], self.root)
        with patch.object(tus, "ci_checks", return_value=1) as ci:
            self.assertEqual(tus.main(["ci", "--root", str(self.root), "--build-dir", str(self.build),
                                       "--clang-build-dir", str(self.build), "--full-selection",
                                       "--evidence-file", str(self.root / "evidence.json")]), 1)
            self.assertTrue(ci.call_args.args[0].full_selection)
            self.assertEqual(ci.call_args.args[0].evidence_file, self.root / "evidence.json")
        for command in ("route", "ci"):
            for option in ("--warning-baseline", "--write-warning-baseline", "--conversion-clean-prefix"):
                with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                    tus.main([command, option, "scratch/baseline"])
                self.assertEqual(error.exception.code, 2)
        self.assertEqual(self.commands, [])

    def test_ci_missing_tools_empty_database_and_symlink_scratch_fail_visibly(self):
        for tools in (("ccache",), ("clang-tidy-18", "clang-tidy")):
            self.assertEqual(self.run_ci(missing_tools=tools), 1)
            self.assertIn("not found", (self.root / "summary.md").read_text(encoding="utf-8"))
            self.assertEqual(list((self.root / "scratch").glob("fast-checks-*")), [])
        with patch.object(tus, "read_database", return_value=[]):
            self.assertEqual(self.run_ci(), 1)
        self.assertIn("empty gcc", (self.root / "summary.md").read_text(encoding="utf-8"))
        # Exercise the refusal on every host, including hosts without symlink
        # privileges. Actual resolved-path behavior is covered by the selector.
        original_is_symlink = Path.is_symlink
        def is_symlink(path):
            return same_path(path, self.root / "scratch") or original_is_symlink(path)
        before = {p: p.read_bytes() for p in self.src.iterdir()}
        with patch.object(Path, "is_symlink", is_symlink):
            self.assertEqual(self.run_ci(), 1)
        self.assertIn("scratch escapes", (self.root / "summary.md").read_text(encoding="utf-8"))
        self.assertEqual({p: p.read_bytes() for p in self.src.iterdir()}, before)

    def test_ci_reports_unconfigured_sources_and_failure_does_not_validate_them(self):
        dormant = self.src / "DormantBackend.cpp"
        dormant.write_text("optional source", encoding="utf-8")
        self.assertEqual(self.run_ci(tracked=[self.a, dormant]), 0)
        summary = (self.root / "summary.md").read_text(encoding="utf-8")
        self.assertIn("gcc_unconfigured_sources", summary)
        self.assertIn("clang_unconfigured_sources", summary)
        self.assertIn("src/DormantBackend.cpp", summary)
        self.commands.clear()
        self.assertEqual(self.run_ci([dormant], tracked=[self.a, dormant]), 1)
        self.assertEqual(len(self.commands), 4)
        self.assertTrue(all("-M" in command for command, _ in self.commands))

    def test_ci_summary_escapes_unusual_filenames(self):
        summary = self.root / "safe-summary.md"
        stream = io.StringIO()
        with redirect_stdout(stream):
            tus.publish_ci_summary(summary, {"status": "failed", "file": "src/<tag>&name\n.cpp",
                                            "command_variants": {"gcc": [
                                                {"file": "src/a.cpp", "directory": "/checkout",
                                                 "arguments": ["g++", "-DVARIANT_A"]},
                                                {"file": "src/a.cpp", "directory": "/checkout",
                                                 "arguments": ["g++", "-DVARIANT_B"]}]}})
        self.assertIn("&lt;tag&gt;&amp;name", summary.read_text(encoding="utf-8"))
        self.assertNotIn("<tag>", summary.read_text(encoding="utf-8"))
        self.assertEqual(json.loads(stream.getvalue())["file"], "src/<tag>&name\n.cpp")
        self.assertEqual(summary.read_text(encoding="utf-8").count("command_sha256"), 2)
        self.assertNotIn("-DVARIANT", summary.read_text(encoding="utf-8"))
        logged = json.loads(stream.getvalue())["command_variants"]["gcc"]
        self.assertNotEqual(logged[0]["arguments"], logged[1]["arguments"])
        self.assertIn("-DVARIANT_A", stream.getvalue())


class BaseRefProcessTests(unittest.TestCase):
    def test_option_like_ref_is_refused_instead_of_selecting_head(self):
        # Without Git's option terminator, --octopus HEAD succeeds and would
        # silently report no work despite naming no base ref at all.
        with tempfile.TemporaryDirectory(prefix="selector invalid ref ") as temporary:
            build = Path(temporary).resolve()
            (build / "compile_commands.json").write_text("[]", encoding="utf-8")
            for command in ("compile", "tidy"):
                for options in ([], ["--base-ref=--octopus"]):
                    with self.subTest(command=command, options=options):
                        environment = {name: value for name, value in os.environ.items()
                                       if not name.startswith("GIT_")}
                        environment["LUMINUMBRA_BASE_REF"] = "--octopus"
                        result = subprocess.run(
                            [sys.executable, "-I", "-B", str(ROOT / "tools/ci/changed_tus.py"),
                             command, "--root", str(ROOT), "--build-dir", str(build),
                             "--no-worktree", "--no-include-untracked", *options],
                            env=environment, capture_output=True, text=True, encoding="utf-8", check=False)
                        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                        self.assertIn(str(["git", "merge-base", "--", "--octopus", "HEAD"]), result.stderr)
                        self.assertEqual(result.stdout, "")

    def test_direct_selector_accepts_local_head_without_native_work(self):
        with tempfile.TemporaryDirectory(prefix="selector database ") as temporary:
            build = Path(temporary).resolve()
            (build / "compile_commands.json").write_text("[]", encoding="utf-8")
            for command in ("compile", "tidy"):
                for value, options in (("HEAD", []), ("unavailable-base", ["--base-ref", "HEAD"])):
                    with self.subTest(command=command, environment=value):
                        environment = {name: value for name, value in os.environ.items()
                                       if not name.startswith("GIT_")}
                        environment["LUMINUMBRA_BASE_REF"] = value
                        result = subprocess.run(
                            [sys.executable, "-I", "-B", str(ROOT / "tools/ci/changed_tus.py"),
                             command, "--root", str(ROOT), "--build-dir", str(build),
                             "--no-worktree", "--no-include-untracked", *options],
                            env=environment, capture_output=True, text=True, encoding="utf-8", check=False)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        report = json.loads(result.stdout.splitlines()[0])
                        self.assertEqual(report["selected"], [])
                        self.assertEqual(report["scan_variants"], 0)
                        self.assertIn("No native work selected.", result.stdout)

    def test_direct_selector_resolves_environment_and_cli_refs_through_git(self):
        # An empty repository makes every ref unavailable. The real Git error
        # identifies the chosen ref before any database read or native work.
        # No mocks cross the selector's process boundary.
        with tempfile.TemporaryDirectory(prefix="selector refs ") as temporary:
            root = Path(temporary).resolve()
            environment = dict(os.environ)
            for name in list(environment):
                if name.startswith("GIT_") or name == "LUMINUMBRA_BASE_REF":
                    del environment[name]
            subprocess.run(["git", "init", "--quiet", "--template=", str(root)],
                           env=environment, check=True, capture_output=True)
            before = {path.relative_to(root): path.read_bytes()
                      for path in root.rglob("*") if path.is_file()}
            cases = (
                (None, None, "origin/devel"),
                ("", None, "origin/devel"),
                ("refs/heads/local-selector-base", None, "refs/heads/local-selector-base"),
                ("0", None, "0"),
                (" ", None, " "),
                (None, "explicit-base", "explicit-base"),
                ("", "explicit-base", "explicit-base"),
                ("environment-base", "explicit-base", "explicit-base"),
                ("environment-base", "", ""),
            )
            for command in ("compile", "tidy"):
                for value, explicit, expected in cases:
                    with self.subTest(command=command, environment=value, explicit=explicit):
                        child_environment = dict(environment)
                        if value is not None:
                            child_environment["LUMINUMBRA_BASE_REF"] = value
                        arguments = [sys.executable, "-I", "-B", str(ROOT / "tools/ci/changed_tus.py"),
                                     command, "--root", str(root), "--build-dir", "absent-database"]
                        if explicit is not None:
                            arguments += ["--base-ref", explicit]
                        result = subprocess.run(arguments, cwd=root, env=child_environment,
                                                capture_output=True, text=True, encoding="utf-8", check=False)
                        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                        self.assertIn(str(["git", "merge-base", "--", expected, "HEAD"]), result.stderr)
                        self.assertEqual(result.stdout, "")
                        self.assertNotIn("compile_commands.json", result.stderr)
                        self.assertEqual(before, {path.relative_to(root): path.read_bytes()
                                                  for path in root.rglob("*") if path.is_file()})

    def test_imported_selector_reads_environment_at_each_invocation(self):
        with tempfile.TemporaryDirectory(prefix="selector defaults ") as temporary:
            root = Path(temporary).resolve()
            (root / "compile_commands.json").write_text("[]", encoding="utf-8")
            for command in ("compile", "tidy"):
                for value in ("local-base", "", None, "0"):
                    with self.subTest(command=command, environment=value), patch.dict(os.environ):
                        os.environ.pop("LUMINUMBRA_BASE_REF", None)
                        if value is not None:
                            os.environ["LUMINUMBRA_BASE_REF"] = value
                        with patch.object(tus, "changed_paths", return_value=set()) as changed, \
                                redirect_stdout(io.StringIO()):
                            self.assertEqual(tus.main([command, "--root", str(root),
                                                       "--build-dir", str(root)]), 0)
                        changed.assert_called_once_with(root, value or "origin/devel", True, True)

    def test_documented_shell_default_matches_direct_selector_contract(self):
        docs = (ROOT / "docs/ci/local-checks.md").read_text(encoding="utf-8")
        self.assertIn('base_ref="${LUMINUMBRA_BASE_REF:-origin/devel}"', docs)
        self.assertIn('an unset or empty variable defaults to `origin/devel`', docs)
        self.assertIn('An explicit `--base-ref`\ntakes priority over the environment', docs)


EXECUTE = tus.execute
COMPILER_HEADER_ROOTS = tus.compiler_header_roots
# The implementation is saved before any setUp patch replaces the entry point.


class ProcessTimeoutTests(unittest.TestCase):
    def test_hostile_locale_parallel_failure_reaps_owned_process_tree(self):
        spec = importlib.util.spec_from_file_location("locale_tree_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        with patch.dict(os.environ, {"LC_ALL": "hostile", "LANG": "hostile", "LANGUAGE": "hostile"}):
            caller = dict(os.environ)
            for driver_exits in (False, True):
                with self.subTest(driver_exits=driver_exits):
                    ready = fixtures.threading.Event()

                    def launch(command, directory):
                        failure = tus.SelectionError("locale command failed")
                        error = fixtures.assert_parallel_failure(
                            self, tus._DEPS, failure, parallel=tus.parallel, ready=ready,
                            slow=lambda: EXECUTE(command, directory))
                        self.assertIs(type(error), tus.SelectionError)
                        self.assertEqual(str(error), str(failure))
                        raise error

                    fixtures.assert_tree_timeout(self, launch, tus.SelectionError,
                                                 driver_exits=driver_exits, ready_event=ready)
            self.assertEqual(dict(os.environ), caller)

    def test_collected_later_failure_cancels_and_reaps_owned_processes(self):
        spec = importlib.util.spec_from_file_location("collected_tree_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        for driver_exits in (False, True):
            with self.subTest(driver_exits=driver_exits):
                ready = fixtures.threading.Event()

                def launch(command, directory):
                    error = fixtures.assert_parallel_failure(
                        self, tus._DEPS, tus.SelectionError("later command failed"),
                        parallel=tus.parallel, ready=ready,
                        slow=lambda: EXECUTE(command, directory))
                    self.assertIs(type(error), tus.SelectionError)
                    self.assertEqual(str(error), "later command failed")
                    raise error

                fixtures.assert_tree_timeout(self, launch, tus.SelectionError,
                                             driver_exits=driver_exits, ready_event=ready)

    def test_collected_failure_holds_slow_slot_until_publication(self):
        spec = importlib.util.spec_from_file_location("publication_tree_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        case = self

        class Observer:
            def __init__(self, failure):
                self.failure = failure
                self.condition = fixtures.threading.Condition()
                self.work0_thread = None
                self.work0_wait = False
                self.queued_completed = False
                self.released = False
                self.caught = []
                self.releases = []
                self.errors = []

            def __enter__(self):
                return self

            def __exit__(self, error_type, error, traceback):
                with self.condition:
                    if error is not None:
                        self.errors.append(error)
                    # Release only this observer's hold; the tree fixture owns rescue.
                    self.released = True
                    self.condition.notify_all()

            def work0_started(self):
                with self.condition:
                    self.work0_thread = fixtures.threading.get_ident()

            def publication_event(self, event):
                observer = self

                class Publication:
                    def set(self):
                        return event.set()

                    def is_set(self):
                        return event.is_set()

                    def wait(self, timeout=None):
                        with observer.condition:
                            if fixtures.threading.get_ident() == observer.work0_thread:
                                observer.work0_wait = True
                                observer.condition.notify_all()
                        return event.wait(timeout)

                return Publication()

            def queued_future(self, future):
                def completed(result):
                    with self.condition:
                        if result.done() and not result.cancelled():
                            self.queued_completed = True
                            self.condition.notify_all()

                future.add_done_callback(completed)

            def failure_caught(self, error, cancelled):
                try:
                    case.assertIs(error, self.failure)
                    case.assertTrue(cancelled.is_set(), "invoke did not cancel before rethrow")
                    case.assertFalse(hasattr(tus._DEPS._PROCESS_CONTEXT, "cancelled"))
                    with self.condition:
                        self.caught.append(error)
                        case.assertTrue(self.condition.wait_for(
                            lambda: self.work0_wait or self.queued_completed or self.released, 5),
                            "neither the slow publication wait nor queued completion was observed")
                        if self.work0_wait:
                            self.releases.append("work0_wait")
                        elif self.queued_completed:
                            self.releases.append("queued_completion")
                        else:
                            case.fail("observer was released during cleanup")
                except BaseException as error:
                    with self.condition:
                        self.errors.append(error)
                    raise
                finally:
                    with self.condition:
                        self.released = True
                        self.condition.notify_all()

        for driver_exits in (False, True):
            with self.subTest(driver_exits=driver_exits):
                ready = fixtures.threading.Event()
                failure = tus.SelectionError("later command failed")
                with Observer(failure) as observer:
                    def launch(command, directory):
                        error = fixtures.assert_parallel_failure(
                            self, tus._DEPS, failure, parallel=tus.parallel, ready=ready,
                            slow=lambda: EXECUTE(command, directory), observer=observer)
                        self.assertIs(type(error), tus.SelectionError)
                        self.assertEqual(str(error), "later command failed")
                        raise error

                    fixtures.assert_tree_timeout(self, launch, tus.SelectionError,
                                                 driver_exits=driver_exits, ready_event=ready)
                    self.assertEqual(observer.errors, [])
                    self.assertEqual(observer.caught, [failure])
                    self.assertEqual(observer.releases, ["work0_wait"])
                    self.assertTrue(observer.work0_wait)
                    self.assertFalse(observer.queued_completed)

    def test_collected_parallel_refusals_cancel_before_publication_and_preserve_diagnostics(self):
        spec = importlib.util.spec_from_file_location("parallel_failure_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        error = fixtures.assert_parallel_failure(
            self, tus._DEPS, PermissionError("unreadable command"), parallel=tus.parallel,
            active_error=ValueError("partial dependency output"))
        self.assertIs(type(error), tus.SelectionError)
        self.assertEqual(str(error), "unreadable command\npartial dependency output")

    def test_unexpected_parallel_error_is_not_wrapped_as_selection_refusal(self):
        spec = importlib.util.spec_from_file_location("unexpected_failure_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        failure = RuntimeError("cleanup failed")
        self.assertIs(fixtures.assert_parallel_failure(
            self, tus._DEPS, ValueError("dependency refusal"), parallel=tus.parallel,
            active_error=failure), failure)

    def test_parallel_interrupt_cancels_queue_and_reaps_descendants(self):
        spec = importlib.util.spec_from_file_location("tree_interrupt_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        visited = []

        def launch(command, directory):
            def work(index):
                visited.append(index)
                if index == 0:
                    return EXECUTE(command, directory)
            tus.parallel(work, range(8), 1)

        fixtures.assert_tree_timeout(self, launch, KeyboardInterrupt, interrupt=True)
        self.assertEqual(visited, [0])

    def test_replay_and_probe_timeout_terminate_grandchildren(self):
        spec = importlib.util.spec_from_file_location("tree_timeout_tests", ROOT / "tools/ci/test_tidy_cache.py")
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)

        def probe_timeout(command, directory):
            run_process = tus._DEPS.run_process

            def run_probe(probe, **kwargs):
                # Keep the compiler-facing argv valid on every platform; the
                # real Python process is only the timed tool implementation.
                self.assertEqual(probe, ["clang++", "-E", "-v", "-x", "c++", "-"])
                return run_process(command, **kwargs)

            tus._compiler_header_roots.cache_clear()
            with patch.object(tus._DEPS, "run_process", side_effect=run_probe):
                with self.assertRaises(tus.SelectionError) as raised:
                    COMPILER_HEADER_ROOTS(["clang++", str(directory / "unit.cpp")], directory)
            # An unrelated refusal must never count as exercising the timeout.
            self.assertIsInstance(raised.exception.__cause__, subprocess.TimeoutExpired)
            raise raised.exception

        actions = (
            (lambda command, directory: EXECUTE(command, directory), subprocess.TimeoutExpired),
            (probe_timeout, tus.SelectionError),
        )
        for launch, error_type in actions:
            with self.subTest(error_type=error_type):
                fixtures.assert_tree_timeout(self, launch, error_type)


class WindowsSearchPathTests(unittest.TestCase):
    class SearchPath(PureWindowsPath):
        def resolve(self):
            # Model the handle-based short-name expansion at the OS boundary.
            parts = ["Header Directory" if part.casefold() == "header~1" else part
                     for part in self.parts]
            return type(self)(ntpath.normpath(str(type(self)(*parts))))

    def test_equivalent_windows_roots_reuse_scan_and_keep_invalidation(self):
        root = self.SearchPath(r"C:\Header Directory")
        variants = [root, self.SearchPath("c:/header directory/"),
                    self.SearchPath(r"C:\HEADER~1"),
                    self.SearchPath(r"c:\HEADER~1\nested\..")]
        tick = 10_000_000_000
        stamp = [1, 1, stat.S_IFDIR, 0, tick, tick]
        files = []
        with patch.object(tus.os, "name", "nt"), \
                patch.object(tus, "Path", self.SearchPath), \
                patch.object(tus, "_PCH_SEARCH_CACHE", {}), \
                patch.object(tus.time, "time_ns", return_value=tick + 2_000_000_000), \
                patch.object(tus, "directory_stamp", side_effect=lambda path: tuple(stamp)) as stamps, \
                patch.object(tus, "directory_entries", side_effect=lambda *args: tuple(
                    (name, stat.S_IFREG, 1, 2) for name in files)), \
                patch.object(tus, "walk_header_directories", side_effect=lambda *args, **kwargs:
                             iter([(str(root), [], list(files))])) as walk:
            compilers = (r"C:\Toolchain\G++.EXE", "c:/toolchain/g++.exe",
                         r"c:\TOOLCHAIN\.\g++.exe", r"C:\Toolchain\bin\..\g++.exe")
            for compiler, variant in zip(compilers, variants):
                tus.check_pch_search_roots(compiler, {variant, root})
            self.assertEqual(walk.call_count, 1)
            self.assertEqual(len(tus._PCH_SEARCH_CACHE), 1)
            self.assertTrue(all(call.args[0] == root for call in stamps.call_args_list))
            files.append("header.hpp.gch")
            stamp[4] += 1
            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                tus.check_pch_search_roots(compilers[-1], {variants[-1]})
            self.assertEqual(walk.call_count, 2)
            with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                tus.check_pch_search_roots(compilers[1], {variants[1]})
            self.assertEqual(walk.call_count, 2)

    def test_equivalent_windows_probe_directories_reuse_search_list(self):
        result = subprocess.CompletedProcess([], 0, "", '#include <...> search starts here:\r\n '
            'C:/Header Directory\r\nEnd of search list.\r\n')
        tus._compiler_header_roots.cache_clear()
        with patch.object(tus.os, "name", "nt"), \
                patch.object(tus, "Path", self.SearchPath), \
                patch.object(tus._DEPS, "run_process", return_value=result) as probe:
            for directory in (r"C:\Header Directory", "c:/header directory", r"C:\HEADER~1"):
                roots = COMPILER_HEADER_ROOTS(["g++.exe", r"C:\changed_tus\unit.cpp"],
                                             self.SearchPath(directory))
                self.assertEqual(roots, (self.SearchPath(r"C:\Header Directory"),))
            self.assertEqual(probe.call_count, 1)

    def test_unresolvable_root_refuses_and_empty_roots_do_not_walk(self):
        with patch.object(tus, "_PCH_SEARCH_CACHE", {}), \
                patch.object(tus, "walk_header_directories") as walk:
            tus.check_pch_search_roots("g++", set())
            with patch.object(Path, "resolve", side_effect=PermissionError("unreadable root")), \
                    self.assertRaisesRegex(tus.SelectionError, "cannot check binary PCH search directory"):
                tus.check_pch_search_roots("g++", {Path("headers")})
            walk.assert_not_called()

    def test_posix_compiler_case_remains_distinct(self):
        with patch.object(tus.os, "name", "posix"), \
                patch.object(tus, "_PCH_SEARCH_CACHE", {}) as cache:
            for compiler in ("G++", "g++"):
                tus.check_pch_search_roots(compiler, set())
            self.assertEqual(len(cache), 2)


class PchEntryIdentityTests(unittest.TestCase):
    def setUp(self):
        self.root = Path("virtual headers").absolute()
        self.child = self.root / "generated"
        self.binary = self.child / "header.hpp.gch"
        self.tick = 10_000_000_000
        self.nodes = {self.root: (stat.S_IFDIR, 1, 1)}
        # Keep stamps fixed to isolate entry identity from timestamp detection.
        stamp = (1, 1, stat.S_IFDIR, 0, self.tick, self.tick)

        def names(path):
            return sorted(node.name for node in self.nodes if same_path(node.parent, path))

        def walk(path, **kwargs):
            children, files = [], []
            for name in names(path):
                kind = self.nodes[path / name][0]
                (children if kind == stat.S_IFDIR else files).append(name)
            yield str(path), children, files
            for name in children:
                yield from walk(path / name, **kwargs)

        def lstat(path):
            path = Path(path)
            if path in self.root.parents:
                kind, device, inode = stat.S_IFDIR, 1, 0
            elif path in self.nodes:
                kind, device, inode = self.nodes[path]
            else:
                raise FileNotFoundError(path)
            # This virtual filesystem isolates entry identity changes from
            # native reparse tags; ancestor probes must use its metadata too.
            return SimpleNamespace(st_mode=kind, st_dev=device, st_ino=inode, st_file_attributes=0)

        patches = [patch.object(tus, "_PCH_SEARCH_CACHE", {}),
                   patch.object(tus, "directory_stamp",
                                side_effect=lambda path: stamp if path in self.nodes
                                and self.nodes[path][0] != stat.S_IFLNK else None),
                   patch.object(tus.os, "listdir", side_effect=names),
                   patch.object(tus.os, "lstat", side_effect=lstat),
                   patch.object(Path, "resolve", autospec=True, side_effect=lambda path: path),
                   patch.object(Path, "is_symlink", autospec=True,
                                side_effect=lambda path: self.nodes[path][0] == stat.S_IFLNK)]
        for mock in patches:
            mock.start()
            self.addCleanup(mock.stop)
        self.walk = patch.object(tus, "walk_header_directories", side_effect=walk).start()
        self.clock = patch.object(tus.time, "time_ns", return_value=self.tick + 500_000_000).start()
        self.addCleanup(patch.stopall)

    def test_file_becoming_directory_with_pch_invalidates_approval(self):
        for compiler in ("g++", "clang++"):
            for replay_delay in (750_000_000, 2_000_000_000):
                with self.subTest(compiler=compiler, replay_delay=replay_delay):
                    tus._PCH_SEARCH_CACHE.clear()
                    self.walk.reset_mock()
                    self.clock.return_value = self.tick + 500_000_000
                    self.nodes = {self.root: (stat.S_IFDIR, 1, 1),
                                  self.child: (stat.S_IFREG, 1, 2)}
                    tus.check_pch_search_roots(compiler, {self.root})
                    self.nodes[self.child] = (stat.S_IFDIR, 1, 2)
                    self.nodes[self.binary] = (stat.S_IFREG, 1, 3)
                    self.clock.return_value = self.tick + replay_delay
                    for _ in range(2):
                        with self.assertRaisesRegex(tus.SelectionError, "binary PCH.*remove"):
                            tus.check_pch_search_roots(compiler, {self.root})
                    self.assertEqual(self.walk.call_count, 2)

    def test_directory_becoming_file_requires_rescan(self):
        for compiler in ("g++", "clang++"):
            for replay_delay in (750_000_000, 2_000_000_000):
                with self.subTest(compiler=compiler, replay_delay=replay_delay):
                    tus._PCH_SEARCH_CACHE.clear()
                    self.walk.reset_mock()
                    self.clock.return_value = self.tick + 500_000_000
                    self.nodes = {self.root: (stat.S_IFDIR, 1, 1),
                                  self.child: (stat.S_IFDIR, 1, 2)}
                    tus.check_pch_search_roots(compiler, {self.root})
                    self.nodes[self.child] = (stat.S_IFREG, 1, 2)
                    self.clock.return_value = self.tick + replay_delay
                    tus.check_pch_search_roots(compiler, {self.root})
                    tus.check_pch_search_roots(compiler, {self.root})
                    self.assertEqual(self.walk.call_count, 2)

    def test_entry_kind_device_and_inode_changes_require_rescan(self):
        replacements = [(stat.S_IFLNK, 1, 2), (stat.S_IFIFO, 1, 2),
                        (stat.S_IFREG, 2, 2), (stat.S_IFREG, 1, 3)]
        for replacement in replacements:
            with self.subTest(replacement=replacement):
                tus._PCH_SEARCH_CACHE.clear()
                self.walk.reset_mock()
                self.clock.return_value = self.tick + 500_000_000
                self.nodes = {self.root: (stat.S_IFDIR, 1, 1),
                              self.child: (stat.S_IFREG, 1, 2)}
                tus.check_pch_search_roots("g++", {self.root})
                self.nodes[self.child] = replacement
                self.clock.return_value = self.tick + 2_000_000_000
                tus.check_pch_search_roots("g++", {self.root})
                self.assertEqual(self.walk.call_count, 2)
                tus.check_pch_search_roots("g++", {self.root})
                self.assertEqual(self.walk.call_count, 2)

    def test_type_change_during_walk_refuses_snapshot(self):
        for kind in (stat.S_IFDIR, stat.S_IFLNK):
            with self.subTest(kind=kind):
                self.nodes[self.child] = (kind, 1, 2)
                self.walk.side_effect = None
                self.walk.return_value = [(str(self.root), [], [self.child.name])]
                stamp = (1, 1, stat.S_IFDIR, 0, self.tick, self.tick)
                with patch.object(tus, "directory_stamp", return_value=stamp), \
                        self.assertRaisesRegex(tus.SelectionError, "entry changed type during scan"):
                    tus.check_pch_search_roots("g++", {self.root})
                self.assertEqual(tus._PCH_SEARCH_CACHE, {})


diagnostic_spec = importlib.util.spec_from_file_location(
    "contract_case_diagnostics", ROOT / "tools/ci/contract_case_diagnostics.py")
diagnostics = importlib.util.module_from_spec(diagnostic_spec)
diagnostic_spec.loader.exec_module(diagnostics)


# Measured launch-heavy and replay groups have separate 30s deadlines. New
# methods in known classes retain complete coverage through the class default.
CHANGED_TUS_CLASS_PARTITIONS = {
    "DependencyIncludesTests": "2",
    "ChangedTranslationUnitsTests": "0",
    "BaseRefProcessTests": "4",
    "ProcessTimeoutTests": "3",
    "WindowsSearchPathTests": "0",
    "PchEntryIdentityTests": "0",
    "ChangedTusPartitionSelectionTests": "0",
}
CHANGED_TUS_CASE_PARTITIONS = {
    "ChangedTranslationUnitsTests.test_ci_publication_failure_overrides_results_and_pending_exceptions": "1",
    "ChangedTranslationUnitsTests.test_ci_tidy_retains_local_replay_and_configuration_admission": "1",
    "ChangedTranslationUnitsTests.test_ci_rejects_reparse_roots_and_builds_before_resolution": "1",
    "ChangedTranslationUnitsTests.test_ci_route_only_proven_docs_python_skip_and_uncertainty_validates": "1",
    "ChangedTranslationUnitsTests.test_ci_non_policy_commands_replay_normal_flags_for_both_drivers": "1",
    "ChangedTranslationUnitsTests.test_ci_policy_marker_uses_definitions_and_refuses_unknown_metadata": "1",
    "ChangedTranslationUnitsTests.test_ci_mixed_policy_variants_of_same_source_are_both_replayed": "1",
    "ChangedTranslationUnitsTests.test_ci_unknown_policy_refuses_before_compilation": "1",
    "ChangedTranslationUnitsTests.test_ci_fatal_profile_adds_categories_without_changing_local_policy": "1",
    "ChangedTranslationUnitsTests.test_ci_enforces_every_category_with_preconfigured_warning_families": "1",
    "ChangedTranslationUnitsTests.test_ci_refuses_group_and_subgroup_demotions_without_changing_local_policy": "1",
    "ChangedTranslationUnitsTests.test_ci_warning_enforcement_refusal_reports_failure_before_compiling": "1",
    "ChangedTranslationUnitsTests.test_ci_real_cmake_warning_policy_compiles_and_runs_both_tidy_configs": "1",
    "ChangedTranslationUnitsTests.test_ci_replays_duplicate_variants_and_both_tidy_configs_and_cleans": "1",
    "ChangedTranslationUnitsTests.test_ci_union_includes_each_compiler_context_and_all_target_variants": "1",
    "ChangedTranslationUnitsTests.test_ci_included_source_selects_consumers_before_replay_or_deferral": "1",
    "ChangedTranslationUnitsTests.test_ci_unconsumed_sources_refuse_even_with_over_budget_selection": "1",
    "ChangedTranslationUnitsTests.test_ci_included_source_requires_complete_scans_in_each_compiler": "1",
    "ChangedTranslationUnitsTests.test_ci_over_budget_defers_after_scans_and_reports_success_evidence": "1",
    "ChangedTranslationUnitsTests.test_ci_at_budget_replays_every_variant_and_both_tidy_configurations": "1",
    "ChangedTranslationUnitsTests.test_ci_over_budget_refusals_and_incomplete_inputs_still_fail": "1",
    "ChangedTranslationUnitsTests.test_ci_over_budget_missing_database_entry_fails_before_deferral": "1",
    "ChangedTranslationUnitsTests.test_ci_deferred_summary_names_counts_budget_and_combined_fingerprint": "1",
    "ChangedTranslationUnitsTests.test_ci_atomic_evidence_closes_before_replace_and_preserves_previous_on_failure": "1",
    "ChangedTranslationUnitsTests.test_ci_over_budget_publication_failure_is_not_success": "1",
    "ChangedTranslationUnitsTests.test_ci_budget_disabled_negative_control_exposes_compile_failure": "1",
    "ChangedTranslationUnitsTests.test_ci_missing_cross_compiler_tu_and_malformed_db_fail_before_compile": "1",
    "ChangedTranslationUnitsTests.test_ci_failed_scan_compile_and_tidy_fail_and_cleanup": "1",
    "ChangedTranslationUnitsTests.test_ci_cache_key_covers_profile_identity_config_and_resolved_build_content": "1",
    "ChangedTranslationUnitsTests.test_ci_bounds_full_selection_namespace_restoration_and_missing_tu": "1",
    "ChangedTranslationUnitsTests.test_ci_cli_dispatch_and_calibration_refusal": "1",
    "ChangedTranslationUnitsTests.test_ci_missing_tools_empty_database_and_symlink_scratch_fail_visibly": "1",
    "ChangedTranslationUnitsTests.test_ci_reports_unconfigured_sources_and_failure_does_not_validate_them": "1",
    "ChangedTranslationUnitsTests.test_ci_summary_escapes_unusual_filenames": "1",
    "ChangedTranslationUnitsTests.test_cmake_startup_database_reaches_compile_and_tidy_plans": "2",
    "ChangedTranslationUnitsTests.test_pilot_reflection_compile_database_without_optional_slangc": "2",
    "ChangedTranslationUnitsTests.test_forced_system_and_relative_project_headers_use_compiler_search": "5",
    "ChangedTranslationUnitsTests.test_hostile_locale_reaches_english_baseline_capture_and_replay_in_real_child": "5",
    "ChangedTranslationUnitsTests.test_sibling_tool_invocations_share_real_child_locale_and_preserve_environment": "5",
}


CHANGED_TUS_PARTITIONS = tuple(sorted(set(CHANGED_TUS_CLASS_PARTITIONS.values()) |
                                     set(CHANGED_TUS_CASE_PARTITIONS.values()), key=int))


def changed_tus_cases(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from changed_tus_cases(item)
        else:
            yield item


def changed_tus_partition_suite(loader, module, partition):
    if partition not in CHANGED_TUS_PARTITIONS:
        raise ValueError("unknown changed-TU partition")
    if any(value not in CHANGED_TUS_PARTITIONS for value in (
            *CHANGED_TUS_CLASS_PARTITIONS.values(), *CHANGED_TUS_CASE_PARTITIONS.values())):
        raise ValueError("invalid changed-TU partition mapping")
    # Scan the finite unittest roster once; selection starts no subprocesses.
    cases = list(changed_tus_cases(loader.loadTestsFromModule(module)))
    seen = set()
    selected = []
    for case in cases:
        key = f"{type(case).__name__}.{case._testMethodName}"
        if key in seen:
            raise ValueError("duplicate changed-TU case: " + key)
        seen.add(key)
        class_partition = CHANGED_TUS_CLASS_PARTITIONS.get(type(case).__name__)
        if class_partition is None:
            raise ValueError("unregistered changed-TU class: " + type(case).__name__)
        if CHANGED_TUS_CASE_PARTITIONS.get(key, class_partition) == partition:
            selected.append(case)
    if not CHANGED_TUS_CASE_PARTITIONS.keys() <= seen:
        raise ValueError("missing dedicated changed-TU case")
    if not selected:
        raise ValueError("empty changed-TU partition")
    return unittest.TestSuite(selected)


def changed_tus_main(argv=None):
    # Without a partition, retain unittest's complete CLI and discovery semantics.
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--partition", choices=CHANGED_TUS_PARTITIONS, action="append")
    parser.add_argument("--list-tests", action="store_true")
    args, remaining = parser.parse_known_args(argv)
    if args.partition is None:
        if args.list_tests:
            parser.error("--list-tests requires --partition")
        unittest.main(argv=[sys.argv[0], *remaining], testLoader=unittest.TestLoader(),
                      testRunner=diagnostics.CaseDiagnosticRunner)
        return 0
    if len(args.partition) != 1 or remaining:
        parser.error("one partition is required, without unittest selectors")
    try:
        suite = changed_tus_partition_suite(unittest.TestLoader(), sys.modules[__name__], args.partition[0])
    except ValueError as error:
        parser.error(str(error))
    if args.list_tests:
        for case in changed_tus_cases(suite):
            print(case.id())
        return 0
    result = diagnostics.CaseDiagnosticRunner(verbosity=2).run(suite)
    return int(not result.wasSuccessful())


class ChangedTusPartitionSelectionTests(unittest.TestCase):
    def test_first_party_cleanup_has_no_return_in_finally(self):
        tree = ast.parse((ROOT / "tools/ci/changed_tus.py").read_text(encoding="utf-8"))
        returns = [node.lineno for block in ast.walk(tree) if isinstance(block, ast.Try)
                   for statement in block.finalbody for node in ast.walk(statement)
                   if isinstance(node, ast.Return)]
        self.assertEqual(returns, [], "a return in finally masks pending exceptions and warns on Python 3.14")

    def test_finally_blocks_do_not_override_control_flow(self):
        tree = ast.parse((ROOT / "tools/ci/changed_tus.py").read_text(encoding="utf-8"))
        for node in ast.walk(tree):
            if isinstance(node, ast.Try):
                for statement in node.finalbody:
                    self.assertFalse(any(isinstance(child, (ast.Return, ast.Break, ast.Continue))
                                         for child in ast.walk(statement)), "control flow in finally")

    def test_partitions_cover_discovered_old_and_new_cases_exactly_once(self):
        module = sys.modules[__name__]
        loader = unittest.TestLoader()
        complete = [case.id() for case in changed_tus_cases(loader.loadTestsFromModule(module))]
        selected = []
        for partition in CHANGED_TUS_PARTITIONS:
            cases = list(changed_tus_cases(changed_tus_partition_suite(loader, module, partition)))
            self.assertTrue(cases)
            selected.extend(case.id() for case in cases)
        self.assertEqual(len(selected), len(set(selected)))
        self.assertCountEqual(selected, complete)
        self.assertTrue(any("ChangedTusPartitionSelectionTests." in name for name in selected))
        self.assertEqual(set(CHANGED_TUS_CLASS_PARTITIONS),
                         {type(case).__name__ for case in changed_tus_cases(loader.loadTestsFromModule(module))})
        # New methods in known classes enter selection without maintaining lists.
        class Extended(ChangedTranslationUnitsTests):
            def test_added_case(self):
                pass
        Extended.__name__ = "ChangedTranslationUnitsTests"
        extra = Extended("test_added_case")
        augmented = unittest.TestSuite([loader.loadTestsFromModule(module), extra])
        with patch.object(loader, "loadTestsFromModule", return_value=augmented):
            cases = list(changed_tus_cases(changed_tus_partition_suite(loader, module, "0")))
        self.assertIn(extra, cases)

    def test_selection_refuses_invalid_empty_duplicate_missing_and_unknown_rosters(self):
        module = sys.modules[__name__]
        loader = unittest.TestLoader()
        for invalid in ("", "-1", str(max(map(int, CHANGED_TUS_PARTITIONS)) + 1), "01", "1/8", None, 1):
            with self.subTest(partition=invalid), self.assertRaises(ValueError):
                changed_tus_partition_suite(loader, module, invalid)
        complete = list(changed_tus_cases(loader.loadTestsFromModule(module)))
        for mapping in (CHANGED_TUS_CLASS_PARTITIONS, CHANGED_TUS_CASE_PARTITIONS):
            with patch.dict(mapping, {next(iter(mapping)): "unknown"}):
                with self.assertRaisesRegex(ValueError, "invalid changed-TU partition mapping"):
                    changed_tus_partition_suite(loader, module, "0")
        dedicated = next(case for case in complete if type(case).__name__ + "." + case._testMethodName in CHANGED_TUS_CASE_PARTITIONS)
        class Unknown(unittest.TestCase):
            def test_unknown(self):
                pass
        for cases, partition, message in (
            ([], "0", "missing dedicated"),
            ([*complete, complete[0]], "0", "duplicate"),
            ([case for case in complete if case is not dedicated], "0", "missing dedicated"),
            ([*complete, Unknown("test_unknown")], "0", "unregistered"),
            ([case for case in complete if type(case).__name__ + "." + case._testMethodName
              in CHANGED_TUS_CASE_PARTITIONS], "0", "empty"),
        ):
            with self.subTest(message=message), patch.object(loader, "loadTestsFromModule", return_value=unittest.TestSuite(cases)):
                with self.assertRaisesRegex(ValueError, message):
                    changed_tus_partition_suite(loader, module, partition)

    def test_cmake_registers_every_partition_once_with_unchanged_deadlines(self):
        cmake = (ROOT / "tools/ci/local_check_contracts.cmake").read_text(encoding="utf-8")
        registrations = re.findall(r"add_test\(\s*NAME ([\w]+)\s+COMMAND ([^)]*)\)", cmake)
        actual = [(name, " ".join(command.split())) for name, command in registrations
                  if "test_changed_tus.py" in command]
        expected = []
        for partition in CHANGED_TUS_PARTITIONS:
            name = "ChangedTranslationUnitsContract" + ("" if partition == "0" else "Part" + partition)
            expected.append((name, '"${Python3_EXECUTABLE}" -I -B '
                             '"${_local_check_source_dir}/test_changed_tus.py" --partition ' + partition))
            properties = re.findall(r"set_tests_properties\(" + name + r"\s+PROPERTIES ([^)]*)\)", cmake)
            self.assertEqual([" ".join(item.split()) for item in properties], ['LABELS "ci;tools" TIMEOUT 30'])
        self.assertCountEqual(actual, expected)
        self.assertEqual(len(actual), len(set(actual)))

    def test_cli_listing_and_refusals_use_actual_selection(self):
        for partition in CHANGED_TUS_PARTITIONS:
            with self.subTest(partition=partition), patch.object(sys, "stdout", new_callable=io.StringIO) as output, \
                    patch.object(unittest.defaultTestLoader, "testNamePatterns", ["*hidden_case*"]):
                self.assertEqual(changed_tus_main(["--partition", partition, "--list-tests"]), 0)
                expected = changed_tus_partition_suite(unittest.TestLoader(), sys.modules[__name__], partition)
                self.assertEqual(output.getvalue().splitlines(), [case.id() for case in changed_tus_cases(expected)])
        for argv in (["--partition"], ["--partition", str(max(map(int, CHANGED_TUS_PARTITIONS)) + 1)], ["--partition", "01"],
                     ["--partition", "0", "--partition", "1"], ["--list-tests"],
                     ["--partition", "0", "ChangedTranslationUnitsTests"], ["--partition", "0", "--unknown"]):
            with self.subTest(argv=argv), patch.object(sys, "stderr", new_callable=io.StringIO), self.assertRaises(SystemExit) as error:
                changed_tus_main(argv)
            self.assertEqual(error.exception.code, 2)
        with patch.object(sys.modules[__name__], "changed_tus_partition_suite", side_effect=ValueError("bad roster")), \
                patch.object(sys, "stderr", new_callable=io.StringIO) as output, self.assertRaises(SystemExit) as error:
            changed_tus_main(["--partition", "0"])
        self.assertEqual(error.exception.code, 2)
        self.assertIn("bad roster", output.getvalue())
        with patch.object(unittest, "main") as run:
            self.assertEqual(changed_tus_main([]), 0)
            run.assert_called_once_with(argv=[sys.argv[0]], testLoader=run.call_args.kwargs["testLoader"],
                                        testRunner=diagnostics.CaseDiagnosticRunner)
            self.assertIsInstance(run.call_args.kwargs["testLoader"], unittest.TestLoader)
            self.assertIsNot(run.call_args.kwargs["testLoader"], unittest.defaultTestLoader)
        with patch.object(unittest, "main") as run:
            self.assertEqual(changed_tus_main(["ChangedTranslationUnitsTests", "-v"]), 0)
            run.assert_called_once_with(argv=[sys.argv[0], "ChangedTranslationUnitsTests", "-v"],
                                        testLoader=run.call_args.kwargs["testLoader"], testRunner=diagnostics.CaseDiagnosticRunner)

    def test_partition_runner_propagates_case_failure_and_reports_duration(self):
        class Fails(unittest.TestCase):
            def test_failure(self):
                self.fail("partition failure")
        class Passes(unittest.TestCase):
            def test_success(self):
                pass
        for cases, status in (([Fails("test_failure")], 1), ([Passes("test_success")], 0), ([], 0)):
            suite = unittest.TestSuite(cases)
            with self.subTest(status=status), patch.object(sys, "stderr", new_callable=io.StringIO) as output, patch.object(
                    sys.modules[__name__], "changed_tus_partition_suite", return_value=suite):
                self.assertEqual(changed_tus_main(["--partition", "0"]), status)
            self.assertEqual(output.getvalue().count("[contract-case] START "), len(cases))
            self.assertEqual(output.getvalue().count("[contract-case] STOP "), len(cases))
            self.assertIn("Ran " + str(len(cases)) + " test", output.getvalue())
            if status:
                self.assertIn("partition failure", output.getvalue())

    def test_qualified_import_keeps_complete_partition_roster_and_listing(self):
        name = "changed_tus_selection.qualified"
        spec = importlib.util.spec_from_file_location(name, Path(__file__))
        module = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {name: module}):
            spec.loader.exec_module(module)
            complete = list(module.changed_tus_cases(unittest.TestLoader().loadTestsFromModule(module)))
            selected = []
            for partition in module.CHANGED_TUS_PARTITIONS:
                selected.extend(module.changed_tus_cases(module.changed_tus_partition_suite(unittest.TestLoader(), module, partition)))
            self.assertEqual(len(selected), len({case.id() for case in selected}))
            self.assertCountEqual([case.id() for case in selected], [case.id() for case in complete])
            expected = changed_tus_cases(unittest.TestLoader().loadTestsFromModule(sys.modules[__name__]))
            self.assertCountEqual([(type(case).__name__, case._testMethodName) for case in complete],
                                  [(type(case).__name__, case._testMethodName) for case in expected])
            with patch.object(sys, "stdout", new_callable=io.StringIO) as output:
                self.assertEqual(module.changed_tus_main(["--partition", "0", "--list-tests"]), 0)
            part_zero = module.changed_tus_partition_suite(unittest.TestLoader(), module, "0")
            self.assertEqual(output.getvalue().splitlines(), [case.id() for case in module.changed_tus_cases(part_zero)])


if __name__ == "__main__":
    raise SystemExit(changed_tus_main())
