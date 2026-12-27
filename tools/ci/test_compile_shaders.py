"""Shader inventory, runtime preprocessing parity and offline compiler contracts.

Pass --validator glslangValidator to exercise real valid/broken GLSL in CI.
Pass --shader-tools BUILD/shader-tools for the pinned dual-target mutation suite.
The default suite is hermetic: subprocess results test compiler error handling,
while preprocessing and inventory always run on real synthetic source trees.
"""

import argparse
import copy
from contextlib import redirect_stderr, redirect_stdout
import dataclasses
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_shaders as shaders
import ci_paths

ROOT = Path(__file__).resolve().parents[2]
# The native smoke translation unit is larger than an individual shader.
MAX_SMOKE_BYTES = 1152 * 1024
SMOKE_SOURCE = ROOT / "test/rendering/render_smoke_test.cpp"
VALIDATOR = None
SHADER_TOOLS = None
VALID = "#version 450 core\nvoid main() {}\n"
BROKEN = "#version 450 core\nvoid main() { this is deliberately invalid GLSL; }\n"


def read_smoke_source():
    return shaders.read_bounded_source(SMOKE_SOURCE, MAX_SMOKE_BYTES)


def manifest_data():
    """A fresh mutable copy of the repository manifest."""
    return json.loads(shaders.read_source(shaders.MANIFEST_PATH))


def fixture_data(variants=None, with_comp=False, **overrides):
    """A one-program manifest around fixture.vert and fixture.frag."""
    data = {
        "schema": shaders.MANIFEST_SCHEMA,
        "desktop": {"targets": ["desktop"], "entry": "main"},
        "stage_files": {"vert": ["fixture.vert"], "frag": ["fixture.frag"], "comp": [], "geom": []},
        "includes": [], "include_edges": {}, "exceptions": [], "wrapper_tail": "",
        "variants": variants or {},
        "programs": [{"name": "fixture", "stages": ["fixture.vert", "fixture.frag"], "registered": True,
                      "layouts": ["fixture"], "variants": list(variants or {})}],
        "fixtures": [],
    }
    data.update(overrides)
    return data


def fixture_manifest(variants=None, **overrides):
    return shaders.manifest_from_dict(fixture_data(variants, **overrides))


LADDER = {"defines": ["LUMINUMBRA_FAR_WORLD_LADDER 1"], "origin": "fixture.cpp"}


class ShaderInventoryTests(unittest.TestCase):
    def make_inventory(self, root):
        names = {name for group in shaders.STAGE_FILES.values() for name in group}
        for name in sorted(names | shaders.INCLUDES | shaders.EXCLUDED):
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(VALID, encoding="utf-8")

    def test_repository_inventory_and_every_runtime_permutation(self):
        manifest = shaders.MANIFEST
        sources = shaders.inventory(ROOT / "res/shaders")
        self.assertEqual(len(sources), 82)
        self.assertIn("glass_motion.glsl", shaders.INCLUDES)
        self.assertIn('#include "glass_motion.glsl"', sources["glass_oit.frag"])
        units = shaders.compile_units(sources)
        self.assertEqual(len(units), 121)
        self.assertEqual({unit.name for unit in units}, sources.keys() - shaders.INCLUDES - shaders.EXCLUDED)
        self.assertEqual({(unit.name, unit.variant) for unit in units}, set(shaders.variant_keys(manifest)))
        self.assertEqual({unit.name for unit in units if unit.defines},
                         set().union(*(shaders.variant_files(manifest, name) for name in manifest.variants)))
        # Every fragment with a diagnostic-ID branch is built with it, and no other is.
        self.assertEqual({name for name in shaders.variant_files(manifest, "ids") if name.endswith(".frag")},
                         {name for name, text in sources.items() if "#ifdef LUMIN_DIAG_IDS" in text})
        for unit in units:
            self.assertEqual(len(unit.source.locations), len(shaders.lines(unit.source.text)), unit.name)
            self.assertEqual(unit.source.text.splitlines()[0], "#version 450 core")
            self.assertNotIn('#include "', unit.source.text if unit.stage != "comp" else "")
            if unit.variant:
                variant = manifest.variants[unit.variant]
                extra = variant.fragment_defines if unit.stage == "frag" else ()
                self.assertEqual(unit.defines, (*variant.defines, *extra))
                text = unit.source.text.replace("\r\n", "\n")
                injected = "".join(f"#define {define}\n" for define in unit.defines)
                injected += "" if variant.placement == "after_first_line" else "#line 2\n"
                self.assertIn(injected, text)
                self.assertEqual(text.endswith("lumin_diagnostic_zero = uvec4(0); }\n"),
                                 variant.wrapper and unit.stage == "frag")
            else:
                self.assertEqual(unit.defines, ())
        by_stage = {stage: sum(unit.stage == stage for unit in units) for stage in shaders.STAGES}
        self.assertEqual(by_stage, {"vert": 55, "frag": 55, "comp": 10, "geom": 1})

    def test_enumeration_is_sorted_and_refuses_growth_deletion_and_unknown_extensions(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.make_inventory(root)
            sources = shaders.inventory(root)
            self.assertEqual(list(sources), sorted(sources))
            for name in ("extra.frag", "extra.compute", "extra.glsl", "pilot/extra.hlsl", "extra.txt"):
                path = root / name
                path.write_text(VALID, encoding="utf-8")
                with self.subTest(name=name), self.assertRaisesRegex(shaders.ShaderError, "uncovered=.*" + name):
                    shaders.inventory(root)
                path.unlink()
            (root / "basic.vert").unlink()
            with self.assertRaisesRegex(shaders.ShaderError, "missing=.*basic.vert"):
                shaders.inventory(root)

    def test_empty_missing_unreadable_and_invalid_utf8_sources_fail(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with self.assertRaisesRegex(shaders.ShaderError, "missing="):
                shaders.inventory(root)
            with self.assertRaises(FileNotFoundError):
                shaders.inventory(root / "absent")
            with patch.object(shaders.os, "scandir", side_effect=PermissionError("denied")):
                with self.assertRaises(PermissionError):
                    shaders.inventory(root)
            source = root / "bad.frag"
            source.write_bytes(b"\xff")
            with self.assertRaises(UnicodeError):
                shaders.read_source(source)
            with patch.object(shaders.os, "open", side_effect=PermissionError("denied")):
                with self.assertRaises(PermissionError):
                    shaders.read_source(source)
            with self.assertRaises((shaders.ShaderError, OSError)):
                shaders.read_source(root)

    def test_scan_and_source_bounds(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "basic.vert"
            source.write_bytes(b"abcd")
            with patch.object(shaders, "MAX_SOURCE_BYTES", 4):
                self.assertEqual(shaders.read_source(source), "abcd")
            with patch.object(shaders, "MAX_SOURCE_BYTES", 3):
                with self.assertRaisesRegex(shaders.ShaderError, "size bound"):
                    shaders.read_source(source)
            with patch.object(shaders, "MAX_ENTRIES", 0):
                with self.assertRaisesRegex(shaders.ShaderError, "entry bound"):
                    shaders.inventory(root)
            with patch.object(shaders.os, "fstat", return_value=os.stat_result((0o100644, 0, 0, 1, 0, 0, 0, 0, 0, 0))):
                with patch.object(shaders, "MAX_SOURCE_BYTES", 3):
                    with self.assertRaisesRegex(shaders.ShaderError, "size bound exceeded"):
                        shaders.read_source(source)

    def test_native_smoke_reader_bounds_the_descriptor_and_the_read(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "smoke.cpp"
            source.write_bytes(b"x" * (shaders.MAX_SOURCE_BYTES + 1))
            with patch(__name__ + ".SMOKE_SOURCE", source):
                with self.assertRaisesRegex(shaders.ShaderError, "size bound"):
                    shaders.read_source(source)
                self.assertEqual(len(read_smoke_source()), shaders.MAX_SOURCE_BYTES + 1)
                source.write_bytes(b"x" * (MAX_SMOKE_BYTES + 1))
                with self.assertRaisesRegex(shaders.ShaderError, "size bound"):
                    read_smoke_source()
                # A growing file can outrun the size observed at open.
                small = os.stat_result((0o100644, 0, 0, 1, 0, 0, 1, 0, 0, 0))
                with patch.object(shaders.os, "fstat", return_value=small):
                    with self.assertRaisesRegex(shaders.ShaderError, "size bound exceeded"):
                        read_smoke_source()
                fifo = os.stat_result((0o010644, 0, 0, 1, 0, 0, 0, 0, 0, 0))
                with patch.object(shaders.os, "fstat", return_value=fifo), \
                        patch.object(shaders.os, "fdopen") as wrap:
                    with self.assertRaisesRegex(shaders.ShaderError, "not a regular shader"):
                        read_smoke_source()
                    wrap.assert_not_called()

    def test_special_files_and_redirections_are_refused_without_reading(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "basic.vert"
            source.write_text(VALID, encoding="utf-8")
            for mode in (0o010644, 0o020644):
                info = os.stat_result((mode, 0, 0, 1, 0, 0, 0, 0, 0, 0))
                with self.subTest(mode=mode), patch.object(shaders.os, "fstat", return_value=info), \
                        patch.object(shaders.os, "fdopen") as wrap:
                    with self.assertRaisesRegex(shaders.ShaderError, "not a regular shader"):
                        shaders.read_source(source)
                    wrap.assert_not_called()
            info = os.stat_result((0o120777, 0, 0, 1, 0, 0, 0, 0, 0, 0))
            with patch.object(shaders.os, "lstat", return_value=info), \
                    patch.object(shaders, "read_source") as read:
                with self.assertRaisesRegex(shaders.ShaderError, "redirections"):
                    shaders.inventory(root)
                read.assert_not_called()

    def test_orphan_include_and_raw_compute_loading(self):
        sources = shaders.inventory(ROOT / "res/shaders")
        sources["grass_scatter.comp"] = '#version 450 core\n#include "not-expanded.glsl"\n'
        units = shaders.compile_units(sources)
        compute = next(unit for unit in units if unit.name == "grass_scatter.comp")
        self.assertEqual(compute.source.text, sources["grass_scatter.comp"])
        for name in sources:
            if name.endswith(".frag"):
                sources[name] = VALID
        with self.assertRaisesRegex(shaders.ShaderError, "no compile consumer"):
            shaders.compile_units(sources)


class ShaderPreprocessingTests(unittest.TestCase):
    def expand(self, sources, name="main.frag"):
        used = set()
        result = shaders.expand_source(name, sources, used)
        return result, used

    def test_nested_repeated_includes_and_original_locations(self):
        sources = {"main.frag": '#version 450 core\n#include "sub/a.glsl"\n#include "sub/a.glsl"\nvoid main() {}',
                   "sub/a.glsl": '#include "../b.glsl"\nfloat a;', "b.glsl": "float b;"}
        result, used = self.expand(sources)
        self.assertEqual(result.text, "#version 450 core\nfloat b;\nfloat a;\nfloat b;\nfloat a;\nvoid main() {}")
        self.assertEqual(result.locations, (("main.frag", 1), ("b.glsl", 1), ("sub/a.glsl", 2),
                                            ("b.glsl", 1), ("sub/a.glsl", 2), ("main.frag", 4)))
        self.assertEqual(used, set(sources))

    def test_crlf_empty_include_and_no_final_newline(self):
        for ending in ("\n", "\r\n"):
            for included in ("", "float x;", "float x;\r\n"):
                for tail in ("", ending):
                    with self.subTest(ending=repr(ending), included=included, tail=repr(tail)):
                        result, _ = self.expand({"main.frag": '#include "a.glsl"' + tail,
                                                "a.glsl": included})
                        expected = included + (ending if tail and not included.endswith("\n") else "")
                        self.assertEqual(result.text, expected)
                        self.assertEqual(len(result.locations), len(shaders.lines(expected)))

    def test_runtime_include_grammar_is_exact_even_in_comments_or_inactive_branches(self):
        for line in (' #include "a.glsl"', '#include "a.glsl" // tail', '#include "a.glsl',
                     '// #include "a.glsl"', '#include "a.glsl"\r'):
            with self.subTest(line=line), self.assertRaisesRegex(shaders.ShaderError, "main.frag:1: malformed"):
                self.expand({"main.frag": line, "a.glsl": ""})
        result, used = self.expand({"main.frag": '#if 0\n#include "a.glsl"\n#endif\n', "a.glsl": "float x;\n"})
        self.assertIn("a.glsl", used)
        self.assertIn("float x;", result.text)
        result, used = self.expand({"main.frag": '#include <untouched>\n'})
        self.assertEqual(result.text, '#include <untouched>\n')

    def test_missing_cycle_escape_depth_and_expansion_bounds_fail(self):
        for operand, reason in (("absent.glsl", "cannot open"), ("main.frag", "cyclic"),
                                ("../out.glsl", "escapes"), ("/out.glsl", "escapes"),
                                ("C:/out.glsl", "escapes"), ("..\\out.glsl", "escapes"), ("", "escapes")):
            with self.subTest(operand=operand), self.assertRaisesRegex(shaders.ShaderError, reason):
                self.expand({"main.frag": f'#include "{operand}"\n'})
        with patch.object(shaders, "MAX_INCLUDE_DEPTH", 1):
            self.assertEqual(self.expand({"main.frag": "x"})[0].text, "x")
            with self.assertRaisesRegex(shaders.ShaderError, "depth bound"):
                self.expand({"main.frag": '#include "a.glsl"\n', "a.glsl": "x"})
        with patch.object(shaders, "MAX_EXPANDED_BYTES", 4):
            self.assertEqual(self.expand({"main.frag": '#include "a.glsl"\n', "a.glsl": "abc\n"})[0].text, "abc\n")
            with self.assertRaisesRegex(shaders.ShaderError, "size bound"):
                self.expand({"main.frag": '#include "a.glsl"\n#include "a.glsl"\n', "a.glsl": "abc\n"})

    def test_define_injection_matches_runtime_header_lexer(self):
        for ending in ("\n", "\r\n"):
            for leading in ("", "// leading" + ending, "/* leading\n#version 110\n*/\n"):
                for trailing in ("", " // #version 110", " /* trailing\ncomment */"):
                    header = leading + "#version 450 core" + trailing + ending
                    source = header + "void main() {}" + ending
                    line = header.count("\n") + 1
                    injected_ending = "\n" if "\n" in trailing else ending
                    with self.subTest(leading=leading, trailing=trailing, ending=repr(ending)):
                        self.assertEqual(shaders.inject_defines(source, ("FEATURE 1", "OTHER 2")),
                                         header + f"#define FEATURE 1{injected_ending}#define OTHER 2{injected_ending}#line {line}{injected_ending}"
                                         + "void main() {}" + ending)
        self.assertEqual(shaders.inject_defines("#version 450 core", ("FEATURE 1",)),
                         "#version 450 core\n#define FEATURE 1\n#line 2\n")
        for source in ("", "void main() {}", "/* #version 110 */\nvoid main() {}",
                       "#versioned 450\n", "#\nversion 450\n"):
            with self.subTest(source=source):
                self.assertEqual(shaders.inject_defines(source, ("FEATURE 1",)),
                                 "#define FEATURE 1\n#line 1\n" + source)
        self.assertEqual(shaders.inject_defines("# /* hello */ version 450\nmain", ("X",)),
                         "# /* hello */ version 450\n#define X\n#line 2\nmain")
        quoted = '"escaped \\" /* not a comment"\n'
        self.assertEqual(shaders.inject_defines(quoted, ("X",)), "#define X\n#line 1\n" + quoted)

    def test_no_defines_is_byte_identical_and_broken_snippet_fails_before_compilation(self):
        for source in (VALID, BROKEN, "/* unterminated", '"escaped \\" /* not a comment"\n'):
            self.assertEqual(shaders.inject_defines(source, ()), source)
        for source in ("/* unterminated\n#version 450 core\n", VALID + "/*", "#version 450 /*"):
            with self.subTest(source=source), self.assertRaisesRegex(shaders.ShaderError, "unterminated"):
                shaders.inject_defines(source, ("FEATURE 1",))


class ShaderCompilerTests(unittest.TestCase):
    def unit(self, text=VALID):
        return shaders.Unit("fixture.frag", "frag", (), shaders.raw_source("fixture.frag", text))

    def test_valid_and_deliberately_broken_glsl(self):
        if VALIDATOR:
            shaders.compile_unit(self.unit(), VALIDATOR)
            with self.assertRaisesRegex(shaders.ShaderError, "fixture.frag.*failed"):
                shaders.compile_unit(self.unit(BROKEN), VALIDATOR)
        else:
            # No local glslang dependency: only the error plumbing is simulated.
            for text, status in ((VALID, 0), (BROKEN, 2)):
                result = subprocess.CompletedProcess([], status, "ERROR: 0:2: syntax error\n" if status else "")
                with self.subTest(status=status), patch.object(shaders.subprocess, "run", return_value=result) as run:
                    if status:
                        with self.assertRaisesRegex(shaders.ShaderError, "fixture.frag:2: error: syntax error"):
                            shaders.compile_unit(self.unit(text), "validator")
                    else:
                        self.assertEqual(shaders.compile_unit(self.unit(text), "validator"), "")
                    self.assertEqual(run.call_args.args[0], ["validator", "-d", "--stdin", "-S", "frag"])
                    self.assertEqual(run.call_args.kwargs["input"], text)
                    self.assertFalse(run.call_args.kwargs.get("shell", False))

    def test_include_diagnostics_map_to_original_file_and_line_after_define_injection(self):
        source = shaders.expand_source("main.frag", {"main.frag": '#version 450 core\n#include "a.glsl"\n',
                                                   "a.glsl": "\nbroken;\n"}, set())
        defines, source = shaders.apply_variant("main.frag", "frag", source, shaders.MANIFEST.variants["ladder"], "")
        unit = shaders.Unit("main.frag", "frag", defines, source)
        result = subprocess.CompletedProcess([], 2, "ERROR: 0:3: bad syntax\nERROR: 0:0: unknown\n")
        with patch.object(shaders.subprocess, "run", return_value=result):
            with self.assertRaisesRegex(shaders.ShaderError, "a.glsl:2: error: bad syntax") as caught:
                shaders.compile_unit(unit, "validator")
            self.assertIn("main.frag:0: error: unknown", str(caught.exception))
            self.assertIn("LUMINUMBRA_FAR_WORLD_LADDER 1", str(caught.exception))

    def test_nonzero_without_log_still_fails_and_warnings_are_retained(self):
        with patch.object(shaders.subprocess, "run", return_value=subprocess.CompletedProcess([], 1, "")):
            with self.assertRaisesRegex(shaders.ShaderError, "failed \\(1\\)"):
                shaders.compile_unit(self.unit(), "validator")
        with patch.object(shaders.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "WARNING: 0:1: message\n")):
            self.assertEqual(shaders.compile_unit(self.unit(), "validator"), "fixture.frag:1: warning: message\n")

    def test_cli_refusals_and_all_compile_errors_are_reported(self):
        for failure in (OSError("missing validator"), UnicodeError("bad encoding"),
                        shaders.ShaderError("bad inventory"), subprocess.TimeoutExpired("validator", 30)):
            with self.subTest(failure=failure), patch.object(sys, "argv", ["compile_shaders.py"]), \
                    patch.object(shaders, "inventory", side_effect=failure), redirect_stderr(io.StringIO()) as error:
                self.assertEqual(shaders.main(), 1)
                self.assertIn("shader compile failed", error.getvalue())
        for results, status in ((["warning\n", ""], 0),
                                ([shaders.ShaderError("first error"), shaders.ShaderError("second error")], 1)):
            with patch.object(sys, "argv", ["compile_shaders.py"]), \
                    patch.object(shaders, "inventory", return_value={}), \
                    patch.object(shaders, "compile_units", return_value=[self.unit(), self.unit()]), \
                    patch.object(shaders, "link_programs", return_value=[]), \
                    patch.object(shaders, "compile_unit", side_effect=results) as compile_one, \
                    redirect_stdout(io.StringIO()) as output, redirect_stderr(io.StringIO()) as error:
                self.assertEqual(shaders.main(), status)
                self.assertEqual(compile_one.call_count, 2)
                if status:
                    self.assertIn("first error", error.getvalue())
                    self.assertIn("second error", error.getvalue())
                else:
                    self.assertIn("Compiled 2 shader permutations", output.getvalue())
                    self.assertIn("warning", output.getvalue())

    def test_suite_is_registered_on_all_python_routes_and_ctest(self):
        name = "tools/ci/test_compile_shaders.py"
        self.assertEqual(ci_paths.python_test_commands(ROOT).count((name,)), 1)
        self.assertTrue(ci_paths.covered_python("tools/ci/compile_shaders.py"))
        for path in (name, "tools/ci/compile_shaders.py", "res/shaders/basic.frag"):
            self.assertTrue(ci_paths.needs_cpp(path))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_test(NAME ShaderCompilePython", cmake)
        self.assertIn("${CMAKE_SOURCE_DIR}/tools/ci/test_compile_shaders.py", cmake)


class DualShaderTests(unittest.TestCase):
    """The same faults run against T1 with --shader-tools, or simulated tool diagnostics offline."""

    def setUp(self):
        if SHADER_TOOLS:
            self.tools = shaders.host_tools(SHADER_TOOLS)
        else:
            self.tools = shaders.HostTools("glslangValidator", "spirv-val", ("compiler", "validator", "reflector"))
            runner = patch.object(shaders.subprocess, "run", side_effect=self.tool_result)
            runner.start()
            self.addCleanup(runner.stop)
        self.validated = []
        self.compute_inputs = []
        self.cross_calls = 0

    def tool_result(self, command, **kwargs):
        # Hermetic path checks the command, the prepared text and each separate
        # output. Real-tool runs do not install this stub.
        if command[0] == "spirv-val":
            self.assertEqual(command[1:], ["--target-env", "vulkan1.3", "-"])
            self.validated.append(kwargs["input"])
            if kwargs["input"][:4] == bytes(4):
                return subprocess.CompletedProcess(command, 1, b"error: line 0: Invalid SPIR-V magic number.\n")
            return subprocess.CompletedProcess(command, 0, b"")
        if command[0] == "spirv-cross":
            self.cross_calls += 1
            self.cross_path = Path(command[1])
            self.assertEqual(command[2:], ["--reflect"])
            self.assertEqual(self.cross_path.read_bytes(), self.validated[-1])
            stage = self.cross_path.stem
            doc = {"entryPoints": [{"name": "main", "mode": stage}]}
            if stage == "comp":
                doc["types"] = {"_7": {"name": "Values", "members": [
                    {"name": "values", "type": "uint", "array": [0], "offset": 0, "array_stride": 4}]}}
                doc["ssbos"] = [{"name": "Values", "type": "_7", "set": 1, "binding": 0, "block_size": 0}]
            else:
                shade = {"name": "shade", "type": "vec3", "location": 2}
                if stage == "vert":
                    doc["outputs"] = [shade]
                else:
                    doc.update(inputs=[shade], outputs=[{"name": "pixel", "type": "vec4", "location": 0}])
            return subprocess.CompletedProcess(command, 0, json.dumps(doc))
        self.assertEqual(command[0], "glslangValidator")
        vulkan = "-V" in command
        if vulkan:
            self.assertEqual(command[1:6], ["-V", "--target-env", "vulkan1.3", "-e", "main"])
        else:
            self.assertEqual(command[1], "-d")
        if "-l" in command:
            paths = [Path(name) for name in command[command.index("-l") + 1:]]
            stages = [p.suffix[1:] for p in paths]
            if stages == ["comp"]:
                self.compute_inputs.append(paths[0].read_bytes())
            if any("in vec4 shade" in p.read_text(encoding="utf-8") for p in paths):
                return subprocess.CompletedProcess(command, 3, "ERROR: Linking vertex and fragment stages: Types must match:\n"
                                                    '    vertex stage: " vec3 shade"\n    fragment stage: " vec4 shade"\n')
        else:
            stages = [command[command.index("-S") + 1]]
            text = kwargs["input"]
            if "#define 123" in text:
                return subprocess.CompletedProcess(command, 2, "ERROR: 0:2: '#define' : must be followed by macro name\n")
            if stages == ["comp"]:
                self.compute_inputs.append(text.encode())
            if "BROKEN_CONSTANT" in text:
                return subprocess.CompletedProcess(command, 2, "ERROR: stdin:10: 'BROKEN_CONSTANT' : undeclared identifier\n")
        if vulkan:
            for stage in stages:
                payload = b"\x03\x02#\x07" + bytes(16)
                if stage in ("vert", "frag"):
                    # OpVariable and OpDecorate instructions for the pair's locations and Flat.
                    payload += struct.pack("<11I", 4 << 16 | 59, 1, 2, 1 if stage == "frag" else 3,
                                           4 << 16 | 71, 2, 30, 2, 3 << 16 | 71, 2, 14)
                    if stage == "frag":
                        payload += struct.pack("<8I", 4 << 16 | 59, 3, 4, 3, 4 << 16 | 71, 4, 30, 0)
                (Path(kwargs["cwd"]) / (stage + ".spv")).write_bytes(payload)
        return subprocess.CompletedProcess(command, 0, "")

    def graphics(self, broken=False):
        units = []
        for stage, declaration, body in (
                ("vert", "flat out vec3 shade", "shade = vec3(1); gl_Position = vec4(0);"),
                ("frag", "flat in vec4 shade" if broken else "flat in vec3 shade",
                 "pixel = shade;" if broken else "pixel = vec4(shade, 1);")):
            name = "pair." + stage
            output = "layout(location=0) out vec4 pixel;\n" if stage == "frag" else ""
            source = shaders.expand_source(name, {
                name: '#version 450 core\n#include "included.glsl"\n' + output + "void main() { " + body + " }\n",
                "included.glsl": "\nlayout(location=2) " + declaration + ";\n",
            }, set())
            units.append(shaders.Unit(name, stage, (), source))
        return shaders.Program("pair", tuple(units), targets=("desktop", "vulkan"), layout_id="pair.v1")

    def test_reflect_validated_module(self):
        import reflect_shader as abi

        program = shaders.dual_fixture()
        unit = program.units[0]
        module = shaders.compile_unit(unit, self.tools, target="vulkan", program=program)
        layout = abi.reflect_program(program, (module,), self.tools)
        self.assertEqual((layout["program"], layout["variant"], layout["stages"]),
                         ("dual_compute", "dual_compute", ["comp"]))
        self.assertEqual(layout["resources"], [
            {"name": "Values", "kind": "storage_block", "set": 1, "binding": 0, "stages": ["comp"],
             "count": 1, "access": "read_write", "block_size": 0,
             "members": [{"name": "values", "type": "uint", "offset": 0, "count": 0,
                          "array_stride": 4, "matrix_stride": 0, "major": "none"}]}])
        expected = copy.deepcopy(layout)
        block = expected["resources"][0]
        block.update(gl_slot=3, default_bytes=[], required=True, reason="")
        block["members"][0].update(required=True, reason="")
        abi.validate_layout(layout, expected)
        broken = dataclasses.replace(module, payload=bytes(4) + module.payload[4:])
        with self.assertRaisesRegex(shaders.ShaderError, "word 0"):
            abi.reflect_program(program, (broken,), self.tools)
        with self.assertRaisesRegex(shaders.ShaderError, "artifact"):
            abi.reflect_program(program, (dataclasses.replace(module, key=dataclasses.replace(
                module.key, layout_id="other")),), self.tools)
        if not SHADER_TOOLS:
            self.assertEqual(self.cross_calls, 1)
            self.assertFalse(self.cross_path.exists())

    def test_interstage_reflection(self):
        import reflect_shader as abi

        program = self.graphics()
        modules = shaders.link_program(program, self.tools, target="vulkan")
        layout = abi.reflect_program(program, modules, self.tools)
        self.assertEqual([(item["stage"], item["name"], item["location"], item["interpolation"])
                          for item in layout["io"]],
                         [("vert", "shade", 2, "flat"), ("frag", "shade", 2, "flat"),
                          ("frag", "pixel", 0, "smooth")])
        expected = copy.deepcopy(layout)
        for item in expected["io"]:
            item.update(required=True, reason="")
        abi.validate_layout(layout, expected)
        for field, value in (("type", "vec4"), ("interpolation", "smooth"), ("count", 2), ("location", 1)):
            with self.subTest(field=field), self.assertRaisesRegex(shaders.ShaderError, "frag.*shade"):
                bad = copy.deepcopy(layout)
                bad["io"][1][field] = value
                abi.check_interfaces(bad)

    def test_dual_targets_and_source_map(self):
        program = shaders.dual_fixture()
        unit, = program.units
        self.assertEqual((program.targets, unit.stage, unit.entry, program.layout_id),
                         (("desktop", "vulkan"), "comp", "main", "dual_compute.v1"))
        self.assertEqual(unit.defines, ("FIXTURE_SCALE 2u", "FIXTURE_BIAS 3u"))
        text = unit.source.text.replace("\r\n", "\n")
        self.assertIn("#define FIXTURE_SCALE 2u\n#define FIXTURE_BIAS 3u\n#line 2\n", text)
        self.assertIn("layout(std430, set = 1, binding = 0)", text)
        self.assertIn("layout(std430, binding = 0)", text)
        for target in program.targets:
            with self.subTest(target=target, case="compute"):
                artifact = shaders.compile_unit(unit, self.tools, target=target, program=program)
                linked = shaders.link_program(program, self.tools, target=target)
                if target == "vulkan":
                    self.assertEqual(artifact.payload[:4], b"\x03\x02#\x07")
                    self.assertEqual(len(linked), 1)
                    self.assertEqual(artifact.payload, linked[0].payload)
                    self.assertNotEqual(artifact.key, linked[0].key)
            with self.subTest(target=target, case="interface"):
                good = self.graphics()
                shaders.link_program(good, self.tools, target=target)
                bad = self.graphics(broken=True)
                for stage in bad.units:
                    shaders.compile_unit(stage, self.tools, target=target, program=bad)
                with self.assertRaisesRegex(shaders.ShaderError, "program pair.*link failed") as caught:
                    shaders.link_program(bad, self.tools, target=target)
                for detail in ("Types must match", "included.glsl:2: vert out flat vec3 shade at location 2",
                               "included.glsl:2: frag in flat vec4 shade at location 2"):
                    self.assertIn(detail, str(caught.exception))
            with self.subTest(target=target, case="macro"):
                fixture = dataclasses.replace(shaders.MANIFEST.dual_fixture, defines=("123 2u", unit.defines[1]))
                bad = shaders.dual_fixture(dataclasses.replace(shaders.MANIFEST, dual_fixture=fixture))
                message = r"shader_programs.json \[dual_compute defines\]:1: error: '#define'"
                with self.assertRaisesRegex(shaders.ShaderError, message):
                    shaders.compile_unit(bad.units[0], self.tools, target=target, program=bad)
            with self.subTest(target=target, case="generated constant"):
                constants = "config_constants.gen.glsl"
                # Only mutate a copy. A macro expansion is diagnosed at its use.
                generated = shaders.read_source(ROOT / "res/shaders" / constants)
                generated = generated.replace("LUMIN_MOONLIGHT_COLOR vec3(0.6, 0.7, 1.0)",
                                              "LUMIN_MOONLIGHT_COLOR BROKEN_CONSTANT")
                source = shaders.expand_source("fixture.frag", {
                    "fixture.frag": '#version 450 core\n#include "config_constants.gen.glsl"\n'
                                    "layout(location=0) out float color;\nvoid main(){ color = LUMIN_MOONLIGHT_COLOR; }\n",
                    constants: generated}, set())
                defines, source = shaders.apply_variant("fixture.frag", "frag", source, shaders.MANIFEST.variants["ids"], "")
                bad = shaders.Unit("fixture.frag", "frag", defines, source, "ids")
                variant = shaders.Program("constant", (bad,), "ids", program.targets, "constant.v1")
                with self.assertRaisesRegex(shaders.ShaderError, "fixture.frag:4: error: .*BROKEN_CONSTANT") as caught:
                    shaders.compile_unit(bad, self.tools, target=target, program=variant)
                self.assertIn("config_constants.gen.glsl:5: definition of LUMIN_MOONLIGHT_COLOR", str(caught.exception))
        if not SHADER_TOOLS:
            self.assertEqual(self.compute_inputs, [unit.source.text.encode()] * 4)
            self.assertEqual(len(self.validated), 6)  # compute twice, pair linked and two standalone stages
        # Corrupt the actual compiler output as it is read, before validation.
        # A successful exit from glslang must never publish an unchecked stage.
        read = Path.read_bytes

        def corrupt(path):
            data = read(path)
            return bytes(4) + data[4:] if path.stem in ("comp", "frag") else data

        for spec, link in ((program, False), (self.graphics(), True)):
            with self.subTest(case="module word", link=link), patch.object(Path, "read_bytes", corrupt):
                failure = re.escape(spec.units[-1].name) + r".*spirv-val.*word 0.*Invalid SPIR-V magic"
                with self.assertRaisesRegex(shaders.ShaderError, failure):
                    if link:
                        shaders.link_program(spec, self.tools, target="vulkan")
                    else:
                        shaders.compile_unit(unit, self.tools, target="vulkan", program=spec)

    def test_cli_target_selection(self):
        for target, targets in (("vulkan", ["vulkan"]), ("dual", ["desktop", "vulkan"])):
            argv = ["compile_shaders.py", "--target", target]
            with patch.object(sys, "argv", argv), redirect_stderr(io.StringIO()) as error:
                self.assertEqual(shaders.main(), 1)
                self.assertIn("require --shader-tools", error.getvalue())
            with patch.object(sys, "argv", [*argv, "--shader-tools", "tools"]), \
                    patch.object(shaders, "host_tools", return_value=self.tools), \
                    patch.object(shaders, "compile_unit", return_value="") as compile_one, \
                    patch.object(shaders, "link_program", return_value="") as link_one, \
                    redirect_stdout(io.StringIO()) as output:
                self.assertEqual(shaders.main(), 0)
                for call, desktop_count in ((compile_one, 121), (link_one, 79)):
                    self.assertEqual([c.kwargs["target"] for c in call.call_args_list if "target" in c.kwargs], targets)
                    self.assertEqual(call.call_count, len(targets) + (desktop_count if target == "dual" else 0))
                self.assertIn("dual_compute for vulkan1.3", output.getvalue())

    def test_program_metadata_and_artifact_identity(self):
        _, programs, _ = ShaderLinkTests().repository_programs()
        foliage = [p for p in programs if p.name == "foliage"]
        host = shaders.read_source(ROOT / "src/luminumbra_client/rendering/passes/FoliagePass.cpp")
        for program in foliage:
            self.assertEqual(program.feedback, ("VS_OUT.worldPos", "VS_OUT.heightT", "gl_Position"))
            self.assertIn("{" + ", ".join(json.dumps(name) for name in program.feedback) + "}", host)
        self.assertEqual(len(foliage), 2)
        self.assertEqual(next(p for p in programs if p.name == "g_buffer").layout_id, "gbuffer_geometry")
        self.assertTrue(all(p.targets == ("desktop",) for p in programs))
        with self.assertRaisesRegex(shaders.ShaderError, "desktop"):
            shaders.link_program(foliage[0], self.tools, target="vulkan")
        program = self.graphics()
        unit = program.units[0]
        self.assertEqual(unit.stage_io[0].interpolation, "flat")
        self.assertEqual(unit.stage_io[0].location, 2)

        def key(stage=unit, spec=program, tools=self.tools, target="vulkan"):
            return shaders.artifact_key(stage, spec, tools, target)

        base = key()
        self.assertEqual(base, key())
        self.assertEqual(base.options, ("-V", "--target-env", "vulkan1.3", "-e", "main", "--stdin", "-S", "vert"))
        self.assertEqual(base.validation_options, ("--target-env", "vulkan1.3"))
        self.assertNotEqual(base.layout_sha256, key(spec=self.graphics(broken=True)).layout_sha256)
        for other in (key(target="desktop"), key(spec=dataclasses.replace(program, feedback=("shade",))),
                      key(spec=dataclasses.replace(program, layout_id="other")),
                      key(stage=dataclasses.replace(unit, defines=("A", "B"))),
                      key(stage=dataclasses.replace(unit, source=dataclasses.replace(unit.source, text=unit.source.text + "\n"))),
                      key(tools=dataclasses.replace(self.tools, builds=("other",)))):
            self.assertNotEqual(base, other)
        self.assertNotEqual(key(stage=dataclasses.replace(unit, defines=("A", "B"))),
                            key(stage=dataclasses.replace(unit, defines=("B", "A"))))

    def test_target_refusals(self):
        for field, bad in (("entry", "other"), ("stage", "frag"), ("layout_id", ""),
                           ("targets", ["desktop"]), ("feedback", ["unexpected"])):
            data = manifest_data()
            data["dual_fixture"][field] = bad
            with self.subTest(field=field), self.assertRaisesRegex(shaders.ShaderError, "dual_fixture"):
                shaders.manifest_from_dict(data)
        fixture = shaders.dual_fixture()
        with self.assertRaisesRegex(shaders.ShaderError, "pinned"):
            shaders.link_program(fixture, "glslangValidator", target="vulkan")
        with self.assertRaisesRegex(shaders.ShaderError, "unsupported shader target"):
            shaders.compile_unit(fixture.units[0], self.tools, target="unknown")
        with patch.object(shaders.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "")):
            with self.assertRaisesRegex(shaders.ShaderError, "missing vulkan1.3 output"):
                shaders.link_program(fixture, self.tools, target="vulkan")


class ShaderAbiTests(unittest.TestCase):
    def setUp(self):
        import reflect_shader as abi
        self.abi = abi
        self.cross = {
            "entryPoints": [{"name": "main", "mode": "frag"}],
            "types": {"_9": {"name": "Data", "members": [
                {"name": "weights", "type": "mat3", "offset": 0, "array": [2],
                 "array_stride": 48, "matrix_stride": 16, "row_major": True},
                {"name": "bias", "type": "float", "offset": 96}]}},
            "ubos": [{"name": "Data", "type": "_9", "block_size": 112, "set": 1, "binding": 3}],
            "textures": [{"name": "layers", "type": "usampler2DArray", "set": 1, "binding": 1, "array": [2]},
                         {"name": "depth", "type": "samplerCubeShadow", "set": 2, "binding": 0}],
            "images": [{"name": "target", "type": "iimage3D", "set": 1, "binding": 4, "writeonly": True}],
            "outputs": [{"name": "pixel", "type": "uvec4", "location": 1}],
        }
        self.layout = abi.normalize_stage(self.cross, "frag", program="fixture")
        self.expected = copy.deepcopy(self.layout)
        for item in self.expected["io"] + self.expected["resources"]:
            item.update(required=True, reason="")
        for item in self.expected["resources"]:
            item["gl_slot"] = 3 if item["name"] == "depth" else 0
            if item["kind"] == "uniform_block":
                item["default_bytes"] = [0] * 112
                for member in item["members"]:
                    member.update(required=True, reason="")

    def test_cross_contract(self):
        resources = {item["name"]: item for item in self.layout["resources"]}
        self.assertEqual((resources["layers"]["scalar"], resources["layers"]["dimension"],
                          resources["layers"]["count"]), ("uint", "2DArray", 2))
        self.assertTrue(resources["depth"]["comparison"])
        self.assertEqual((resources["target"]["access"], resources["target"]["scalar"]), ("write", "int"))
        self.assertEqual(resources["Data"]["members"][0]["major"], "row")
        self.abi.validate_layout(self.layout, self.expected)
        for group, field, value, diagnostic in (
                ("textures", "type", "usampler3D", "layers.*dimension"),
                ("textures", "type", "isampler2DArray", "layers.*scalar"),
                ("textures", "binding", 5, "layers.*binding"),
                ("textures", "array", [3], "layers.*count"),
                ("members", "matrix_stride", 32, "weights.*matrix_stride"),
                ("outputs", "location", 0, "pixel.*location"),
                ("ubos", "block_size", 128, "Data.*block_size"),
                ("images", "writeonly", False, "target.*access")):
            with self.subTest(field=diagnostic), self.assertRaisesRegex(shaders.ShaderError, "frag.*" + diagnostic):
                bad = copy.deepcopy(self.cross)
                rows = bad["types"]["_9"]["members"] if group == "members" else bad[group]
                rows[0][field] = value
                self.abi.validate_layout(self.abi.normalize_stage(bad, "frag", program="fixture"), self.expected)
        self.cross["types"]["_9"]["members"].pop()
        stripped = self.abi.normalize_stage(self.cross, "frag", program="fixture")
        with self.assertRaisesRegex(shaders.ShaderError, "frag.*bias"):
            self.abi.validate_layout(stripped, self.expected)
        block = next(item for item in self.expected["resources"] if item["name"] == "Data")
        block["members"][1]["required"] = False
        with self.assertRaisesRegex(shaders.ShaderError, "frag.*bias.*reason"):
            self.abi.validate_layout(stripped, self.expected)
        block["members"][1]["reason"] = "Inactive in this variant"
        self.abi.validate_layout(stripped, self.expected)

    def test_corrupt_block_cannot_validate_itself(self):
        for group, index, field, value in (("members", 1, "offset", 16), ("members", 0, "array_stride", 32),
                                            ("members", 0, "matrix_stride", 8), ("ubos", 0, "block_size", 80)):
            with self.subTest(field=field), self.assertRaisesRegex(shaders.ShaderError, "frag.*Data"):
                bad = copy.deepcopy(self.cross)
                rows = bad["types"]["_9"]["members"] if group == "members" else bad[group]
                rows[index][field] = value
                self.abi.normalize_stage(bad, "frag", program="fixture")

    def test_invalid_declarations(self):
        for change in ("duplicate", "overlap", "limit", "padding", "extra", "set", "binding", "unknown"):
            with self.subTest(change=change), self.assertRaises(shaders.ShaderError):
                expected = copy.deepcopy(self.expected)
                resources = {item["name"]: item for item in expected["resources"]}
                if change == "duplicate":
                    expected["resources"].append(resources["depth"])
                elif change == "overlap":
                    resources["depth"]["gl_slot"] = 1
                elif change == "limit":
                    resources["layers"]["gl_slot"] = 15
                elif change == "padding":
                    resources["Data"]["default_bytes"].pop()
                elif change == "extra":
                    expected["resources"].pop()
                elif change == "set":
                    resources["target"]["set"] = 4
                elif change == "binding":
                    resources["target"]["binding"] = 1
                else:
                    expected["ignored"] = True
                self.abi.validate_layout(self.layout, expected)
        for key, value in (("push_constants", [{}]), ("entryPoints", []), ("textures", [{"name": "missing"}])):
            with self.subTest(key=key), self.assertRaises(shaders.ShaderError):
                self.abi.normalize_stage({**self.cross, key: value}, "frag", program="fixture")


class ShaderToolIdentityTests(unittest.TestCase):
    def test_pinned_report_and_host_binaries(self):
        import stage_shader_tools as stager

        lock = stager.load_lock(ROOT / "vendor/shader-tools.lock.json")
        pins = [{k: p[k] for k in ("name", "version", "commit", "sha256")} for p in lock["projects"]]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            report = root / "shader-tools-report.json"
            report.write_text(json.dumps({"schema": 1, "pins": pins[:-1], "tools": []}), encoding="utf-8")
            with patch.object(shaders.subprocess, "run") as run:
                with self.assertRaisesRegex(shaders.ShaderError, "pinned"):
                    shaders.host_tools(root)
                run.assert_not_called()
            records = []
            (root / "host/bin").mkdir(parents=True)
            for name, args in stager.TOOLS:
                records.append({"tool": name, "arguments": list(args), "first_line": name})
                (root / "host/bin" / (name + (".exe" if os.name == "nt" else ""))).write_bytes(name.encode())
            report.write_text(json.dumps({"schema": 1, "pins": pins, "tools": records}), encoding="utf-8")

            def version(command, **kwargs):
                self.assertEqual(Path(command[0]).parent, root.resolve() / "host/bin")
                return subprocess.CompletedProcess(command, 0, Path(command[0]).stem)

            with patch.object(shaders.subprocess, "run", side_effect=version):
                tools = shaders.host_tools(root)
                self.assertEqual(len(tools.builds), 3)
                self.assertIn("spirv-cross", tools.builds[-1])
            with patch.object(shaders.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "other")):
                with self.assertRaisesRegex(shaders.ShaderError, "glslangValidator: build differs"):
                    shaders.host_tools(root)


class ShaderLinkTests(unittest.TestCase):
    def registry(self, entries='{"fixture", "fixture.vert", "fixture.frag"}'):
        return 'std::vector<ShaderProgramSpec> PipelineProgramSpecs() { return {' + entries + '}; }'

    def units(self):
        texts = {
            "fixture.vert": "#version 450 core\nout vec3 color;\nvoid main() { color = vec3(1); gl_Position = vec4(0); }\n",
            "fixture.frag": "#version 450 core\nin vec3 color;\nout vec4 pixel;\nvoid main() { pixel = vec4(color, 1); }\n",
        }
        return [shaders.Unit(name, name.rsplit('.', 1)[1], (), shaders.raw_source(name, text))
                for name, text in texts.items()]

    def layouts(self, entries='{"fixture", "res/shaders/fixture.vert", "res/shaders/fixture.frag", {}}'):
        return f"v.push_back({entries});"

    def link(self, units, registry=None, layouts=None, manifest=None):
        return shaders.link_programs(units, registry or self.registry(), layouts or self.layouts(),
                                     manifest or fixture_manifest())

    def repository_programs(self):
        sources = shaders.inventory(ROOT / "res/shaders")
        units = shaders.compile_units(sources)
        registry = shaders.read_source(ROOT / "test/rendering/pipeline_program_specs.h")
        layouts = shaders.read_source(ROOT / "src/luminumbra_client/rendering/PassShaderLayouts.cpp")
        return units, shaders.link_programs(units, registry, layouts), registry

    def test_every_registered_program_and_compiled_permutation_is_linked(self):
        units, programs, registry = self.repository_programs()
        self.assertEqual({(unit.name, unit.variant) for program in programs for unit in program.units},
                         {(unit.name, unit.variant) for unit in units})
        names = {program.name for program in programs}
        self.assertEqual(names, {name for name, _ in shaders.registry_entries(registry)} |
                         {unit.name[:-5] for unit in units if unit.stage == "comp"})
        self.assertEqual(len(programs), 79)
        # Ladder (3 programs), IDs, surface and their combined forms; one IDs variant for each
        # forward/material program, plus the capture-only ID, shadow, lighting and view variants.
        self.assertEqual(sum(bool(program.variant) for program in programs), 32)
        # The live particle billboard program has no geometry stage; only the legacy program does.
        geometry = [program for program in programs if any(unit.stage == "geom" for unit in program.units)]
        self.assertEqual([(program.name, program.variant) for program in geometry], [("magical_particles", "")])
        self.assertEqual(sum(program.units[0].stage == "comp" for program in programs), 10)
        for program in programs:
            for unit in program.units:
                self.assertTrue(any(unit is compiled for compiled in units))

    def test_native_link_smoke_expects_every_offline_program(self):
        """RenderSmokeTest.ShaderProgramManifestVariantsLink pins the same program count.

        A new manifest variant once updated this suite but not the native pin, so the
        drift only showed in the Linux GCC shard after a full build.
        """
        _, programs, _ = self.repository_programs()
        native = read_smoke_source()
        start = native.index("TEST(RenderSmokeTest, ShaderProgramManifestVariantsLink)")
        end = native.find("\nTEST(", start + 1)
        pins = re.findall(r"EXPECT_EQ\(linked,\s*(\d+)u\);", native[start:end if end > 0 else None])
        self.assertEqual(len(pins), 1, "expected one linked-program pin in the native smoke test")
        self.assertEqual(int(pins[0]), len(programs),
                         "render_smoke_test.cpp ShaderProgramManifestVariantsLink pins a different "
                         "program count than the shader manifest links offline")

    def test_combined_ladder_selects_ladder_vertex(self):
        """GBufferDiagnosticCapture::variant builds every stage with IDs then ladder."""
        _, programs, _ = self.repository_programs()
        combined = (*shaders.DIAGNOSTIC_DEFINES, *shaders.LADDER_DEFINES)
        for name, vertex in (("g_buffer", "g_buffer.vert"), ("instanced_mesh_gbuffer", "instanced_mesh.vert"),
                             ("skinned_mesh_gbuffer", "skinned_mesh.vert")):
            with self.subTest(program=name):
                selected = [program for program in programs if program.name == name and
                            any(unit.stage == "frag" and unit.defines == combined for unit in program.units)]
                self.assertEqual(len(selected), 1)
                stage = next(unit for unit in selected[0].units if unit.stage == "vert")
                self.assertEqual((stage.name, stage.defines), (vertex, combined))
                text = stage.source.text.replace("\r\n", "\n")
                self.assertIn("#define LUMIN_DIAG_IDS 1\n#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line ", text)

    def test_every_variant_reaches_every_non_geometry_stage_of_its_programs(self):
        units, programs, _ = self.repository_programs()
        for program in programs:
            for unit in program.units:
                with self.subTest(program=program.name, variant=program.variant, stage=unit.name):
                    self.assertEqual(unit.variant, program.variant if unit.stage != "geom" else "")
                    if program.variant and unit.stage != "geom":
                        self.assertTrue(unit.defines)
        # A vertex stage shared between programs is built once per variant, never reused across variants.
        keys = [(unit.name, unit.variant) for unit in units]
        self.assertEqual(len(keys), len(set(keys)))

    def test_missing_program_stage_and_variant_are_refused(self):
        units = self.units()
        for entries in ('{"other", "other.vert", "other.frag"}', ''):
            with self.subTest(entries=entries), self.assertRaises(shaders.ShaderError):
                self.link(units, self.registry(entries))
        with self.assertRaisesRegex(shaders.ShaderError, "missing from link set.*unused.vert"):
            self.link([*units, shaders.Unit("unused.vert", "vert", shaders.LADDER_DEFINES,
                                            shaders.raw_source("unused.vert", VALID), "ladder")])
        with self.assertRaisesRegex(shaders.ShaderError, "registered stage missing.*fixture.frag"):
            self.link(units[:1])
        with self.assertRaisesRegex(shaders.ShaderError, "registered stage missing"):
            self.link([])
        with self.assertRaisesRegex(shaders.ShaderError, "duplicate shader permutation"):
            self.link([*units, units[0]])
        # A newly registered pair must be in the manifest even when all its stages were
        # already compiled for other programs. Stage coverage alone is insufficient.
        registry = self.registry('{"fixture", "fixture.vert", "fixture.frag"},'
                                 '{"new_program", "fixture.vert", "fixture.frag"}')
        with self.assertRaisesRegex(shaders.ShaderError, "missing_from_manifest=\\['new_program'\\]"):
            self.link(units, registry)
        with self.assertRaisesRegex(shaders.ShaderError, "pass layout program missing"):
            self.link(units, layouts=self.layouts() + self.layouts(
                '{"new", "res/shaders/new.vert", "res/shaders/fixture.frag", {}}'))

    def test_registry_and_manifest_must_agree_in_both_directions(self):
        units = self.units()
        self.assertEqual([program.name for program in self.link(units)], ["fixture"])
        # Manifest program with no registry entry (stale manifest row).
        with self.assertRaisesRegex(shaders.ShaderError, "missing_from_registry=\\['fixture'\\]"):
            self.link(units, self.registry('{"other", "other.vert", "other.frag"}'))
        # Same name but different stages (e.g. a geometry stage appeared in the registry).
        with self.assertRaisesRegex(shaders.ShaderError, "stage_mismatch=\\['fixture'\\]"):
            self.link(units, self.registry('{"fixture", "fixture.vert", "fixture.frag", "fixture.geom"}'))
        # Unregistered (compute) manifest rows are exempt from the registry.
        data = fixture_data(**{"stage_files": {"vert": ["fixture.vert"], "frag": ["fixture.frag"],
                                              "comp": ["k.comp"], "geom": []}})
        data["programs"].append({"name": "k", "stages": ["k.comp"], "registered": False,
                                 "layouts": [], "variants": []})
        compute = shaders.Unit("k.comp", "comp", (), shaders.raw_source("k.comp", VALID))
        programs = self.link([*units, compute], manifest=shaders.manifest_from_dict(data))
        self.assertEqual([program.name for program in programs], ["fixture", "k"])

    def test_layout_ids_must_agree_in_both_directions(self):
        units = self.units()
        for layouts, reason in (
                (self.layouts('{"renamed", "res/shaders/fixture.vert", "res/shaders/fixture.frag", {}}'),
                 "layouts=\\['renamed'\\].*stale_manifest_layouts=\\['fixture'\\]"),
                (self.layouts('{"fixture", "res/shaders/fixture.vert", "res/shaders/other.frag", {}}'),
                 "layouts=\\['fixture'\\]")):
            with self.subTest(layouts=layouts), self.assertRaisesRegex(shaders.ShaderError, reason):
                self.link(units, layouts=layouts)
        with self.assertRaisesRegex(shaders.ShaderError, "duplicate pass layout id"):
            self.link(units, layouts=self.layouts() + self.layouts())

    def test_registry_refuses_unknown_partial_empty_duplicate_and_computed_entries(self):
        for registry in ("", self.registry(""), self.registry('register_program()'),
                         self.registry('{"fixture", "fixture.vert"}'),
                         self.registry('{"fixture", "fixture.vert", "fixture.frag", nullptr}'),
                         self.registry('{"fixture", "../fixture.vert", "fixture.frag"}'),
                         self.registry('{"fixture", "fixture.vert", "fixture.frag"}, garbage'),
                         self.registry('garbage, {"fixture", "fixture.vert", "fixture.frag"}'),
                         self.registry('{"fixture", "fixture.vert", "fixture.frag"},'
                                       '{"fixture", "fixture.vert", "fixture.frag"}')):
            with self.subTest(registry=registry), self.assertRaises(shaders.ShaderError):
                shaders.registry_entries(registry)
        registry = self.registry('// ignored\r\n{"fixture", /* comment */ "fixture.vert", "fixture.frag"},')
        self.assertEqual(shaders.registry_entries(registry), [("fixture", ("fixture.vert", "fixture.frag"))])
        with patch.object(shaders, "MAX_ENTRIES", 0):
            with self.assertRaisesRegex(shaders.ShaderError, "registry entry bound"):
                shaders.registry_entries(self.registry())

    def test_derived_layout_pairs_and_unknown_layout_forms(self):
        base = 'v.push_back({"base", "res/shaders/base.vert", "res/shaders/base.frag", {}});'
        loop = ('const auto original = v.back(); '
                'for (const auto& mesh : {std::pair{"mesh", "res/shaders/mesh.vert"}}) {'
                'auto entry = original; entry.vert = mesh.second; v.push_back(std::move(entry)); }')
        self.assertEqual(shaders.layout_pairs(base + loop),
                         {("base.vert", "base.frag"), ("mesh.vert", "base.frag")})
        for text in ("", '"res/shaders/unknown.vert"', base + '"res/shaders/base.vert"',
                     loop, base + loop.replace("entry.vert = mesh.second;", ""),
                     base + loop.replace("mesh.vert", "../mesh.vert"),
                     base + loop.replace("entry.vert = mesh.second;", 'entry.frag = "res/shaders/base.frag";')):
            with self.subTest(text=text), self.assertRaises(shaders.ShaderError):
                shaders.layout_pairs(text)
        self.assertEqual(shaders.layout_pairs(base + '// "res/shaders/ignored.vert"\n'),
                         {("base.vert", "base.frag")})

    def test_variant_applies_to_every_stage_of_the_program(self):
        units = self.units()
        manifest = fixture_manifest({"ladder": LADDER})
        variants = [shaders.Unit(unit.name, unit.stage, shaders.LADDER_DEFINES, unit.source, "ladder")
                    for unit in units]
        programs = self.link([*units, *variants], manifest=manifest)
        self.assertEqual([(program.variant, program.units) for program in programs],
                         [("", tuple(units)), ("ladder", tuple(variants))])
        # The base vertex stage is never reused in a variant program (the defect this card repairs).
        with self.assertRaisesRegex(shaders.ShaderError, "registered stage missing.*fixture.vert.*ladder"):
            self.link([*units, variants[1]], manifest=manifest)

    def test_matching_and_mismatched_interfaces(self):
        units = self.units()
        program = shaders.Program("fixture", tuple(units))
        fragment = units[1]
        mismatched = shaders.Unit(fragment.name, fragment.stage, (),
                                  shaders.raw_source(fragment.name, fragment.source.text.replace(
                                      "in vec3 color", "in vec4 color").replace("vec4(color, 1)", "color")))
        broken = shaders.Program("fixture", (units[0], mismatched))
        if VALIDATOR:
            for unit in broken.units:
                shaders.compile_unit(unit, VALIDATOR)
            shaders.link_program(program, VALIDATOR)
            with self.assertRaisesRegex(shaders.ShaderError, "program fixture.*link failed") as caught:
                shaders.link_program(broken, VALIDATOR)
            self.assertIn("color", str(caught.exception))
        else:
            self.check_link_invocation(program, 0, "")
            self.check_link_invocation(broken, 3, "ERROR: color: vertex/fragment type mismatch\n")

    def check_link_invocation(self, program, status, diagnostic):
        captured = []

        def validate(command, **kwargs):
            self.assertEqual(command[:3], ["validator", "-d", "-l"])
            self.assertFalse(kwargs.get("shell", False))
            self.assertEqual(len(command[3:]), len(program.units))
            for path, unit in zip(command[3:], program.units):
                captured.append(Path(path))
                self.assertEqual(Path(path).suffix, '.' + unit.stage)
                self.assertEqual(Path(path).read_bytes(), unit.source.text.encode("utf-8"))
            return subprocess.CompletedProcess(command, status, diagnostic)

        with patch.object(shaders.subprocess, "run", side_effect=validate):
            if status:
                with self.assertRaisesRegex(shaders.ShaderError, "program fixture.*link failed") as caught:
                    shaders.link_program(program, "validator")
                self.assertIn(diagnostic, str(caught.exception))
            else:
                self.assertEqual(shaders.link_program(program, "validator"), diagnostic)
        self.assertTrue(captured)
        self.assertTrue(all(not path.exists() for path in captured))

    def test_link_preserves_prepared_sources_compute_geometry_and_variant_diagnostics(self):
        units = self.units()
        units[0] = shaders.Unit(units[0].name, "vert", shaders.LADDER_DEFINES,
                               shaders.raw_source(units[0].name, "#version 450 core\r\n#define X 1\r\n"))
        self.check_link_invocation(shaders.Program("fixture", tuple(units)), 1, "")
        geometry = shaders.Unit("fixture.geom", "geom", (), shaders.raw_source("fixture.geom", VALID))
        self.check_link_invocation(shaders.Program("fixture", (*units, geometry)), 0, "WARNING: retained\n")
        compute = shaders.Unit("fixture.comp", "comp", (), shaders.raw_source("fixture.comp", VALID))
        self.check_link_invocation(shaders.Program("fixture", (compute,)), 0, "")

    def test_link_diagnostics_map_includes_and_never_expose_temporary_paths(self):
        units = self.units()
        units[1] = shaders.Unit(units[1].name, "frag", shaders.LADDER_DEFINES,
                               shaders.Source(VALID, (("included.glsl", 7),)))

        def validate(command, **_kwargs):
            return subprocess.CompletedProcess(command, 1,
                                               f"ERROR: {command[-1]}:1: broken\n"
                                               f"WARNING: {command[-1]}:0: unknown\n")

        with patch.object(shaders.subprocess, "run", side_effect=validate):
            with self.assertRaisesRegex(shaders.ShaderError, "program fixture.*LUMINUMBRA_FAR_WORLD_LADDER 1") as caught:
                shaders.link_program(shaders.Program("fixture", tuple(units)), "validator")
        diagnostic = str(caught.exception)
        for expected in ("included.glsl:7: error: broken", "fixture.frag:0: warning: unknown",
                         "vert=fixture.vert", "frag=fixture.frag"):
            self.assertIn(expected, diagnostic)
        self.assertNotIn(tempfile.gettempdir(), diagnostic)

    def test_cli_runs_every_link_and_reports_all_link_failures(self):
        program = shaders.Program("fixture", tuple(self.units()))
        for results, status in ((["warning\n", ""], 0),
                                ([shaders.ShaderError("first link"), shaders.ShaderError("second link")], 1)):
            with patch.object(sys, "argv", ["compile_shaders.py"]), \
                    patch.object(shaders, "inventory", return_value={}), \
                    patch.object(shaders, "compile_units", return_value=[]), \
                    patch.object(shaders, "link_programs", return_value=[program, program]), \
                    patch.object(shaders, "link_program", side_effect=results) as link_one, \
                    redirect_stdout(io.StringIO()) as output, redirect_stderr(io.StringIO()) as error:
                self.assertEqual(shaders.main(), status)
                self.assertEqual(link_one.call_count, 2)
                if status:
                    self.assertIn("first link", error.getvalue())
                    self.assertIn("second link", error.getvalue())
                else:
                    self.assertIn("linked 2 program permutations", output.getvalue())
                    self.assertIn("warning", output.getvalue())

    def test_link_timeout_missing_validator_and_write_failure_cleanup(self):
        program = shaders.Program("fixture", tuple(self.units()))
        for failure in (OSError("missing validator"), subprocess.TimeoutExpired("validator", 30)):
            with self.subTest(failure=failure), patch.object(shaders.subprocess, "run", side_effect=failure):
                with self.assertRaises(type(failure)):
                    shaders.link_program(program, "validator")
        with patch.object(Path, "write_bytes", side_effect=PermissionError("denied")), \
                patch.object(shaders.subprocess, "run") as run:
            with self.assertRaises(PermissionError):
                shaders.link_program(program, "validator")
            run.assert_not_called()


class ShaderManifestTests(unittest.TestCase):
    """The manifest is reviewed data: every drift direction is refused with the entry named."""

    def mutated(self, change):
        data = manifest_data()
        change(data)
        return shaders.manifest_from_dict(data)

    def test_repository_manifest_loads_and_mirrors_the_registry(self):
        manifest = shaders.load_manifest()
        self.assertEqual(len(manifest.programs), 47)
        registry = shaders.read_source(ROOT / "test/rendering/pipeline_program_specs.h")
        self.assertEqual({program.name: program.stages for program in manifest.programs if program.registered},
                         dict(shaders.registry_entries(registry)))
        self.assertEqual(sorted(manifest.variants), sorted(
            ["ladder", "ladder_flat", "ids", "ids_ladder", "surface", "surface_ladder", "zero_ids", "shadow_caster", "body_caster",
             "contributions", "views", "views_read_only", "measure_work"]))

    def test_manifest_structure_refusals(self):
        def duplicate_program(data):
            data["programs"].append(copy.deepcopy(data["programs"][0]))

        def duplicate_stage_file(data):
            data["stage_files"]["vert"].append("basic.vert")

        def duplicate_layout(data):
            data["programs"][1]["layouts"] = copy.deepcopy(data["programs"][2]["layouts"])

        def unknown_file(data):
            data["programs"][0]["stages"][1] = "ghost.frag"

        def wrong_suffix(data):
            data["stage_files"]["frag"].append("extra.vert")

        def unlinked_file(data):
            data["stage_files"]["frag"].append("orphan.frag")

        def stale_variant(data):
            data["variants"]["unused"] = {"defines": ["UNUSED 1"], "origin": "x.cpp"}

        def unknown_variant(data):
            data["programs"][0]["variants"].append("ghost")

        def geometry_variant(data):
            next(p for p in data["programs"] if p["name"] == "magical_particles")["variants"].append("ids")

        def stale_exception(data):
            data["exceptions"].append({"file": "basic.vert", "reason": "no longer an exception"})

        def duplicate_exception(data):
            data["exceptions"].append(copy.deepcopy(data["exceptions"][0]))

        def unlinked_include(data):
            data["includes"].append("lonely.glsl")

        def unknown_edge_target(data):
            data["include_edges"]["debug_view.frag"].append("ghost.glsl")

        def compute_edge(data):
            data["include_edges"]["hiz_pyramid.comp"] = ["far_world_position.glsl"]

        def unknown_key(data):
            data["surprise"] = 1

        def bad_schema(data):
            data["schema"] = "luminumbra.shader_programs.v0"

        for change, reason in (
                (duplicate_program, "duplicate program basic"), (duplicate_stage_file, "duplicate entries.*basic.vert"),
                (duplicate_layout, "duplicate layout id"), (unknown_file, "ghost.frag"),
                (wrong_suffix, "wrong stage suffix"), (unlinked_file, "unlinked shader files.*orphan.frag"),
                (stale_variant, "stale variants.*unused"), (unknown_variant, "unknown variants.*ghost"),
                (geometry_variant, "geometry programs have no runtime define variants"),
                (stale_exception, "stale exception basic.vert"), (duplicate_exception, "duplicate exception"),
                (unlinked_include, "unlinked include files.*lonely.glsl"),
                (unknown_edge_target, "unknown files.*ghost.glsl"), (compute_edge, "cannot hold includes"),
                (unknown_key, "unknown keys=\\['surprise'\\]"), (bad_schema, "schema must be")):
            with self.subTest(change=change.__name__), self.assertRaisesRegex(shaders.ShaderError, reason):
                self.mutated(change)

    def test_unknown_file_and_stale_exception_are_refused_by_the_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ShaderInventoryTests.make_inventory(self, root)
            shaders.inventory(root)
            (root / "unreviewed.frag").write_text(VALID, encoding="utf-8")
            with self.assertRaisesRegex(shaders.ShaderError, "uncovered=\\['unreviewed.frag'\\]"):
                shaders.inventory(root)
            (root / "unreviewed.frag").unlink()
            # The pilot files are exceptions only while they exist: a deleted one is a stale exception.
            (root / "pilot/ssao.frag.hlsl").unlink()
            with self.assertRaisesRegex(shaders.ShaderError, "stale_exceptions=\\['pilot/ssao.frag.hlsl'\\]"):
                shaders.inventory(root)
            # Dropping the exception row while the pilot file survives leaves it uncovered.
            (root / "pilot/ssao.frag.hlsl").write_text(VALID, encoding="utf-8")
            manifest = self.mutated(lambda data: data["exceptions"].pop())
            with self.assertRaisesRegex(shaders.ShaderError, "uncovered=\\['pilot/ssao.frag.hlsl'\\]"):
                shaders.inventory(root, manifest)

    def test_wrong_include_location_is_refused(self):
        sources = shaders.inventory(ROOT / "res/shaders")
        added = dict(sources)
        added["basic.vert"] = '#version 450 core\n#include "far_world_position.glsl"\nvoid main() {}\n'
        with self.assertRaisesRegex(shaders.ShaderError, "include locations differ.*basic.vert"):
            shaders.compile_units(added)
        removed = dict(sources)
        # Sources keep their checkout line endings (CRLF on Windows runners).
        stripped = re.sub(r'#include "far_world_position\.glsl"\r?\n', "",
                          removed["debug_view.frag"], count=1)
        self.assertNotEqual(stripped, removed["debug_view.frag"], "include line not found")
        removed["debug_view.frag"] = stripped
        with self.assertRaisesRegex(shaders.ShaderError, "include locations differ.*debug_view.frag"):
            shaders.compile_units(removed)

    def test_unlinked_permutation_and_missing_unit_are_refused(self):
        units = shaders.compile_units(shaders.inventory(ROOT / "res/shaders"))
        registry = shaders.read_source(ROOT / "test/rendering/pipeline_program_specs.h")
        layouts = shaders.read_source(ROOT / "src/luminumbra_client/rendering/PassShaderLayouts.cpp")
        stray = shaders.Unit("g_buffer.vert", "vert", ("STRAY 1",), units[0].source, "stray")
        with self.assertRaisesRegex(shaders.ShaderError, "missing from link set.*stray"):
            shaders.link_programs([*units, stray], registry, layouts)
        victim = next(unit for unit in units if (unit.name, unit.variant) == ("skinned_mesh.vert", "ids_ladder"))
        with self.assertRaisesRegex(shaders.ShaderError, "registered stage missing.*skinned_mesh.vert.*ids_ladder"):
            shaders.link_programs([unit for unit in units if unit is not victim], registry, layouts)
        with self.assertRaisesRegex(shaders.ShaderError, "duplicate shader permutation"):
            shaders.link_programs([*units, victim], registry, layouts)

    def test_manifest_variants_match_the_runtime_define_literals(self):
        manifest = shaders.load_manifest()
        for variant in manifest.variants.values():
            text = shaders.read_source(ROOT / variant.origin)
            for define in variant.defines:
                with self.subTest(variant=variant.name, define=define):
                    self.assertIn(f'"{define}' if variant.placement == "after_version" else f"#define {define}", text)
        shader_cpp = shaders.read_source(ROOT / "src/luminumbra_client/rendering/Shader.cpp")
        for define in manifest.variants["zero_ids"].fragment_defines:
            self.assertIn(f'emplace_back("{define}")', shader_cpp)
        self.assertEqual(manifest.variants["measure_work"].placement, "after_first_line")
        scene = shaders.read_source(ROOT / "test/rendering/shader_scene_render_test.cpp")
        self.assertIn('prefix.insert(prefix.find(\'\\n\') + 1, "#define PREFIX_MEASURE_WORK\\n")', scene)

    def test_manifest_define_order_matches_the_runtime(self):
        manifest = shaders.load_manifest()
        targets = shaders.read_source(ROOT / "src/luminumbra_client/rendering/rhi/gl/DiagnosticTargets.cpp")
        self.assertRegex(targets, r'defines\{zero_ids \? "LUMIN_DIAG_ZERO_IDS 1" : "LUMIN_DIAG_IDS 1"\};\s*'
                                  r'if \(ladder\) \{\s*defines.emplace_back\("LUMINUMBRA_FAR_WORLD_LADDER 1"\);')
        self.assertEqual(manifest.variants["ids_ladder"].defines, (*manifest.variants["ids"].defines,
                                                                   *manifest.variants["ladder"].defines))
        debug = shaders.read_source(ROOT / "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp")
        self.assertRegex(debug, r'defines\{"LUMIN_DIAG_SURFACE 1"\};\s*if \(ladder\) \{\s*'
                                r'defines.emplace_back\("LUMINUMBRA_FAR_WORLD_LADDER 1"\);')
        self.assertEqual(manifest.variants["surface_ladder"].defines, (*manifest.variants["surface"].defines,
                                                                       *manifest.variants["ladder"].defines))
        # The three ladder pairs built by GBufferPass, in the order the manifest programs list them.
        gbuffer = shaders.read_source(ROOT / "src/luminumbra_client/rendering/passes/GBufferPass.cpp")
        for program in manifest.programs:
            if "ladder" in program.variants:
                self.assertIn(f'res/shaders/{program.stages[0]}"', gbuffer)
        self.assertEqual(shaders.variant_files(manifest, "ladder"),
                         {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert", "g_buffer.frag"})
        self.assertEqual(shaders.variant_files(manifest, "ladder"), shaders.variant_files(manifest, "surface"))
        self.assertEqual(shaders.variant_files(manifest, "zero_ids"), {"tree_impostor.vert", "tree_impostor.frag"})
        self.assertEqual(shaders.variant_files(manifest, "shadow_caster"), {"shadow_map.vert", "shadow_map.frag"})
        self.assertEqual(shaders.variant_files(manifest, "body_caster"), {"shadow_map.vert", "shadow_map.frag"})
        self.assertEqual(shaders.variant_files(manifest, "contributions"), {"lighting_pass.vert", "lighting_pass.frag"})
        self.assertEqual(shaders.variant_files(manifest, "views"), {"fullscreen_tri.vert", "debug_view.frag"})

    def test_zero_id_wrapper_tail_matches_shader_cpp(self):
        shader_cpp = shaders.read_source(ROOT / "src/luminumbra_client/rendering/Shader.cpp")
        match = re.search(r'fragmentCode \+= ((?:"(?:[^"\\]|\\.)*"\s*)+);', shader_cpp)
        self.assertIsNotNone(match)
        literals = re.findall(r'"((?:[^"\\]|\\.)*)"', match[1])
        tail = "".join(json.loads(f'"{literal}"') for literal in literals)
        self.assertEqual(tail, shaders.MANIFEST.wrapper_tail)

    def test_byte_fixtures_replay_and_refuse_drift(self):
        manifest = shaders.load_manifest()
        self.assertEqual(shaders.check_fixtures(manifest), 12)
        for field, value in (("pre", "x"), ("final", "x"), ("lines", 99)):
            fixtures = list(manifest.fixtures)
            fixtures[0] = dataclasses.replace(fixtures[0], **{field: value})
            drifted = dataclasses.replace(manifest, fixtures=tuple(fixtures))
            with self.subTest(field=field), self.assertRaisesRegex(shaders.ShaderError, "fixture plain_include_lf"):
                shaders.check_fixtures(drifted)
        # CRLF and a missing final newline survive expansion exactly as Shader.cpp loads them.
        crlf = next(fixture for fixture in manifest.fixtures if fixture.name == "crlf_nested_no_final_newline")
        self.assertEqual(crlf.pre.count("\r\n"), 5)
        self.assertFalse(crlf.pre.endswith("\n"))

    def test_native_tests_replay_the_same_manifest(self):
        smoke = read_smoke_source()
        source = shaders.read_source(ROOT / "test/rendering/ShaderSource_test.cpp")
        for text in (smoke, source):
            self.assertIn("tools/ci/shader_programs.json", text)
        self.assertIn("ShaderProgramManifestMatchesRegistry", smoke)
        self.assertIn("ShaderProgramManifestFixturesMatchRuntimeBytes", smoke)
        self.assertIn("ManifestFixturesMatchRuntimeInjection", source)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--validator")
    parser.add_argument("--shader-tools", type=Path)
    options, remaining = parser.parse_known_args()
    SHADER_TOOLS = options.shader_tools
    VALIDATOR = options.validator
    unittest.main(argv=[sys.argv[0], *remaining])
