#!/usr/bin/env python3
"""Deterministic tests and the live repository naming ratchet."""

from collections import Counter
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_naming", Path(__file__).with_name("check_naming.py"))
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def rules(path):
    return [rule for rule, _ in MODULE.path_findings(path)]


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

    def test_renamed_and_domain_names_are_quiet(self):
        for path in ("res/shaders/skybox.frag", "src/luminumbra_client/rendering/passes/FinalBlitPass.h",
                     "test/fixtures/smoke_artifact/FixedInputs.h", "test/support/UniqueTempPath.h",
                     "test/rendering/FarWorldLegacyIsolation_test.cpp", "cmake/copy_networking_runtime.cmake",
                     "res/shaders/config_constants.gen.glsl", "src/luminumbra_common/core/ConfigConstants.gen.h",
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
        self.assertEqual(rules("include/luminumbra/abi/luminumbra_abi_extra.h"), ["file-casing"])
        self.assertEqual(rules("src/luminumbra_client/luminumbra_abi.h"), ["file-casing"])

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
        self.assertEqual(MODULE.shader_findings("res/shaders/sky.fs", "void main() {}\n"),
                         [("shader-stage-extension", "sky.fs")])
        self.assertEqual(MODULE.shader_findings("res/shaders/pilot/ssao.frag.hlsl", "float4 main() {}\n"), [])
        self.assertEqual(MODULE.shader_findings("res/shaders/pilot/ssao.hlsl", "float4 main() {}\n"),
                         [("shader-stage-extension", "ssao.hlsl")])

    def test_uniforms_need_the_u_prefix_outside_comments(self):
        source = ("uniform mat4 view;\nlayout(binding = 0) uniform sampler2D gDepth;\n"
                  "uniform vec3 u_sunDir;\nuniform float u_weights[4];\n"
                  "// uniform float legacyName;\n/* uniform int other; */\n")
        self.assertEqual(MODULE.shader_findings("res/shaders/sky.frag", source),
                         [("uniform-prefix", "view"), ("uniform-prefix", "gDepth")])

    def test_identifiers_skip_comments_and_literals_but_read_flags(self):
        source = ('// EnhancedComment\n/* modern */ const char* s = "enhanced";\n'
                  'auto r = R"x(ImprovedRaw)x";\nbool modern = parse("--enhanced-mode");\n'
                  'struct FancyWidget {};\n')
        names = MODULE.identifiers("src/a/Widget.cpp", source)
        flagged = [name for name in names if set(MODULE.words(name)) & MODULE.IDENTIFIER_QUALIFIERS]
        self.assertEqual(flagged, ["modern", "FancyWidget", "--" + "enhanced-mode"])

    def test_python_cmake_and_json_names(self):
        python = 'modern = 1  # enhanced\nparser.add_argument("--improved")\ntext = "enhanced"\n'
        self.assertEqual([n for n in MODULE.identifiers("tools/a.py", python)
                          if set(MODULE.words(n)) & MODULE.IDENTIFIER_QUALIFIERS], ["modern", "--" + "improved"])
        cmake = "# add_executable(enhanced_old)\nadd_executable(enhanced_viewer x.cpp)\nadd_test(NAME FancyTest COMMAND x)\n"
        self.assertEqual(MODULE.identifiers("test/CMakeLists.txt", cmake), ["enhanced_viewer", "FancyTest"])
        self.assertEqual(MODULE.identifiers("config/a.json", '{"modern_sky": {"x": 1}}'), ["x", "modern_sky"])
        self.assertEqual(MODULE.identifiers("docs/a.json", '{"modern_sky": 1}'), [])
        self.assertEqual(MODULE.identifiers("config/a.json", "{not json"), [])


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

    def test_seeded_violation_passes_new_one_fails(self):
        root = self.repository({"res/shaders/enhanced_skybox.frag": "void main() {}\n"})
        self.assertEqual(self.run_main("--root", str(root))[0], 0)
        (root / "res/shaders/improved_water.frag").write_text("void main() {}\n", encoding="utf-8")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("new path-qualifier: res/shaders/improved_water.frag", err)

    def test_rename_leaves_stale_entry_until_shrink(self):
        root = self.repository({"res/shaders/enhanced_skybox.frag": "void main() {}\n"})
        (root / "res/shaders/enhanced_skybox.frag").rename(root / "res/shaders/skybox.frag")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("stale baseline path-qualifier: res/shaders/enhanced_skybox.frag", err)
        self.assertEqual(self.run_main("--root", str(root), "--shrink-only")[0], 0)
        self.assertEqual(json.loads((root / MODULE.BASELINE).read_text(encoding="utf-8"))["entries"], [])
        self.assertEqual(self.run_main("--root", str(root))[0], 0)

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
        identity = ["-c", "user.name=t", "-c", "user.email=t@example.invalid"]
        subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(root), *identity, "commit", "-q", "-m", "seed"], check=True)
        (root / "src/a/Ok.h").write_text("int modern;\n", encoding="utf-8")
        (root / MODULE.BASELINE).write_text(MODULE.serialize(MODULE.scan(root)), encoding="utf-8")
        code, _, err = self.run_main("--root", str(root))
        self.assertEqual(code, 1)
        self.assertIn("baseline grew identifier-qualifier: src/a/Ok.h: modern", err)
        self.assertEqual(self.run_main("--root", str(root), "--target", "no-such-ref")[0], 2)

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
    def test_repository_names_match_the_baseline(self):
        errors = MODULE.compare(MODULE.scan(ROOT), MODULE.load_baseline(ROOT))
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
