#!/usr/bin/env python3
"""Deterministic tests and the live repository naming ratchet."""

from collections import Counter
from contextlib import redirect_stderr, redirect_stdout
import errno
import importlib.util
import io
import json
import os
from pathlib import Path
import random
import re
import shlex
import stat
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_naming", Path(__file__).with_name("check_naming.py"))
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def rules(path):
    return [rule for rule, _ in MODULE.path_findings(path)]


def naming_workflow():
    workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    job = re.search(r"^  public-tree:\n(.*?)(?=^  [\w-]+:|\Z)", workflow, re.MULTILINE | re.DOTALL)[1]
    step = next(block for block in re.split(r"(?=^      - name: )", job, flags=re.MULTILINE)
                if block.startswith("      - name: Check naming baseline against PR base\n"))
    return workflow, job, step


class WordTests(unittest.TestCase):
    def test_splits_snake_kebab_camel_and_acronyms(self):
        self.assertEqual(MODULE.words("enhanced_skybox"), ["enhanced", "skybox"])
        self.assertEqual(MODULE.words("EnhancedSkyboxPass"), ["enhanced", "skybox", "pass"])
        self.assertEqual(MODULE.words("GLSLEnhancedV2"), ["glsl", "enhanced", "v", "2"])
        self.assertEqual(MODULE.words("check-isolation-backdrop"), ["check", "isolation", "backdrop"])


class PathRuleTests(unittest.TestCase):
    def test_relative_qualifier_in_any_file_name_is_reported(self):
        self.assertEqual(rules("res/shaders/enhanced_skybox.frag"), ["path-qualifier"])
        self.assertEqual(rules("src/luminumbra_client/rendering/ImprovedShadows.h"), ["path-qualifier"])
        self.assertEqual(rules("tools/perf/better_report.py"), ["path-qualifier"])
        self.assertEqual(rules("data/misc/sample.json"), ["path-qualifier"])

    def test_relative_qualifiers_between_dots_are_reported(self):
        for path, name in (("res/shaders/foo.enhanced.frag", "enhanced"),
                           ("res/shaders/sky.improved.gen.glsl", "improved"),
                           ("res/shaders/pilot/sky.modern.frag.hlsl", "modern"),
                           ("src/a/Widget.fancy.gen.h", "fancy"),
                           ("data/sky.ultimate.schema.json", "ultimate"),
                           ("data/.enhanced", "enhanced"),
                           ("data/enhanced", "enhanced")):
            with self.subTest(path=path):
                self.assertIn(("path-qualifier", name), MODULE.path_findings(path))

    def test_renamed_and_domain_names_are_quiet(self):
        for path in ("res/shaders/skybox.frag", "src/luminumbra_client/rendering/passes/FinalBlitPass.h",
                     "test/fixtures/smoke_artifact/FixedInputs.h", "test/support/UniqueTempPath.h",
                     "test/rendering/FarWorldLegacyIsolation_test.cpp", "cmake/copy_networking_runtime.cmake",
                     "res/shaders/config_constants.gen.glsl", "src/luminumbra_common/core/ConfigConstants.gen.h",
                     "res/shaders/pilot/ssao.frag.hlsl",
                     "tools/blender/authoring/service/luminumbra_author/schemas/meshgen.provenance.v2.schema.json",
                     "data/ui/thumbs/thumb_2.tga", "src/luminumbra_client/main_client.cpp",
                     "tools/blender/authoring/extension/__init__.py"):
            with self.subTest(path=path):
                self.assertEqual(rules(path), [])

    def test_version_markers_on_source_stems_are_reported(self):
        for path in ("src/luminumbra_client/rendering/SkyboxV2.h", "res/shaders/water_2.frag",
                     "tools/ci/compile_shaders_new.py", "tools/ci/old_compile_shaders.py",
                     "res/shaders/water_copy.frag", "test/rendering/tmp_probe_test.cpp",
                     "cmake/deps_v3.cmake"):
            with self.subTest(path=path):
                self.assertIn("path-version-marker", rules(path))

    def test_directory_casing_and_test_suffixes(self):
        self.assertEqual(rules("src/luminumbra_client/ui/Rml_UIManager.h"), ["file-casing"])
        self.assertEqual(rules("src/luminumbra_client/ui/ui_manager.cpp"), ["file-casing"])
        self.assertEqual(rules("res/shaders/SkyBox.frag"), ["file-casing"])
        self.assertEqual(rules("tools/gates/shader-scenes.py"), ["file-casing"])
        for path in ("test/shield/test_world_generation.cpp", "test/common/GameSessionTest.cpp",
                     "test/common/GameSession_Test.cpp", "test/net/socket_tests.cpp", "tools/ci/naming_test.py"):
            with self.subTest(path=path):
                self.assertEqual(rules(path), ["test-file-suffix"])
        for path in ("test/shield/world_generation_test.cpp", "test/common/GameSession_test.cpp",
                     "test/common/CommonLibraryIsa_compile_test.cpp", "test/support/UniqueTempPath.h",
                     "tools/ci/test_check_naming.py", "test/rendering/synthetic_mesh_fixture.cpp"):
            with self.subTest(path=path):
                self.assertEqual(rules(path), [])

    def test_c_abi_header_is_a_permanent_casing_exception(self):
        self.assertEqual(rules("include/luminumbra/abi/luminumbra_abi.h"), [])
        self.assertEqual(rules("include/luminumbra/abi/body_feature.h"), [])
        self.assertEqual(rules("include/luminumbra/abi/luminumbra_abi_extra.h"), ["file-casing"])
        self.assertEqual(rules("src/luminumbra_client/luminumbra_abi.h"), ["file-casing"])

    def test_baseline_entry_for_a_casing_exception_is_stale(self):
        # #1978: the transition tolerance is gone; an exception needs no entry.
        entry = ("file-casing", "include/luminumbra/abi/luminumbra_abi.h", "luminumbra_abi")
        other = ("file-casing", "src/luminumbra_client/ui/Rml_Interfaces.cpp", "Rml_Interfaces")
        for stale in (entry, other):
            with self.subTest(stale=stale):
                errors = MODULE.compare(Counter(), Counter({stale: 1}))
                self.assertEqual(len(errors), 1)
                self.assertIn(f"stale baseline file-casing: {stale[1]}", errors[0])
        baseline = json.loads((ROOT / "tools/ci/naming_baseline.json").read_text(encoding="utf-8"))
        self.assertNotIn(entry[1], {row["path"] for row in baseline["entries"]})

    def test_third_party_trees_are_out_of_scope(self):
        self.assertEqual(MODULE.first_party([
            "vendor/rmlui/Enhanced_old.cpp", "src/luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.cpp",
            "test/support/net_sockets/steam/isteamnetworkingutils.h", "tools/x/third_party/new_tmp.py",
            "docs/enhanced.md", "res/shaders/water.frag"]), ["res/shaders/water.frag"])


class ContentRuleTests(unittest.TestCase):
    def test_shader_stage_must_match_extension_and_content(self):
        compute = "#version 460\nlayout(local_size_x = 8) in;\nuniform int u_count;\n"
        self.assertEqual(MODULE.shader_findings("res/shaders/reduce.comp", compute), [])
        self.assertEqual(MODULE.shader_findings("res/shaders/reduce.frag", compute),
                         [("shader-stage-extension", "reduce.frag")])
        self.assertEqual(MODULE.shader_findings("res/shaders/reduce.comp", "void main() {}\n"),
                         [("shader-stage-extension", "reduce.comp")])
        self.assertEqual(MODULE.path_findings("res/shaders/sky.fs"),
                         [("shader-stage-extension", "sky.fs")])
        self.assertEqual(MODULE.path_findings("res/shaders/pilot/ssao.frag.hlsl"), [])
        self.assertEqual(MODULE.path_findings("res/shaders/pilot/ssao.hlsl"),
                         [("shader-stage-extension", "ssao.hlsl")])

    def test_uniforms_need_the_u_prefix_outside_comments(self):
        source = ("uniform mat4 view;\nlayout(binding = 0) uniform sampler2D gDepth;\n"
                  "uniform vec3 u_sunDir;\nuniform float u_weights[4];\n"
                  "// uniform float legacyName;\n/* uniform int other; */\n")
        self.assertEqual(MODULE.shader_findings("res/shaders/sky.frag", source),
                         [("uniform-prefix", "view"), ("uniform-prefix", "gDepth")])

    def test_shared_shader_cannot_declare_compute_local_size(self):
        path = "res/shaders/shared.glsl"
        for axis in ("x", "y", "z"):
            with self.subTest(axis=axis):
                source = f"layout(local_size_{axis} = 8) in;\n"
                self.assertEqual(MODULE.shader_findings(path, source),
                                 [("shader-stage-extension", "shared.glsl")])
        for source in ("", "vec3 shade() { return vec3(1.0); }\n",
                       "// layout(local_size_x = 8) in;\n/* local_size_y */\n"):
            with self.subTest(source=source):
                self.assertEqual(MODULE.shader_findings(path, source), [])

    def test_local_size_identifiers_are_not_compute_layouts(self):
        helper = ("const int k_local_size_limit = 64;\n"
                  "int local_size_x_budget(int local_size_y) { return k_local_size_limit; }\n"
                  'const string note = "layout(local_size_x = 8) in;";\n')
        self.assertEqual(MODULE.shader_findings("res/shaders/limits.glsl", helper), [])
        self.assertEqual(MODULE.shader_findings("res/shaders/limits.frag", helper), [])
        self.assertEqual(MODULE.shader_findings("res/shaders/limits.comp", helper),
                         [("shader-stage-extension", "limits.comp")])

    def test_compute_layouts_are_detected_across_formatting(self):
        layouts = (
            "layout(local_size_x = 8) in;",
            "layout ( local_size_y=4 ) in;",
            "layout(std430, local_size_z = 2) in;",
            "layout(local_size_x_id = 1) in;",
            "layout(\n    local_size_x = 8,\n    local_size_y = 8,\n    local_size_z = 1\n) in;",
            "layout(/* tile */ local_size_x = (4 + 4)) in;",
            "layout(local_size_x = 8) // comment ) with paren\nin;",
        )
        for layout in layouts:
            with self.subTest(layout=layout):
                source = "#version 460\n" + layout + "\nconst int k_local_size_limit = 64;\n"
                self.assertEqual(MODULE.shader_findings("res/shaders/shared.glsl", source),
                                 [("shader-stage-extension", "shared.glsl")])
                self.assertEqual(MODULE.shader_findings("res/shaders/reduce.comp", source), [])
                self.assertEqual(MODULE.shader_findings("res/shaders/reduce.frag", source),
                                 [("shader-stage-extension", "reduce.frag")])

    def test_uniforms_after_a_statement_boundary_on_one_line_are_checked(self):
        cases = (
            ("uniform float u_valid; uniform float legacyName;", ["legacyName"]),
            ("uniform float legacyName; uniform float u_valid;", ["legacyName"]),
            ("uniform float first; uniform float second; uniform float u_ok;", ["first", "second"]),
            ("uniform float u_valid;uniform float legacyName;", ["legacyName"]),
            ("uniform float u_valid; layout(binding = 1) uniform sampler2D legacyTex;", ["legacyTex"]),
            ("uniform float u_a, b; uniform float c, u_d;", ["b", "c"]),
            ("uniform float u_valid; /* uniform int hidden; */ uniform float legacyName;", ["legacyName"]),
            ("uniform float u_valid; // uniform int hidden; uniform int other;\n", []),
            ('uniform float u_valid; const string s = "; uniform float inString;";', []),
            ("uniform Block { float member; } blockName; uniform float legacyName;", ["legacyName"]),
            ("void f() {} uniform float legacyName;", ["legacyName"]),
            ("uniform float u_valid; uniform Block { float member; } blockName;", []),
            ("float not_uniform; int xuniform; float uniformity = 1.0;", []),
        )
        for source, names in cases:
            with self.subTest(source=source):
                self.assertEqual(MODULE.shader_findings("res/shaders/sample.frag", source),
                                 [("uniform-prefix", name) for name in names])

    def test_uniform_declaration_lists_check_each_name(self):
        cases = (
            ("uniform float u_valid, legacyName;", ["legacyName"]),
            ("uniform float first, u_valid, last;", ["first", "last"]),
            ("uniform highp float u_weights[2], weights[2][3], u_tail;", ["weights"]),
            ("uniform vec2 u_valid = vec2(1.0, 2.0),\n"
             " legacyName[2] = vec2[2](vec2(3.0, 4.0), vec2(5.0, 6.0)),\n"
             " u_tail = vec2(7.0, 8.0);", ["legacyName"]),
            ("uniform float u_valid[2] = {1.0, 2.0}, legacyName = (1.0, 2.0);",
             ["legacyName"]),
            ("uniform float u_valid = values[(1, 2)], legacyName;", ["legacyName"]),
            ("uniform lowp float u_valid /* , commentName */ , legacyName; // otherName",
             ["legacyName"]),
            ("layout(location = 2) uniform mediump float legacyName = 1.0;", ["legacyName"]),
            ("layout(location = 2) uniform float u_valid;", []),
            ("uniform float u_valid;\nuniform float legacyName;", ["legacyName"]),
            ("uniform Block { float member; } blockName;\n"
             "layout(std140, binding = 0) uniform Other\n{ float field; } otherName;\n"
             "uniform float u_valid, legacyName;", ["legacyName"]),
            ("uniform Block { float member; } blockName;", []),
            ("uniform float u_valid,", []),
            ("uniform float u_valid, ;", []),
            ("uniform float u_valid = vec2(1.0, 2.0;", []),
        )
        for suffix in sorted(MODULE.SHADER):
            for source, names in cases:
                with self.subTest(suffix=suffix, source=source):
                    stage = [("shader-stage-extension", "sample.comp")] if suffix == ".comp" else []
                    self.assertEqual(MODULE.shader_findings("res/shaders/sample" + suffix, source),
                                     stage + [("uniform-prefix", name) for name in names])

    def test_memory_qualifiers_before_the_uniform_type_are_checked(self):
        cases = (
            ("uniform writeonly image3D outputImage;", ["outputImage"]),
            ("uniform readonly image3D u_ok;", []),
            ("uniform coherent volatile restrict image2D legacyImage;", ["legacyImage"]),
            ("uniform restrict volatile coherent writeonly readonly image2D legacyImage;",
             ["legacyImage"]),
            ("uniform highp writeonly image2D legacyImage;", ["legacyImage"]),
            ("uniform writeonly highp image2D legacyImage;", ["legacyImage"]),
            ("layout(rgba16f, binding = 0) uniform readonly image3D legacyImage;", ["legacyImage"]),
            ("layout(rgba16f, binding = 0) readonly uniform image3D legacyImage;", ["legacyImage"]),
            ("writeonly layout(rgba16f) uniform image3D legacyImage;", ["legacyImage"]),
            ("readonly uniform image3D legacyImage;", ["legacyImage"]),
            ("uniform layout(rgba16f) writeonly image3D legacyImage;", ["legacyImage"]),
            ("uniform readonly image3D u_a, legacyName;", ["legacyName"]),
            ("uniform writeonly image3D u_a; uniform readonly image3D legacyImage;",
             ["legacyImage"]),
            ("uniform readonly_image image3D notAQualifier;", []),
            ("uniform writeonly;", []),
        )
        for source, names in cases:
            with self.subTest(source=source):
                self.assertEqual(MODULE.shader_findings("res/shaders/sample.frag", source),
                                 [("uniform-prefix", name) for name in names])

    def test_layout_qualifiers_close_at_the_balanced_parenthesis(self):
        cases = (
            ("layout(location = (2)) uniform float legacyName;", ["legacyName"]),
            ("layout(location = ((2))) uniform float legacyName;", ["legacyName"]),
            ("layout(location = (2)) uniform float u_ok;", []),
            ("layout(location = (1 + 1), binding = (2)) uniform float legacyName;", ["legacyName"]),
            ("layout(location = (2)) readonly uniform float legacyName;", ["legacyName"]),
            ("layout(location = (2)) layout(binding = (3)) uniform float legacyName;",
             ["legacyName"]),
            ("uniform float u_a; layout(location = (2)) uniform float legacyName;", ["legacyName"]),
        )
        for source, names in cases:
            with self.subTest(source=source):
                self.assertEqual(MODULE.shader_findings("res/shaders/sample.frag", source),
                                 [("uniform-prefix", name) for name in names])

    def test_unclosed_layout_qualifiers_are_reported_and_do_not_hide_later_uniforms(self):
        unclosed = ("shader-layout-unclosed", "sample.frag")
        cases = (
            ("layout(location = 2;\nuniform float legacyName;", [unclosed, ("uniform-prefix", "legacyName")]),
            ("layout(location = 2", [unclosed]),
            ("uniform float u_a; layout(", [unclosed]),
            ("layout(a;\nlayout(b;\nuniform float legacyName;",
             [unclosed, ("uniform-prefix", "legacyName")]),
            ("layout(location = (2) uniform float legacyName;", [unclosed]),
            ("layout(location = 2;\nlayout(binding = 0) uniform float legacyName;",
             [unclosed, ("uniform-prefix", "legacyName")]),
            ("layout(binding = 0) uniform float legacyName;", [("uniform-prefix", "legacyName")]),
            ("layout(location = 2) uniform float u_ok;", []),
        )
        for source, expected in cases:
            with self.subTest(source=source):
                self.assertEqual(MODULE.shader_findings("res/shaders/sample.frag", source), expected)

    def test_identifiers_skip_comments_and_literals_but_read_flags(self):
        source = ('// EnhancedComment\n/* modern */ const char* s = "enhanced";\n'
                  'auto r = R"x(ImprovedRaw)x";\nbool modern = parse("--enhanced-mode");\n'
                  'struct FancyWidget {};\n')
        names = MODULE.identifiers("src/a/Widget.cpp", source)
        flagged = [name for name in names if set(MODULE.words(name)) & MODULE.IDENTIFIER_QUALIFIERS]
        self.assertEqual(flagged, ["modern", "FancyWidget", "--" + "enhanced-mode"])

    def test_flags_in_comments_are_ignored_but_literals_survive(self):
        flag = "--" + "enhanced-mode"
        comments = f'// "{flag}"\n/* documentation: "{flag}" */\n'
        literal = f'const char* flag = "{flag}";\n'
        for suffix in sorted(MODULE.CPP | MODULE.SHADER):
            with self.subTest(suffix=suffix):
                path = "src/a/Widget" + suffix
                self.assertNotIn(flag, MODULE.identifiers(path, comments))
                self.assertIn(flag, MODULE.identifiers(path, comments + literal))
                self.assertIn(flag, MODULE.identifiers(path, f'auto text = R"doc("{flag}")doc";'))
                self.assertNotIn(flag, MODULE.identifiers(path, f'const char* text = "/* comment */";\n{comments}'))

    def test_python_cmake_and_json_names(self):
        python = 'modern = 1  # enhanced\nparser.add_argument("--improved")\ntext = "enhanced"\n'
        self.assertEqual([n for n in MODULE.identifiers("tools/a.py", python)
                          if set(MODULE.words(n)) & MODULE.IDENTIFIER_QUALIFIERS], ["modern", "--" + "improved"])
        cmake = "# add_executable(enhanced_old)\nadd_executable(enhanced_viewer x.cpp)\nadd_test(NAME FancyTest COMMAND x)\n"
        self.assertEqual(MODULE.identifiers("test/CMakeLists.txt", cmake), ["enhanced_viewer", "FancyTest"])
        self.assertEqual(MODULE.identifiers("config/a.json", '{"modern_sky": {"x": 1}}'), ["x", "modern_sky"])
        self.assertEqual(MODULE.identifiers("docs/a.json", '{"modern_sky": 1}'), [])
        self.assertEqual(MODULE.identifiers("config/a.json", "{not json"), [])


def reference_declares_local_size(code):
    """The original quadratic scan, kept as the oracle for small inputs."""
    for layout in re.finditer(r"\blayout\s*\(", code):
        depth, index = 1, layout.end()
        while index < len(code) and depth:
            depth += (code[index] == "(") - (code[index] == ")")
            index += 1
        if re.search(r"\blocal_size_[xyz](?:_id)?\s*=", code[layout.end():index]):
            return True
    return False


REFERENCE_WORD = re.compile(r"\s*(highp|mediump|lowp|readonly|writeonly|coherent|volatile|restrict)(?=\s)")
REFERENCE_LAYOUT = re.compile(r"\s*layout\s*\(")
REFERENCE_UNIFORM = re.compile(r"\s*uniform(?=\s)")
REFERENCE_TYPED_NAME = re.compile(r"\s*\w+\s+([A-Za-z_]\w*)(?=\s*(?:\[|[=,;]))")


def reference_layout_end(code, position):
    """Index after the balanced parenthesis opened just before position, or None."""
    depth = 1
    for index in range(position, len(code)):
        if code[index] in ";{}":
            return None
        if code[index] == "(":
            depth += 1
        elif code[index] == ")":
            depth -= 1
            if depth == 0:
                return index + 1
    return None


def reference_declaration(code, start):
    """One candidate, scanned from scratch: qualifiers, uniform, qualifiers, type, name."""
    position, seen_uniform = start, False
    while True:
        if match := REFERENCE_LAYOUT.match(code, position):
            position = reference_layout_end(code, match.end())
            if position is None:
                return None
        elif match := REFERENCE_WORD.match(code, position):
            position = match.end()
        elif not seen_uniform and (match := REFERENCE_UNIFORM.match(code, position)):
            position, seen_uniform = match.end(), True
        else:
            return REFERENCE_TYPED_NAME.match(code, position) if seen_uniform else None


def reference_unclosed_layout(code):
    for match in re.finditer(r"\blayout\s*\(", code):
        if reference_layout_end(code, match.end()) is None:
            return True
    return False


def reference_uniform_names(code):
    """Every statement start scanned independently: the oracle for small inputs."""
    boundary = re.compile(r"(?:^|(?<=[;{}]))\s*", re.MULTILINE)
    position = 0
    while position <= len(code) and (candidate := boundary.search(code, position)):
        position = candidate.end() + 1
        declaration = reference_declaration(code, candidate.end())
        if not declaration:
            continue
        end = code.find(";", declaration.end())
        if end == -1:
            return
        declarators = code[declaration.start(1):end]
        position = end + 1
        depth, start = 0, 0
        for index, char in enumerate(declarators + ","):
            if char in "([{":
                depth += 1
            elif char in ")]}":
                depth = max(0, depth - 1)
            elif char == "," and depth == 0:
                name = re.match(r"\s*([A-Za-z_]\w*)", declarators[start:index])
                if name:
                    yield name[1]
                start = index + 1


class ShaderScanCostTests(unittest.TestCase):
    """Shader text is PR-controlled, so the shader scans must stay linear."""

    # Each quadratic scan below takes 10 s or more on these sizes; the linear
    # scans take milliseconds, so the bound sits well clear of both. The bound is
    # on this process's CPU time, not wall-clock time: on a loaded host the linear
    # scan waited 3.15 s for a CPU and failed (#1902), while the quadratic scan
    # still burns 10 s of CPU.
    BOUND_SECONDS = 3.0

    def timed(self, scan, source):
        # Process CPU time, not wall-clock time: a loaded host must not fail a linear scan.
        started = time.process_time()
        result = scan(source)
        return result, time.process_time() - started

    def uniform_names(self, source):
        return self.timed(lambda text: list(MODULE.uniform_names(text)), source)

    def test_many_unclosed_layout_openers_scan_in_linear_time(self):
        for source, expected in (("layout(" * 4000, False),
                                 ("layout(" * 4000 + "local_size_x = 8", True),
                                 ("layout(x, (" * 4000, False)):
            with self.subTest(source=source[:24]):
                result, seconds = self.timed(MODULE.declares_local_size, source)
                self.assertEqual(result, expected)
                self.assertLess(seconds, self.BOUND_SECONDS)

    def test_many_unclosed_layouts_before_uniforms_scan_in_linear_time(self):
        source = ";layout(" * 60000
        result, seconds = self.uniform_names(source)
        self.assertEqual(result, [])
        self.assertLess(seconds, self.BOUND_SECONDS)
        # One closing parenthesis ends every one of those qualifiers at once.
        result, seconds = self.uniform_names(source + ") uniform float legacyName;")
        self.assertEqual(result, ["legacyName"])
        self.assertLess(seconds, self.BOUND_SECONDS)

    def test_reused_layout_close_does_not_rematch_the_same_suffix(self):
        size = 100000  # The quadratic rematch takes over 10 s here; the linear scan, milliseconds.
        source = ";layout(" * size + ")" + " " * size + "float x;"
        result, seconds = self.uniform_names(source)
        self.assertEqual(result, [])
        self.assertLess(seconds, self.BOUND_SECONDS)
        result, seconds = self.uniform_names(source.replace("float x;", "uniform float x;"))
        self.assertEqual(result, ["x"])
        self.assertLess(seconds, self.BOUND_SECONDS)

    def test_long_qualifier_chains_scan_in_linear_time(self):
        for chain in ("readonly\n", "layout(a) ", "coherent ", "layout(a)\n"):
            with self.subTest(chain=chain):
                result, seconds = self.uniform_names(chain * 40000 + "float x;")
                self.assertEqual(result, [])
                self.assertLess(seconds, self.BOUND_SECONDS)
                result, seconds = self.uniform_names(chain * 40000 + "uniform float x;")
                self.assertEqual(result, ["x"])
                self.assertLess(seconds, self.BOUND_SECONDS)
        source = "layout(" + "readonly\n" * 40000 + ")" + " float x;"
        result, seconds = self.uniform_names(source)
        self.assertEqual(result, [])
        self.assertLess(seconds, self.BOUND_SECONDS)

    def test_long_blank_runs_before_a_uniform_scan_in_linear_time(self):
        for blank in ("\n", " \n", "\n\t"):
            with self.subTest(blank=blank):
                result, seconds = self.uniform_names(blank * 20000 + "float legacyName;")
                self.assertEqual(result, [])
                self.assertLess(seconds, self.BOUND_SECONDS)
                result, seconds = self.uniform_names(blank * 20000 + "uniform float legacyName;")
                self.assertEqual(result, ["legacyName"])
                self.assertLess(seconds, self.BOUND_SECONDS)

    def test_linear_scans_match_the_per_candidate_oracle_on_random_shader_text(self):
        atoms = ("layout", "layout(", "layout (", "(", ")", "uniform", "uniform ", "highp ", "float ",
                 "readonly ", "writeonly ", "coherent ", "restrict ", "image2D ",
                 "vec3 ", "a", "u_b", " ", "\n", "\n\n", "\t", ";", "{", "}", ",", "[", "]", "=",
                 "local_size_x", "local_size_y_id", " = ", "8", "binding = 1", "x")
        rng = random.Random(1634)
        for _ in range(20000):
            code = "".join(rng.choice(atoms) for _ in range(rng.randint(1, 24)))
            with self.subTest(code=code):
                self.assertEqual(MODULE.declares_local_size(code), reference_declares_local_size(code))
                self.assertEqual(list(MODULE.uniform_names(code)), list(reference_uniform_names(code)))
                self.assertEqual(MODULE.layout_groups(code)[1], reference_unclosed_layout(code))


class RatchetTests(unittest.TestCase):
    def repository(self, files, baseline=None):
        directory = tempfile.TemporaryDirectory(prefix="naming-ratchet-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        subprocess.run(["git", "init", "-q", str(root)], check=True)
        for path, text in files.items():
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text(text, encoding="utf-8")
        (root / "tools/ci").mkdir(parents=True, exist_ok=True)
        observed = MODULE.scan(root) if baseline is None else baseline
        (root / MODULE.BASELINE).write_text(MODULE.serialize(observed), encoding="utf-8")
        return root

    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = MODULE.main(list(argv))
        return code, out.getvalue(), err.getvalue()

    def commit(self, root):
        identity = ["-c", "user.name=t", "-c", "user.email=t@example.invalid"]
        subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(root), *identity, "commit", "-q", "-m", "fixture"], check=True)
        return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()

    def run_workflow(self, root, base):
        spec = importlib.util.spec_from_file_location("ci_shell", ROOT / "tools/ci/ci_shell.py")
        shell = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(shell)
        script = textwrap.dedent(naming_workflow()[2].split("        run: |\n", 1)[1])
        # Git Bash and POSIX Bash both accept forward-slash interpreter paths.
        script = script.replace("python3 -I -B", shlex.quote(Path(sys.executable).as_posix()) + " -I -B")
        with tempfile.TemporaryDirectory(prefix="naming-workflow-") as directory:
            runner = Path(directory)
            script_path = runner / "step.sh"
            script_path.write_bytes(script.encode("utf-8"))
            return subprocess.run(
                [shell.bash_executable(), "--noprofile", "--norc", "-e", "-o", "pipefail", script_path.as_posix()],
                cwd=root, env={**os.environ, "BASE": base, "GITHUB_WORKSPACE": root.as_posix(),
                               "RUNNER_TEMP": runner.as_posix()}, capture_output=True, text=True)

    def test_seeded_violation_passes_new_one_fails(self):
        root = self.repository({"res/shaders/enhanced_skybox.frag": "void main() {}\n"})
        self.assertEqual(self.run_main("--root", str(root))[0], 0)
        (root / "res/shaders/improved_water.frag").write_text("void main() {}\n", encoding="utf-8")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("new path-qualifier: res/shaders/improved_water.frag", err)

    def test_rename_leaves_stale_entry_until_shrink(self):
        root = self.repository({"res/shaders/enhanced_skybox.frag": "void main() {}\n"})
        self.commit(root)
        (root / "res/shaders/enhanced_skybox.frag").rename(root / "res/shaders/skybox.frag")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("stale baseline path-qualifier: res/shaders/enhanced_skybox.frag", err)
        self.assertEqual(self.run_main("--root", str(root), "--shrink-only")[0], 0)
        self.assertEqual(json.loads((root / MODULE.BASELINE).read_text(encoding="utf-8"))["entries"], [])
        self.assertEqual(self.run_main("--root", str(root))[0], 0)

    def test_deleted_tracked_name_is_retired_by_shrink(self):
        root = self.repository({"res/shaders/enhanced_skybox.frag": "uniform float modern;\n"})
        self.commit(root)
        (root / "res/shaders/enhanced_skybox.frag").unlink()
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("stale baseline path-qualifier", err)
        self.assertEqual(self.run_main("--root", str(root), "--shrink-only")[0], 0)
        self.assertEqual(MODULE.load_baseline(root), Counter())
        self.assertEqual(self.run_main("--root", str(root))[0], 0)

    def test_dangling_link_name_is_checked_without_reading_its_target(self):
        root = self.repository({})
        path = "res/enhanced_link.tga"
        # Model lexists for a dangling link without requiring symlink privilege.
        with patch.object(MODULE.os.path, "lexists", return_value=True) as lexists:
            observed = MODULE.scan(root, [path])
        lexists.assert_called_once_with(root / path)
        self.assertEqual(observed, Counter({("path-qualifier", path, "enhanced_link"): 1}))

    def test_invalid_argument_is_ignored_only_for_a_final_symlink(self):
        root = self.repository({"src/a.cpp": "int x;"})
        for mode in (stat.S_IFLNK, stat.S_IFREG, stat.S_IFDIR, 0):
            with self.subTest(mode=mode):
                info = os.stat_result((mode, 0, 0, 0, 0, 0, 0, 0, 0, 0))
                with (patch.object(MODULE.os, "open", side_effect=OSError(errno.EINVAL, "invalid read")),
                      patch.object(MODULE.os, "lstat", return_value=info)):
                    if mode == stat.S_IFLNK:
                        self.assertIsNone(MODULE.read_text(root, "src/a.cpp"))
                    else:
                        with self.assertRaisesRegex(OSError, "invalid read"):
                            MODULE.read_text(root, "src/a.cpp")
        for code in (errno.ENOENT, errno.EIO, errno.EACCES):
            with self.subTest(code=code):
                with (patch.object(MODULE.os, "open", side_effect=OSError(errno.EINVAL, "invalid read")),
                      patch.object(MODULE.os, "lstat", side_effect=OSError(code, "metadata unavailable"))):
                    with self.assertRaisesRegex(OSError, "invalid read"):
                        MODULE.read_text(root, "src/a.cpp")

    def test_shader_extensions_are_checked_before_content_filtering(self):
        root = self.repository({}, baseline=Counter())
        for filename in ("sky.fs", "sky", "sky.hlsl"):
            with self.subTest(filename=filename):
                path = "res/shaders/" + filename
                (root / path).parent.mkdir(parents=True, exist_ok=True)
                (root / path).write_text("void main() {}\n", encoding="utf-8")
                observed = MODULE.scan(root, [path])
                self.assertEqual(observed, Counter({("shader-stage-extension", path, filename): 1}))
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("new shader-stage-extension: res/shaders/sky.fs", err)
        with patch.object(MODULE, "read_text", side_effect=AssertionError("content must be filtered")):
            self.assertEqual(MODULE.scan(root, ["res/shaders/sky.fs"]),
                             Counter({("shader-stage-extension", "res/shaders/sky.fs", "sky.fs"): 1}))

    def test_shrink_never_adds_and_still_fails_new_findings(self):
        root = self.repository({"src/a/Ok.h": "int modern = 0;\n"}, baseline=Counter())
        code, _, err = self.run_main("--root", str(root), "--shrink-only")
        self.assertEqual(code, 1)
        self.assertIn("new identifier-qualifier: src/a/Ok.h: modern", err)
        self.assertEqual(json.loads((root / MODULE.BASELINE).read_text(encoding="utf-8"))["entries"], [])

    def test_multiplicity_is_ratcheted(self):
        root = self.repository({"src/a/Ok.h": "int modern = 0;\n"})
        (root / "src/a/Ok.h").write_text("int modern = 0;\nint f() { return modern; }\n", encoding="utf-8")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("modern (x1)", err)

    def test_committed_baseline_cannot_grow(self):
        root = self.repository({"src/a/Ok.h": "int x;\n"})
        base = self.commit(root)
        (root / "src/a/Ok.h").write_text("int modern;\n", encoding="utf-8")
        (root / MODULE.BASELINE).write_text(MODULE.serialize(MODULE.scan(root)), encoding="utf-8")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("baseline grew identifier-qualifier: src/a/Ok.h: modern", err)
        self.commit(root)
        self.assertEqual(self.run_main("--root", str(root))[0], 0)
        code, _, err = self.run_main("--root", str(root), "--target", base)
        self.assertEqual(code, 1)
        self.assertIn("baseline grew identifier-qualifier: src/a/Ok.h: modern", err)
        self.assertEqual(self.run_main("--root", str(root), "--target", "no-such-ref")[0], 2)

    def test_target_baseline_absence_and_readable_content(self):
        root = self.repository({"src/a/Ok.h": "int modern;\n"})
        self.assertIsNone(MODULE.target_baseline(root, "HEAD", False))
        with self.assertRaisesRegex(MODULE.NamingError, "unknown target revision: HEAD"):
            MODULE.target_baseline(root, "HEAD", True)
        expected = MODULE.load_baseline(root)
        present = self.commit(root)
        self.assertEqual(MODULE.target_baseline(root, present, True), expected)
        (root / MODULE.BASELINE).unlink()
        absent = self.commit(root)
        self.assertIsNone(MODULE.target_baseline(root, absent, True))
        self.assertEqual(MODULE.target_baseline(root, present, True), expected)

    def test_target_baseline_survives_msys_commit_peel_expansion(self):
        root = self.repository({})
        commit = self.commit(root)
        run_git = subprocess.run

        def msys_run(argv, **kwargs):
            return run_git([arg.replace("^{commit}", "^commit") for arg in argv], **kwargs)

        with patch.object(MODULE.subprocess, "run", side_effect=msys_run):
            self.assertEqual(MODULE.target_baseline(root, commit, True), Counter())
            self.assertEqual(MODULE.target_baseline(root, "HEAD", False), Counter())
            with self.assertRaisesRegex(MODULE.NamingError, "unknown target revision"):
                MODULE.target_baseline(root, "no-such-ref", True)

    def test_target_baseline_git_failures_are_not_absence(self):
        root = self.repository({})
        commit = self.commit(root)
        run_git = subprocess.run
        for command in ("ls-tree", "show"):
            for partial in (b"", b"partial output"):
                with self.subTest(command=command, partial=partial):
                    def fail_git(args, **kwargs):
                        if args[1] == command:
                            return subprocess.CompletedProcess(args, 1, partial, b"read failed")
                        return run_git(args, **kwargs)

                    with patch.object(MODULE.subprocess, "run", side_effect=fail_git) as runner:
                        with self.assertRaises(MODULE.NamingError) as error:
                            MODULE.target_baseline(root, "HEAD", True)
                    self.assertIn(f"HEAD:{MODULE.BASELINE}", str(error.exception))
                    commands = [call.args[0] for call in runner.call_args_list]
                    self.assertIn(["git", "ls-tree", "-z", commit, "--", MODULE.BASELINE], commands)
                    if command == "show":
                        self.assertIn(["git", "show", f"{commit}:{MODULE.BASELINE}"], commands)

    def test_target_baseline_missing_blob_is_not_absence(self):
        root = self.repository({})
        commit = self.commit(root)
        blob = subprocess.check_output(
            ["git", "-C", str(root), "rev-parse", f"{commit}:{MODULE.BASELINE}"], text=True).strip()
        object_path = root / ".git/objects" / blob[:2] / blob[2:]
        object_path.chmod(0o600)
        object_path.unlink()
        with self.assertRaises(MODULE.NamingError) as error:
            MODULE.target_baseline(root, "HEAD", False)
        self.assertIn(f"HEAD:{MODULE.BASELINE}", str(error.exception))
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 2)
        self.assertIn(f"HEAD:{MODULE.BASELINE}", err)

    def test_target_baseline_invalid_content_has_revision_and_path(self):
        root = self.repository({})
        for payload in (b"", b"{", b"\xff", b"[]", b'{"schema": 2, "entries": []}',
                        b'{"schema": true, "entries": []}', b'{"schema": 1, "entries": null}',
                        b'{"schema": 1, "entries": {}}', b'{"schema": 1, "entries": ""}',
                        b'{"schema": 1, "entries": [{"rule": "x"}]}'):
            with self.subTest(payload=payload):
                (root / MODULE.BASELINE).write_bytes(payload)
                commit = self.commit(root)
                with self.assertRaises(MODULE.NamingError) as error:
                    MODULE.target_baseline(root, commit, True)
                self.assertIn(f"{commit}:{MODULE.BASELINE}", str(error.exception))

    def test_workflow_uses_base_checker_even_when_worktree_checker_is_weakened(self):
        checker = "tools/ci/check_naming.py"
        root = self.repository({checker: (ROOT / checker).read_text(encoding="utf-8"), "src/a/Ok.h": "int x;\n"})
        base = self.commit(root)
        (root / "src/a/Ok.h").write_text("int modern;\n", encoding="utf-8")
        (root / checker).write_text("raise SystemExit(0)\n", encoding="utf-8")
        (root / MODULE.BASELINE).write_text(MODULE.serialize(MODULE.scan(root)), encoding="utf-8")
        self.commit(root)
        result = self.run_workflow(root, base)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("baseline grew", result.stderr)

    def test_workflow_seeds_with_worktree_checker_only_when_base_has_no_checker(self):
        checker = "tools/ci/check_naming.py"
        root = self.repository({"src/a/Ok.h": "int x;\n"})
        (root / MODULE.BASELINE).unlink()
        base = self.commit(root)
        (root / checker).write_text((ROOT / checker).read_text(encoding="utf-8"), encoding="utf-8")
        (root / MODULE.BASELINE).write_text(MODULE.serialize(MODULE.scan(root)), encoding="utf-8")
        self.commit(root)
        result = self.run_workflow(root, base)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("naming ok", result.stdout)
        (root / "src/a/Ok.h").write_text("int modern;\n", encoding="utf-8")
        result = self.run_workflow(root, base)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("new identifier-qualifier", result.stderr)
        for target in ("no-such-ref", ""):
            with self.subTest(target=target):
                result = self.run_workflow(root, target)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("naming ok", result.stdout)

    def test_workflow_fallback_still_checks_an_existing_base_baseline(self):
        checker = "tools/ci/check_naming.py"
        root = self.repository({"src/a/Ok.h": "int x;\n"})
        base = self.commit(root)
        (root / checker).write_text((ROOT / checker).read_text(encoding="utf-8"), encoding="utf-8")
        (root / "src/a/Ok.h").write_text("int modern;\n", encoding="utf-8")
        (root / MODULE.BASELINE).write_text(MODULE.serialize(MODULE.scan(root)), encoding="utf-8")
        self.commit(root)
        result = self.run_workflow(root, base)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("baseline grew", result.stderr)

    def test_workflow_does_not_fallback_when_base_checker_cannot_be_read(self):
        checker = "tools/ci/check_naming.py"
        root = self.repository({checker: "raise SystemExit(1)\n"})
        base = self.commit(root)
        blob = subprocess.check_output(["git", "-C", str(root), "rev-parse", f"{base}:{checker}"], text=True).strip()
        object_path = root / ".git/objects" / blob[:2] / blob[2:]
        object_path.chmod(0o600)  # Git objects can be read-only on Windows.
        object_path.unlink()
        (root / checker).write_text("raise SystemExit(0)\n", encoding="utf-8")
        result = self.run_workflow(root, base)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("naming ok", result.stdout)

    def test_invalid_or_unsorted_baseline_fails_closed(self):
        root = self.repository({"src/a/Ok.h": "int x;\n"})
        for payload in ('{"schema": 2, "entries": []}', '{"schema": 1, "entries": [{"rule": "x"}]}',
                        json.dumps({"schema": 1, "entries": [
                            {"rule": "b", "path": "p", "name": "n", "count": 1},
                            {"rule": "a", "path": "p", "name": "n", "count": 1}]})):
            with self.subTest(payload=payload):
                (root / MODULE.BASELINE).write_text(payload, encoding="utf-8")
                self.assertEqual(self.run_main("--root", str(root))[0], 2)


class RepositoryTests(unittest.TestCase):
    def test_required_workflow_checks_naming_against_pr_base(self):
        workflow, job, step = naming_workflow()
        trigger = workflow.split("\npermissions:", 1)[0]
        self.assertIn("  pull_request:\n", trigger)
        self.assertNotRegex(trigger, r"(?m)^    paths(?:-ignore)?:")
        self.assertIn("    name: Public tree / inventory honesty\n", job)
        self.assertNotRegex(job, r"(?m)^    (?:if|needs|continue-on-error):")
        checkout = job.split("      - name: Check naming baseline", 1)[0]
        self.assertIn("          fetch-depth: 0\n", checkout)
        self.assertIn("        if: github.event_name == 'pull_request' || github.event_name == 'merge_group'\n", step)
        self.assertIn("          BASE: ${{ github.event.merge_group.base_sha || github.event.pull_request.base.sha }}\n", step)
        self.assertIn('checker_entry=$(git ls-tree "$BASE" -- tools/ci/check_naming.py)', step)
        self.assertIn('git show "$BASE:tools/ci/check_naming.py" > "$RUNNER_TEMP/check_naming_base.py"', step)
        for checker in ('"$RUNNER_TEMP/check_naming_base.py"', "tools/ci/check_naming.py"):
            self.assertIn(f'python3 -I -B {checker} --root "$GITHUB_WORKSPACE" --target "$BASE"\n', step)
        self.assertNotRegex(step, r"continue-on-error|\|\|\s*true")

    def test_repository_names_match_the_baseline(self):
        errors = MODULE.compare(MODULE.scan(ROOT), MODULE.load_baseline(ROOT))
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
