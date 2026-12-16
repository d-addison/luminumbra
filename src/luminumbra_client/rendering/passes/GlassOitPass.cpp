#include "GlassOitPass.h"
#include "../DiagnosticDrawTable.h"
#include "../FarWorldReplay.h"
#include "../GBufferTargets.h"
#include "GlassRevealTarget.h"
#include "core/Profiler.h"
#include "rendering/AttributedGl.h"

#include "PassGlHelpers.h"
#include "core/Log.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <array>
#include <optional>

namespace Luminumbra::Rendering {

namespace {
enum PaneUniform : std::size_t {
    kPaneModel,
    kPaneTint,
    kPaneThickness,
};
constexpr std::array<const char*, 3> kPaneUniformNames{"u_model", "u_tint", "u_thickness"};
static_assert(kPaneThickness + 1 == kPaneUniformNames.size());

GLint QueryUniformLocation(std::uint32_t program, const char* name) {
    return glGetUniformLocation(program, name);
}

// The reason a linked program was rejected, kept after the program itself is deleted.
std::string LayoutRejectionReason(const Shader& shader, const ExpectedLayout& layout) {
    const std::string detail = ValidateReflectedLayout(shader.Reflected(), layout).diagnostic;
    return detail.empty() ? std::string("layout rejected") : "layout rejected: " + detail;
}

// Submitted panes the accumulation draw never reached are missing contributor coverage. Every
// return before the capture scope opens (unbuilt programs, a failed OIT target, replay) leaves
// this armed, so the omitted glass is recorded as unsupported instead of passing silently.
class PaneCoverageRefusal {
public:
    PaneCoverageRefusal()
        : m_capture(GBufferDiagnosticCapture::Current()) {}
    ~PaneCoverageRefusal() {
        if (m_capture) {
            m_capture->unsupported("glass_accumulation_unavailable",
                                   0,
                                   DiagnosticOwnership::Live,
                                   DiagnosticPass::Forward);
        }
    }
    PaneCoverageRefusal(const PaneCoverageRefusal&) = delete;
    PaneCoverageRefusal& operator=(const PaneCoverageRefusal&) = delete;
    void disarm() {
        m_capture = nullptr;
    }

private:
    GBufferDiagnosticCapture* m_capture;
};
} // namespace

GlassOitPass::GlassOitPass() = default;
GlassOitPass::~GlassOitPass() = default;

void GlassOitPass::build_accum_shader(const std::filesystem::path& root_path) {
    m_pane_locations.Reset();
    m_accum_shader =
        std::make_unique<Shader>((root_path / "res/shaders/glass_oit.vert").string().c_str(),
                                 (root_path / "res/shaders/glass_oit.frag").string().c_str());
    // The expectation is registered even when the program failed to build, so a later
    // Shader::Reload re-validates against it instead of adopting an unchecked layout.
    ExpectedLayout layout;
    layout.pass_name = "glass_oit";
    layout.samplers = {{"u_opaqueScene", SamplerType::Sampler2D, -1}};
    m_accum_rejection.clear();
    if (!m_accum_shader->ValidateLayout(layout) && m_accum_shader->IsValid()) {
        // Keep the reason: the deleted program leaves the roster, and the reload report
        // and shader health must still show that glass is disabled.
        m_accum_rejection = LayoutRejectionReason(*m_accum_shader, layout);
        m_accum_shader.reset();
    }
}

void GlassOitPass::build_resolve_shader(const std::filesystem::path& root_path) {
    m_resolve_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/volumetric_lighting.vert").string().c_str(),
        (root_path / "res/shaders/glass_oit_resolve.frag").string().c_str());
    ExpectedLayout layout;
    layout.pass_name = "glass_oit_resolve";
    layout.samplers = {{"u_accum", SamplerType::Sampler2D, -1},
                       {"u_reveal", SamplerType::Sampler2D, -1}};
    m_resolve_rejection.clear();
    if (!m_resolve_shader->ValidateLayout(layout) && m_resolve_shader->IsValid()) {
        m_resolve_rejection = LayoutRejectionReason(*m_resolve_shader, layout);
        m_resolve_shader.reset();
    }
}

void GlassOitPass::build_shaders(const std::filesystem::path& root_path) {
    m_shaders_built = true;
    build_accum_shader(root_path);
    build_resolve_shader(root_path);
}

bool GlassOitPass::reload_missing_shaders(const RenderContext& ctx,
                                          const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL GlassOitPass.reload_missing_shaders");
    // A program rejected by layout validation is deleted and absent from the shader
    // roster, so the generic per-shader reload cannot restore it. Rebuild each missing
    // program on its own: a rejected program never blocks its sibling, and a surviving
    // program is left to the roster reload. Passes that never attempted their shaders
    // stay lazy, and frozen replay never initializes.
    if (ctx.frozen_replay || !m_shaders_built) {
        return false;
    }
    if (!m_accum_shader) {
        build_accum_shader(root_path);
    }
    if (!m_resolve_shader) {
        build_resolve_shader(root_path);
    }
    return shaders_ready();
}

bool GlassOitPass::shaders_ready() const {
    return m_accum_shader && m_accum_shader->IsValid() && m_resolve_shader &&
           m_resolve_shader->IsValid();
}

bool GlassOitPass::create_targets(const RenderContext& ctx) {
    // The accum/reveal MRT FBO shares the lighting depth, so it can only be built once
    // the internal size and the lighting depth are known.
    auto make_target = [&](GLenum ifmt, const char* name) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexStorage2D(GL_TEXTURE_2D,
                       1,
                       ifmt,
                       static_cast<GLsizei>(ctx.internal_w()),
                       static_cast<GLsizei>(ctx.internal_h())); // match internal lighting depth
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        PassGl::label_gl_object(GL_TEXTURE, t, name);
        return t;
    };
    // The reveal target may reuse a same-shape texture whose lifetime ends before this pass
    // starts (the frame graph's transient target plan); it is cleared before every use.
    m_reveal_borrowed = m_borrowed_reveal_tex != 0;
    if (m_reveal_borrowed) {
        GlassRevealDonor donor;
        donor.is_texture = glIsTexture(m_borrowed_reveal_tex) == GL_TRUE;
        if (donor.is_texture) {
            // Direct queries preserve texture bindings. Query failures leave zero
            // metadata, which is refused by the same policy as known mismatches.
            glGetTextureParameteriv(m_borrowed_reveal_tex, GL_TEXTURE_TARGET, &donor.target);
            if (donor.target == GL_TEXTURE_2D) {
                glGetTextureLevelParameteriv(
                    m_borrowed_reveal_tex, 0, GL_TEXTURE_WIDTH, &donor.width);
                glGetTextureLevelParameteriv(
                    m_borrowed_reveal_tex, 0, GL_TEXTURE_HEIGHT, &donor.height);
                glGetTextureLevelParameteriv(
                    m_borrowed_reveal_tex, 0, GL_TEXTURE_INTERNAL_FORMAT, &donor.internal_format);
                glGetTextureParameteriv(
                    m_borrowed_reveal_tex, GL_TEXTURE_MIN_FILTER, &donor.min_filter);
                glGetTextureParameteriv(
                    m_borrowed_reveal_tex, GL_TEXTURE_MAG_FILTER, &donor.mag_filter);
            }
        }
        if (const char* mismatch = GlassRevealDonorMismatch(donor,
                                                            static_cast<GLint>(ctx.internal_w()),
                                                            static_cast<GLint>(ctx.internal_h()))) {
            LUMINUMBRA_CORE_ERROR("glass_oit: borrowed reveal texture {} refused: {} mismatch",
                                  m_borrowed_reveal_tex,
                                  mismatch);
            m_reveal_borrowed = false;
        }
    }
    m_accum_tex = make_target(GL_RGBA16F, "oit.accum");
    m_reveal_tex = m_reveal_borrowed ? m_borrowed_reveal_tex : make_target(GL_R16F, "oit.reveal");
    glGenFramebuffers(1, &m_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_accum_tex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_reveal_tex, 0);
    glFramebufferRenderbuffer(
        GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, ctx.lit_scene_depth.id);
    PassGl::label_gl_object(GL_FRAMEBUFFER, m_fbo, "oit.fbo");
    bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (RetryGlassRevealAttachment(m_reveal_borrowed, complete)) {
        LUMINUMBRA_CORE_ERROR(
            "glass_oit: borrowed reveal attachment incomplete; using private texture");
        m_reveal_borrowed = false;
        m_reveal_tex = make_target(GL_R16F, "oit.reveal");
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m_reveal_tex, 0);
        complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    if (!complete) {
        LUMINUMBRA_CORE_ERROR("glass_oit: MRT FBO incomplete; OIT disabled");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool GlassOitPass::prewarm(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL GlassOitPass.prewarm");
    // Same gates as the first glass frame: frozen replay never initializes, and a
    // pass that already attempted its shaders keeps its state. Only the shaders are
    // built here; the targets borrow the lighting depth and follow its size, so the
    // first glass frame still creates them.
    if (ctx.frozen_replay) {
        return false;
    }
    if (!m_shaders_built) {
        build_shaders(root_path);
    }
    return shaders_ready();
}

void GlassOitPass::execute_accum(const RenderContext& ctx, const GlassOitPassInput& input) {
    LUMIN_PROFILE_ZONE_N("GL GlassOitPass.execute_accum");
    // WBOIT accumulation — each visible pane writes its
    // depth-weighted premultiplied color into accum (blend ONE/ONE) and its
    // coverage into reveal (ZERO/ONE_MINUS_SRC_ALPHA -> the (1-a) product),
    // depth-TESTED against the SHARED lighting depth (write off). Empty glass
    // list = zero GL work (the trace slot still records).
    if (!input.glass_items || input.glass_items->empty() || input.glass_vao == 0) {
        return;
    }
    PaneCoverageRefusal pane_coverage;
    if (!m_shaders_built) {
        if (ctx.frozen_replay)
            return;
        // Lazy fallback when prewarm did not run: shaders first, then the targets below.
        build_shaders(input.root_path);
    }
    // The targets are created once, on the first glass frame. A failed creation leaves
    // m_accum_tex set (or the FBO deleted), so it is not retried, as before.
    if (m_fbo == 0 && m_accum_tex == 0 && shaders_ready()) {
        if (ctx.frozen_replay)
            return;
        if (!create_targets(ctx))
            return;
    }
    if (m_fbo == 0 || !m_accum_shader || !m_accum_shader->IsValid() || !m_resolve_shader ||
        !m_resolve_shader->IsValid()) {
        return;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, m_fbo);
    const GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glDrawBuffers(2, bufs);
    glViewport(0,
               0,
               static_cast<GLsizei>(ctx.internal_w()),
               static_cast<GLsizei>(ctx.internal_h())); // OIT composites into internal scene
    const GLfloat clear_accum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const GLfloat clear_reveal[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    glClearBufferfv(GL_COLOR, 0, clear_accum);
    glClearBufferfv(GL_COLOR, 1, clear_reveal);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunci(0, GL_ONE, GL_ONE);
    glBlendFunci(1, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);

    Shader* draw_shader = m_accum_shader.get();
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        pane_coverage.disarm();
        if (!m_resolve_shader || !m_resolve_shader->IsValid() || ctx.screen_quad_vao == 0) {
            capture->unsupported(
                "glass_resolve_unavailable", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
        }
        diagnostic_attachment.emplace(
            m_fbo, m_accum_tex, DiagnosticExtent{ctx.internal_w(), ctx.internal_h()});
        draw_shader = capture->variant(draw_shader, false);
    }

    draw_shader->use();
    draw_shader->setMat4("u_view", ctx.view);
    draw_shader->setMat4("u_projection", ctx.projection);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.opaque_scene.id);
    draw_shader->setInt("u_opaqueScene", 0);
    draw_shader->setVec2(
        "u_screenSize",
        glm::vec2(static_cast<float>(ctx.internal_w()), static_cast<float>(ctx.internal_h())));
    draw_shader->setVec3("u_cameraPos", ctx.camera->Position);
    draw_shader->setFloat("u_refractionStrength", 0.35f);
    // Capture-owned variants need call-local locations; the owned shader keeps its cache.
    PassUniformLocations<3> diagnostic_pane_locations;
    const auto& pane_loc = ResolvePassUniformLocations(
        draw_shader == m_accum_shader.get() ? m_pane_locations : diagnostic_pane_locations,
        *draw_shader,
        kPaneUniformNames,
        QueryUniformLocation);
    glBindVertexArray(input.glass_vao);
    for (const GlassPaneItem& pane : *input.glass_items) {
        glUniformMatrix4fv(pane_loc[kPaneModel], 1, GL_FALSE, &pane.model[0][0]);
        glUniform3fv(pane_loc[kPaneTint], 1, &pane.tint[0]);
        glUniform1f(pane_loc[kPaneThickness], pane.thickness);
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            capture->write_current({.mesh_path = {},
                                    .shader_variant = "glass_oit",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::Forward,
                                    .provenance = DiagnosticProvenance::Mesh,
                                    .generated_mesh = "glass/unit-pane"});
        }
        Luminumbra::Rendering::AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLES}, 0, 6);
    }
    glBindVertexArray(0);

    // Restore the default blend state (per-buffer funcs revert to the global).
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void GlassOitPass::execute_resolve(const RenderContext& ctx, const GlassOitPassInput& input) {
    LUMIN_PROFILE_ZONE_N("GL GlassOitPass.execute_resolve");
    // the WBOIT resolve — the weighted-average glass
    // color composited over the lit scene with coverage = 1 - reveal. Runs
    // BEFORE the weather snapshot so god-rays/weather observe resolved glass.
    if (!input.glass_items || input.glass_items->empty() || m_fbo == 0 || !m_resolve_shader ||
        !m_resolve_shader->IsValid() || ctx.screen_quad_vao == 0) {
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
    glViewport(0,
               0,
               static_cast<GLsizei>(ctx.internal_w()),
               static_cast<GLsizei>(ctx.internal_h())); // into internal lighting FBO
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    m_resolve_shader->use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_accum_tex);
    m_resolve_shader->setInt("u_accum", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_reveal_tex);
    m_resolve_shader->setInt("u_reveal", 1);
    glBindVertexArray(ctx.screen_quad_vao);
    Luminumbra::Rendering::AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void GlassOitPass::destroy() {
    m_pane_locations.Reset();
    m_accum_shader.reset();
    m_resolve_shader.reset();
    m_accum_rejection.clear();
    m_resolve_rejection.clear();
    m_shaders_built = false;
    destroy_targets();
}

void GlassOitPass::destroy_targets() {
    if (m_fbo) {
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
    if (m_accum_tex) {
        glDeleteTextures(1, &m_accum_tex);
        m_accum_tex = 0;
    }
    if (m_reveal_tex && !m_reveal_borrowed) {
        glDeleteTextures(1, &m_reveal_tex);
    }
    m_reveal_tex = 0;
    m_reveal_borrowed = false;
    m_borrowed_reveal_tex = 0;
}

} // namespace Luminumbra::Rendering
