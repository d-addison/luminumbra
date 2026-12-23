#include "GlassOitPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "../rhi/DrawResources.h"
#include "core/Profiler.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering {

namespace {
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
    m_pane_locations = {};
    m_accum_shader =
        std::make_unique<Shader>((root_path / "res/shaders/glass_oit.vert").string().c_str(),
                                 (root_path / "res/shaders/glass_oit.frag").string().c_str());
    // The expectation is registered even when the program failed to build, so a later
    // Shader::Reload re-validates against it instead of adopting an unchecked layout.
    ExpectedLayout layout;
    layout.pass_name = "glass_oit";
    layout.samplers = {{"u_opaqueScene", SamplerType::Sampler2D, -1},
                       {"u_baseColor", SamplerType::Sampler2D, -1},
                       {"u_emissive", SamplerType::Sampler2D, -1},
                       {"u_metallicRoughness", SamplerType::Sampler2D, -1},
                       {"u_thicknessMap", SamplerType::Sampler2D, -1},
                       {"u_transmissionMap", SamplerType::Sampler2D, -1},
                       {"u_opaqueDepth", SamplerType::Sampler2D, -1},
                       {"u_opaqueMotion", SamplerType::Sampler2D, -1}};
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
                       {"u_reveal", SamplerType::Sampler2D, -1},
                       {"u_divergence", SamplerType::Sampler2D, -1}};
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

bool GlassOitPass::create_targets(const RenderContext& ctx, const Rhi::LitScene& scene) {
    return m_targets.create(
        ctx.registry ? *ctx.registry : m_external, scene, {ctx.internal_w(), ctx.internal_h()});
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
    // A rejected command leaves the previous contents intact. Never resolve them.
    m_accumulated = false;
    const bool panes =
        input.glass_items && !input.glass_items->empty() && (input.pane || input.glass_vao != 0);
    if (!panes && !input.meshes) {
        return;
    }
    PaneCoverageRefusal pane_coverage;
    if (!m_shaders_built) {
        if (ctx.frozen_replay)
            return;
        // Lazy fallback when prewarm did not run: shaders first, then the targets below.
        build_shaders(input.root_path);
    }
    if (!shaders_ready() || (!ctx.camera && !ctx.render_view) ||
        (ctx.frozen_replay && !has_targets()))
        return;

    auto& registry = ctx.registry ? *ctx.registry : m_external;
    const auto inputs = Rhi::glass_inputs(ctx, registry, input.glass_vao, input.pane);
    const auto& scene = inputs.shared.scene;
    if (!m_targets.attempted() && !create_targets(ctx, scene))
        return;
    if (!has_targets())
        return;

    auto* capture = GBufferDiagnosticCapture::Current();
    if (capture && !inputs.shared.quad) {
        capture->unsupported(
            "glass_resolve_unavailable", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
    }
    // Runtime batches have no stable per-instance history key. A changed stream
    // (including a reorder) cannot certify correspondence for its highlights.
    if (ctx.transparency && !ctx.frozen_replay) {
        bool changed = false;
        const auto previous_count = m_previous_models.size();
        std::size_t index = 0;
        const auto track = [&](const glm::mat4& model) {
            if (index < m_previous_models.size()) {
                changed |= model != m_previous_models[index];
                m_previous_models[index] = model;
            } else {
                m_previous_models.push_back(model);
            }
            ++index;
        };
        if (panes)
            for (const auto& pane : *input.glass_items)
                track(pane.model);
        if (const auto snapshot = input.meshes.authored.snapshot.lock()) {
            for (const auto& draw : snapshot->draws)
                if (Rhi::history_class(draw) == HistoryClass::Transparent)
                    track(glm::mat4(glm::make_mat4(draw.model.data())));
        }
        for (const auto& batch : input.meshes.runtime)
            for (const auto& model : batch.models)
                track(model);
        m_transforms_changed = changed || (previous_count != 0 && index != previous_count);
        m_previous_models.resize(index);
    }
    m_accumulated = Rhi::current_device().graphics().draw_glass({
        .resources = registry,
        .targets = m_targets.handle(),
        .depth = scene.depth,
        .opaque = scene.opaque,
        .pane = inputs.pane,
        .extent = {ctx.internal_w(), ctx.internal_h()},
        .program = m_accum_shader->handle(),
        .bindings = m_pane_locations,
        .panes = panes ? std::span(*input.glass_items) : std::span<const GlassPaneItem>{},
        .view = ctx.view,
        .projection = ctx.projection,
        .camera = ctx.camera ? ctx.camera->Position : glm::make_vec3(ctx.render_view->eye().data()),
        .diagnostic_source = capture ? m_accum_shader.get() : nullptr,
        .meshes = input.meshes,
        .transparency = ctx.transparency,
        .sampled_depth = inputs.shared.sampled_depth,
        .motion = inputs.motion,
        .previous_view_projection = ctx.prev_view_proj,
        .transforms_changed = m_transforms_changed,
    });
    if (m_accumulated)
        pane_coverage.disarm();
}

void GlassOitPass::execute_resolve(const RenderContext& ctx, const GlassOitPassInput& input) {
    LUMIN_PROFILE_ZONE_N("GL GlassOitPass.execute_resolve");
    // the WBOIT resolve — the weighted-average glass
    // color composited over the lit scene with coverage = 1 - reveal. Runs
    // BEFORE the weather snapshot so god-rays/weather observe resolved glass.
    if (!m_accumulated || (!input.meshes && (!input.glass_items || input.glass_items->empty())) ||
        !m_resolve_shader || !m_resolve_shader->IsValid())
        return;
    auto& registry = ctx.registry ? *ctx.registry : m_external;
    const auto& shared = Rhi::draw_inputs(ctx, registry).shared;
    (void)Rhi::current_device().graphics().resolve_glass({
        .resources = registry,
        .targets = m_targets.handle(),
        .destination = shared.scene.target,
        .quad = shared.quad,
        .extent = {ctx.internal_w(), ctx.internal_h()},
        .program = m_resolve_shader->handle(),
        .preserve_alpha = ctx.static_studio,
        .transparency = ctx.transparency,
    });
}

void GlassOitPass::destroy() {
    m_pane_locations = {};
    m_accum_shader.reset();
    m_resolve_shader.reset();
    m_accum_rejection.clear();
    m_resolve_rejection.clear();
    m_shaders_built = false;
    destroy_targets();
}

void GlassOitPass::destroy_targets() {
    m_accumulated = false;
    m_previous_models.clear();
    m_transforms_changed = false;
    m_targets.reset();
    m_external.clear_adopted();
}

} // namespace Luminumbra::Rendering
