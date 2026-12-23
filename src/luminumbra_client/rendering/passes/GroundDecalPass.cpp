#include "GroundDecalPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "core/Profiler.h"

#include "../Camera.h"
#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../RenderContext.h"     // position texture + camera via ctx
#include "../Shader.h"

#include <glm/gtc/matrix_inverse.hpp>

#include <optional>

namespace Luminumbra::Rendering {

GroundDecalPass::GroundDecalPass() = default;
GroundDecalPass::~GroundDecalPass() = default;

void GroundDecalPass::init_shader(const std::filesystem::path& root_path) {
    const std::string vert = (root_path / "res/shaders/fullscreen_tri.vert").string();
    const std::string frag = (root_path / "res/shaders/scent_decal.frag").string();
    m_shader = std::make_unique<Shader>(vert.c_str(), frag.c_str());
    // validate gPosition + u_scentField against the registry.
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("scent_decal");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void GroundDecalPass::init_buffers() {
    m_draw.init_buffers();
}

void GroundDecalPass::destroy_buffers() {
    m_draw.destroy_buffers();
}

void GroundDecalPass::reset_shader() {
    m_shader.reset();
}

void GroundDecalPass::update_scent(const ScentFieldRenderMirror& mirror) {
    m_draw.update_scent(mirror);
}

void GroundDecalPass::execute(const RenderContext& ctx, bool traces) {
    LUMIN_PROFILE_ZONE_N("GL GroundDecalPass.execute");
    if (!active() || !m_shader || !m_shader->IsValid())
        return;

    // The decal projects each ground pixel through the inverse view; the frame camera
    // supplies it (identity fallback only if a context arrives without one).
    const glm::mat4 inverse_view =
        ctx.camera ? glm::inverse(ctx.camera->GetViewMatrix()) : glm::mat4(1.0f);

    Shader* draw_shader = m_shader.get();
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    auto draw = m_draw.prepare(ctx, draw_shader->handle(), diagnostic_attachment, traces);
    if (!draw.has_value())
        return;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        draw_shader = capture->variant(draw_shader, false);
        draw->program = draw_shader->handle();
        if (!draw_shader->DeclaredLayout() &&
            !draw_shader->ValidateLayout(*FindPassExpectedLayout("scent_decal"))) {
            capture->abort();
            return;
        }
    }
    const auto write = [&](Rhi::ProgramHandle) {
        draw_shader->setInt("u_farWorldLadder", ctx.far_world_ladder ? 1 : 0);
        draw_shader->setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection);
        draw_shader->setMat4("u_inverseView", inverse_view);
        draw_shader->setVec2("u_scentWorldOrigin", m_draw.origin());
        draw_shader->setFloat("u_scentInvWorldSpan", m_draw.inverse_span());
        draw_shader->setFloat("u_scentScale", m_scent_scale);
        draw_shader->setInt("u_traceMode", traces ? 1 : 0);

        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            DiagnosticSubmission submission{.mesh_path = {},
                                            .shader_variant = "scent_decal",
                                            .chunk = {},
                                            .lod = 0,
                                            .ownership = DiagnosticOwnership::Live,
                                            .pass = DiagnosticPass::Forward,
                                            .provenance = DiagnosticProvenance::Mesh,
                                            .generated_mesh = "scent-decal/fullscreen-triangle"};
            if (traces) {
                submission.shader_variant = "ground_traces";
                submission.generated_mesh = "trace-decal/fullscreen-triangle";
            }
            capture->write_current(submission);
        }
    };
    draw->write = Rhi::ParameterWriter(write);
    if (!Rhi::current_device().graphics().draw_scene(*draw)) {
        if (auto* capture = GBufferDiagnosticCapture::Current())
            capture->abort();
    }
}

} // namespace Luminumbra::Rendering
