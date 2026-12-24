"""Wiring contract for per-particle motion vector emission and zero-allocation history."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
RENDER = ROOT / "src/luminumbra_client/rendering"
SHADERS = ROOT / "res/shaders"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def body(source: str, signature: str) -> str:
    pos = source.index(signature)
    start = source.index("{", pos)
    depth = 0
    for idx in range(start, len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                return source[start : idx + 1]
    raise ValueError(f"unterminated body for {signature}")


def without_diagnostic_blocks(source: str, expected_blocks: int = 2) -> str:
    directive = "#ifdef LUMIN_DIAG_IDS\n"
    if source.count(directive) != expected_blocks:
        raise AssertionError(f"expected {expected_blocks} blocks, got {source.count(directive)}")
    for _ in range(expected_blocks):
        start = source.index(directive)
        end = source.index("#endif\n", start)
        length = end + len("#endif\n") - start
        color_loc = source.find("layout (location = 0)\n", start)
        if (color_loc == -1 or color_loc >= end) and start >= 2 and source[start - 2 : start] == "\n\n":
            source = source[: start - 1] + source[start + length :]
        else:
            source = source[:start] + source[start + length :]
    return source


def fnv1a64(text: str) -> int:
    value = 14695981039346656037
    for byte in text.encode("utf-8"):
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def check_shader_motion_contract(vert: str, geom: str, frag: str) -> None:
    if "layout (location = 7) in vec4 aPrevPos;" not in vert:
        raise AssertionError("vertex stage missing per-instance aPrevPos input")
    for name, src in (("vert", vert), ("geom", geom), ("frag", frag)):
        for member in ("vec4  currClip;", "vec4  prevClip;", "flat uint hasMotion;"):
            if member not in src:
                raise AssertionError(f"{name} missing VS_OUT member {member}")
    if "layout (location = 1) out vec2 gMotionVector;" not in frag:
        raise AssertionError("fragment stage missing gMotionVector output")
    if "(prevNdc - currNdc) * u_screenSize * vec2(0.5, -0.5)" not in frag:
        raise AssertionError("fragment stage must emit v1 pixel motion vectors")


class ParticleMotionWiringTests(unittest.TestCase):
    def test_rhi_particle_history_and_motion_attachment_contract(self):
        header = read(RENDER / "rhi/ParticleDraw.h")
        adapter = read(RENDER / "rhi/gl/ParticleDraw.cpp")
        self.assertIn("static_assert(sizeof(ParticleInstance) == 24);", header)
        self.assertIn("static_assert(sizeof(ParticleMotionHistory) == 16);", header)
        self.assertIn("TextureHandle motion_target{};", header)
        self.assertIn("ParticleTopology topology = ParticleTopology::BillboardStrip;", header)
        init_body = body(adapter, "void ParticleBuffers::init()")
        self.assertIn("glVertexBindingDivisor(1, 1);", init_body)
        self.assertIn("glVertexAttribBinding(7, 1);", init_body)
        self.assertIn("++history_allocations_;", init_body)
        draw_body = body(adapter, "bool Gl::draw_particles(")
        self.assertIn("valid_motion_target(motion_image, color, extent, inputs)", draw_body)
        self.assertIn("ParticleMotionAttachment motion_attachment(target, motion_image);", draw_body)
        self.assertIn(
            "glBindVertexBuffer(1, storage->history_buffers[draw.ring], 0, sizeof(HistoryRecord));",
            draw_body,
        )
        self.assertIn("glDisablei(GL_BLEND, 1);", adapter)

    def test_shaders_emit_v1_motion_for_billboard_and_geometry_paths(self):
        vert = read(SHADERS / "magical_particles.vert")
        geom = read(SHADERS / "magical_particles.geom")
        frag = read(SHADERS / "magical_particles.frag")
        check_shader_motion_contract(vert, geom, frag)
        # Negative controls: removing any required stage contract fails.
        with self.assertRaises(AssertionError):
            check_shader_motion_contract(
                vert.replace("layout (location = 7) in vec4 aPrevPos;", ""), geom, frag
            )
        with self.assertRaises(AssertionError):
            check_shader_motion_contract(vert, geom.replace("vec4  prevClip;", ""), frag)
        with self.assertRaises(AssertionError):
            check_shader_motion_contract(
                vert, geom, frag.replace("layout (location = 1) out vec2 gMotionVector;", "")
            )

    def test_pipeline_wires_motion_target_and_history_buffers(self):
        pipeline = read(RENDER / "RenderPipeline.cpp")
        particle_ctx = body(pipeline, "RenderContext RenderPipeline::make_particle_context(")
        self.assertIn("ctx.motion_vectors = m_gbuffer_pass->gbuffer().motion();", particle_ctx)
        self.assertIn("ctx.prev_view_proj = m_prev_view_proj;", particle_ctx)
        self.assertIn("ctx.prev_view_proj_valid = m_prev_view_proj_valid;", particle_ctx)
        self.assertIn("ctx.taau_jitter_ndc = m_taau_jitter_ndc;", particle_ctx)
        self.assertIn("m_particle_pass->history_buffer(ring)", pipeline)

    def test_diagnostic_attribution_source_hashes_match_current_sources(self):
        host = body(read(RENDER / "passes/ParticlePass.cpp"), "ParticlePass::execute(")
        draw = body(read(RENDER / "rhi/gl/ParticleDraw.cpp"), "bool Gl::draw_particles(")
        shader = read(SHADERS / "magical_particles.frag")
        expected_combined = fnv1a64(re.sub(r"\s+", "", host + draw))
        expected_shader = fnv1a64(without_diagnostic_blocks(shader, 2))
        diag = read(ROOT / "test/rendering/diagnostic_attribution_test.cpp")
        particle_test = body(
            diag, "TEST(DiagnosticAttribution, ParticleBatchAttributesAllEmitterKindsAtTheOriginalDraw)"
        )
        self.assertIn(f"0x{expected_combined:016x}ull", particle_test)
        self.assertIn(f"0x{expected_shader:016x}ull", particle_test)


if __name__ == "__main__":
    unittest.main()
