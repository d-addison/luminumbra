#include "GodRaysPass.h"
#include "core/Profiler.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "../PassShaderLayouts.h"
#include "rendering/Shader.h"

#include <cassert>

namespace Luminumbra::Rendering {

GodRaysPass::GodRaysPass() = default;
GodRaysPass::~GodRaysPass() = default;

void GodRaysPass::init_shader(const std::filesystem::path& root_path) {
    // Screen-space crepuscular rays.
    m_shader = std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                        (root_path / "res/shaders/god_rays.frag").string().c_str());
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("god_rays");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void GodRaysPass::reset_shader() {
    m_shader.reset();
}

void GodRaysPass::execute(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL GodRaysPass.execute");
    // Sample the separate opaque snapshot, never the active color attachment.
    if (!m_shader || !m_shader->IsValid() || !ctx.screen_quad_vao || !ctx.lit_scene.id ||
        !(ctx.sun_visible > 0.002f) || !ctx.opaque_scene || !ctx.gbuffer_depth) {
        return;
    }

    const Rhi::SampledTexture inputs[] = {{"u_scene", ctx.opaque_scene},
                                          {"u_sceneDepth", ctx.gbuffer_depth}};
    const Rhi::Parameter parameters[] = {
        {"u_sunUV", Vec2(ctx.sun_uv_x, ctx.sun_uv_y)},
        {"u_sunVisible", ctx.sun_visible},
        {"u_strength", 0.85f},
    };
    [[maybe_unused]] const bool submitted = Rhi::current_device().graphics().draw_fullscreen({
        .shader = *m_shader,
        .target = adopt_fbo(ctx.lit_scene.id),
        .width = ctx.internal_w(),
        .height = ctx.internal_h(),
        .quad = ctx.screen_quad_vao,
        .blend = Rhi::Blend::Additive,
        .binding_exit = Rhi::BindingExit::Unbind,
        .textures = inputs,
        .parameters = parameters,
    });
    assert(submitted);
}

} // namespace Luminumbra::Rendering
