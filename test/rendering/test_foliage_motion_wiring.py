"""Verify consolidated foliage sway motion-vector wiring and shader pins."""

import hashlib
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
RENDER = ROOT / "src/luminumbra_client/rendering"
SHADERS = ROOT / "res/shaders"


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def without_diagnostic_blocks(source: str, expected_blocks: int = 2) -> str:
    """Mirror WithoutDiagnosticBlocks in test/rendering/diagnostic_attribution_test.cpp."""
    surface_guard = "#ifdef LUMIN_DIAG_SURFACE\n"
    while surface_guard in source:
        start = source.index(surface_guard)
        end = source.index("#endif\n", start)
        source = source[:start] + source[end + len("#endif\n"):]
    directive = "#ifdef LUMIN_DIAG_IDS\n"
    assert source.count(directive) == expected_blocks, source.count(directive)
    for _ in range(expected_blocks):
        start = source.index(directive)
        end = source.index("#endif\n", start)
        length = end + len("#endif\n") - start
        alternate = source.find("#else\n", start, end)
        if alternate != -1:
            original = source[alternate + 6:end]
            source = source[:start] + original + source[start + length:]
            continue
        color_location = source.find("layout (location = 0)\n", start, end)
        if color_location == -1 and start >= 2 and source[start - 2:start] == "\n\n":
            source = source[:start - 1] + source[start + length:]
        else:
            source = source[:start] + source[start + length:]
    return source


def fnv1a64(text: str) -> int:
    value = 14695981039346656037
    for byte in text.encode("utf-8"):
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


class FoliageMotionWiring(unittest.TestCase):
    def test_foliage_shaders_consolidate_sway_and_emit_motion_vectors(self):
        vert = read_text(SHADERS / "foliage.vert")
        frag = read_text(SHADERS / "foliage.frag")

        self.assertIn("uniform float u_prevTime = 0.0;", vert)
        self.assertIn("uniform mat4  u_prev_view_proj = mat4(0.0);", vert)
        self.assertIn("uniform vec2  u_jitter_ndc = vec2(0.0);", vert)
        self.assertIn("uniform int   u_swayMotionEnabled = 1;", vert)
        self.assertIn("vec3 foliageSway(vec3 base, float bend, float swayScale, float t)", vert)
        self.assertIn("vec3 undisplaced = aPos + local;", vert)
        self.assertIn("foliageSway(undisplaced, bend, swayScale, u_time)", vert)
        self.assertIn("foliageSway(prevBase, prevBend, swayScale, u_prevTime)", vert)
        self.assertIn("length(aPos - u_prevCameraPos)", vert)
        self.assertIn("cornerY * aSize.y * prevTaper", vert)
        self.assertIn("cornerY * cornerY * prevTaper", vert)
        self.assertIn("vs_out.currClip = vec4(clip.xy + u_jitter_ndc * clip.w, clip.zw);", vert)
        self.assertIn("vs_out.prevClip = u_prev_view_proj * vec4(prevWorldPos, 1.0);", vert)

        self.assertIn("layout (location = 0) out vec4 FragColor;", frag)
        self.assertIn("layout (location = 1) out vec2 gMotionVector;", frag)
        self.assertIn("gMotionVector =", frag)
        self.assertGreater(frag.index("gMotionVector ="), frag.rindex("discard;"))

    def test_rhi_foliage_draw_and_pipeline_wire_motion_vectors_and_jitter(self):
        header = read_text(RENDER / "rhi/FoliageDraw.h")
        impl = read_text(RENDER / "rhi/gl/FoliageDraw.cpp")
        foliage_pass = read_text(RENDER / "passes/FoliagePass.cpp")
        pipeline = read_text(RENDER / "RenderPipeline.cpp")
        gbuffer_pass = read_text(RENDER / "passes/GBufferPass.cpp")

        for token in ("TextureHandle motion_vectors{};",
                      "Mat4 prev_view_proj{0.0f};",
                      "Vec2 jitter_ndc{0.0f, 0.0f};",
                      "float prev_time = 0.0f;",
                      "bool sway_motion_enabled = true;"):
            self.assertIn(token, header)
        self.assertNotIn("GLuint", header)

        self.assertIn("glDisablei(GL_BLEND, 1);", impl)
        self.assertIn("GL_RG16F", impl)
        self.assertIn("foliage_pass.motion_fbo", impl)

        self.assertIn(".prev_camera = ctx.prev_eye.value_or(camera.Position)", foliage_pass)
        self.assertIn("glm::value_ptr(draw.prev_camera)", impl)
        self.assertIn('set("u_prevCameraPos", draw.prev_camera)',
                      read_text(RENDER / "rhi/diligent/FoliageDraw.cpp"))
        self.assertIn('.setVec3("u_prevCameraPos", ctx.prev_eye.value_or(camera_pos))', gbuffer_pass)
        water = read_text(RENDER / "passes/WaterPass.cpp")
        self.assertIn(".prev_eye = ctx.prev_eye.value_or(camera.Position)", water)
        self.assertIn('setVec3("u_prev_camera_pos", reject ? params.eye : params.prev_eye)', water)
        self.assertIn("distance(u_prev_camera_pos.xz, base_xz)",
                      read_text(SHADERS / "water_motion.vert"))
        for name in ("foliage", "water", "gbuffer"):
            make = pipeline.split(f"RenderContext RenderPipeline::make_{name}_context(", 1)[1]
            make = make.split("return ctx;", 1)[0]
            self.assertIn("ctx.prev_eye = m_history_camera->position;", make)
            self.assertIn("ctx.prev_eye = m_far_world_pair_prev_eye;", make)
        self.assertIn(".prev_view_proj = ctx.prev_view_proj", foliage_pass)
        self.assertIn(".jitter_ndc = ctx.taau_jitter_ndc", foliage_pass)
        self.assertIn(".prev_time = prev_time", foliage_pass)
        self.assertIn(".sway_motion_enabled = m_sway_motion_enabled", foliage_pass)

        make_foliage = pipeline.split("RenderContext RenderPipeline::make_foliage_context(", 1)[1]
        make_foliage = make_foliage.split("RenderContext RenderPipeline::make_lighting_context(", 1)[0]
        for token in ("ctx.set_gbuffer_depth_contract(",
                      "ctx.taau_jitter_ndc = m_taau_jitter_ndc;",
                      "ctx.prev_view_proj = m_prev_view_proj;",
                      "ctx.prev_time = m_prev_time;",
                      "ctx.motion_vectors = m_gbuffer_pass->gbuffer().motion();"):
            self.assertIn(token, make_foliage)

        static_meshes = gbuffer_pass.split("void GBufferPass::geometry_pass_static_meshes(", 1)[1]
        self.assertIn("UploadStaticFrameUniforms(", static_meshes)
        upload_uniforms = gbuffer_pass.split("void UploadStaticFrameUniforms(", 1)[1]
        upload_uniforms = upload_uniforms.split("void GBufferPass::geometry_pass_static_meshes(", 1)[0]
        self.assertIn("UploadMotionCamera(*shader, ctx);", upload_uniforms)
        camera = gbuffer_pass.split("void UploadMotionCamera(", 1)[1].split("\n}", 1)[0]
        self.assertIn("glm::vec2(1.0f) / glm::vec2(ctx.internal_w(), ctx.internal_h())", camera)
        self.assertIn('glGetUniformLocation(program, "u_renderSize")', impl)
        self.assertIn("glUniform2f(m_draw_uniforms.render_size,", impl)

    def test_foliage_shader_hashes_match_committed_oracles(self):
        manifest = json.loads(read_text(ROOT / "test/rendering/shader_scenes/scenes.json"))
        for rel in ("res/shaders/foliage.vert", "res/shaders/foliage.frag"):
            payload = (ROOT / rel).read_bytes().replace(b"\r\n", b"\n")
            digest = hashlib.sha256(payload).hexdigest()
            self.assertEqual(manifest["inputs"][rel], digest, rel)

        frag_source = read_text(SHADERS / "foliage.frag")
        actual_fnv = f"0x{fnv1a64(without_diagnostic_blocks(frag_source)):016x}ull"
        diag = read_text(ROOT / "test/rendering/diagnostic_attribution_test.cpp")
        match = re.search(
            r'EXPECT_EQ\(SourceHash\(WithoutDiagnosticBlocks\(Read\("res/shaders/foliage\.frag"\)\)\),\s*'
            r'(0x[0-9a-fA-F]+ull)\);',
            diag,
        )
        self.assertIsNotNone(match)
        self.assertEqual(match.group(1), actual_fnv)


if __name__ == "__main__":
    unittest.main()
