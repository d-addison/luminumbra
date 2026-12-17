"""Inventory the current embedded shaders without an engine build or GL context.

Pass --imgui-src the pinned imgui_src source tree to check the upstream strings.
"""
import argparse
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import shader_sources as sources
from compile_shaders import ShaderError, read_source

IMGUI_SRC = None


class EmbeddedShaderTests(unittest.TestCase):
    def test_bake_and_all_atmosphere_kernels(self):
        stages = sources.engine_sources()
        self.assertEqual([(s.symbol, s.stage) for s in stages], [
            ("kVert", "vert"), ("kFrag", "frag"), ("kTransmittanceComputeSrc", "comp"),
            ("kMultiscatterComputeSrc", "comp"), ("kSkyViewComputeSrc", "comp")])
        for stage in stages:
            with self.subTest(symbol=stage.symbol):
                text = read_source(sources.ROOT / stage.path).replace("\r\n", "\n")
                source = stage.source
                self.assertIn(f'{stage.symbol} = R"GLSL({source.text})GLSL";', text)
                self.assertTrue(source.text.startswith(("\n" if stage.stage == "comp" else "") + "#version 450 core"))
                path, line = source.locations[1]
                self.assertEqual((path, text.splitlines()[line - 1]), (stage.path, source.text.splitlines()[1]))

    def test_rml_desktop_header_body_and_programs(self):
        stages = sources.rml_sources(read_source(sources.ROOT / sources.RML))
        self.assertEqual(len(stages), 12)
        self.assertEqual(sum(s.stage == "vert" for s in stages), 3)
        self.assertEqual(len(sources.RML_PAIRS), 9)
        self.assertEqual({s.symbol for s in stages}, {name for pair in sources.RML_PAIRS for name in pair})
        text = read_source(sources.ROOT / sources.RML).replace("\r\n", "\n")
        self.assertEqual(stages, sources.rml_sources(text.replace("\n", "\r\n")))
        for stage in stages:
            with self.subTest(symbol=stage.symbol):
                line = next(i for i, row in enumerate(text.splitlines(), 1) if f" {stage.symbol} =" in row)
                header = f"#version 330\n#define MAX_NUM_STOPS 16\n#line {line}\n"
                if stage.symbol.endswith("_blur"):
                    header += "\n#define BLUR_SIZE 7\n#define BLUR_NUM_WEIGHTS ((7 + 1) / 2)"
                self.assertTrue(stage.source.text.startswith(header + "\n"))
                self.assertIn('R"(' + stage.source.text[len(header):] + ')";', text)
                self.assertIn("Copyright", stage.license)
                self.assertIn("Permission is hereby granted", stage.license)
                self.assertEqual(stage.source.locations[header.count("\n") + 1], (sources.RML, line + 1))
                self.assertEqual(len(stage.source.locations), len(stage.source.text.splitlines()))

    def test_missing_duplicate_extra_and_header_drift(self):
        text = read_source(sources.ROOT / sources.RML)
        for broken, reason in (
                (text.replace("shader_vert_main =", "other ="), "shader_vert_main"),
                (text.replace("shader_vert_blur =", "shader_vert_main ="), "shader_vert_main"),
                (text + '\nstatic const char* const shader_frag_new = RMLUI_SHADER_HEADER R"(new)";', "shader_frag_new"),
                (text.replace("RMLUI_SHADER_BLUR_HEADER R", "RMLUI_SHADER_HEADER R"), "shader_vert_blur"),
                (text.replace("#define MAX_NUM_STOPS 16", "#define MAX_NUM_STOPS 8"), "MAX_NUM_STOPS"),
                (text.replace("VertShaderId::Blur,", "VertShaderId::Main,"), "Blur"),
                (text.replace("Permission is hereby granted", ""), "license")):
            with self.subTest(reason=reason), self.assertRaisesRegex(ShaderError, reason):
                sources.rml_sources(broken)
        sky = read_source(sources.ROOT / sources.SKY)
        with self.assertRaisesRegex(ShaderError, "kSkyViewComputeSrc"):
            sources.raw_stages(sources.SKY, sky.replace("kSkyViewComputeSrc", "changed"), sources.KERNELS)

    def test_imgui_version_choices(self):
        self.assertEqual(sources.imgui_choices(), {
            "#version 450\n": ("vertex_shader_glsl_410_core", "fragment_shader_glsl_410_core"),
            "#version 330\n": ("vertex_shader_glsl_130", "fragment_shader_glsl_130")})
        if IMGUI_SRC:
            inventory = sources.embedded_sources(IMGUI_SRC)
            self.assertEqual(len({s.symbol for s in inventory}), 21)
            stages = [stage for stage in inventory if stage.path == sources.IMGUI]
            self.assertEqual(len(stages), 4)
            for version, pair in sources.imgui_choices().items():
                for symbol in pair:
                    stage = next(s for s in stages if s.symbol == symbol)
                    self.assertTrue(stage.source.text.startswith(version))
                    self.assertIn("void main()", stage.source.text)
                    self.assertIn("Permission is hereby granted", stage.license)
                    self.assertEqual(stage.source.locations[0][0], sources.IMGUI_HOST)
                    path, line = stage.source.locations[1]
                    self.assertEqual(path, sources.IMGUI)
                    first_literal = read_source(IMGUI_SRC / path).splitlines()[line - 1].strip()
                    self.assertEqual(first_literal, '"' + stage.source.text.splitlines()[1] + '\\n"')


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--imgui-src", type=Path)
    options, remaining = parser.parse_known_args()
    IMGUI_SRC = options.imgui_src
    unittest.main(argv=[sys.argv[0], *remaining])
