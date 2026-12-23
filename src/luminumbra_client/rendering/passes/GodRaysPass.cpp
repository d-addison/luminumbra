#include "GodRaysPass.h"
#include "core/Profiler.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "../PassShaderLayouts.h"
#include "rendering/Shader.h"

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
    if (!m_shader || !m_shader->IsValid() || !ctx.registry || !(ctx.sun_visible > 0.002f))
        return;
    const auto [scene, depth, quad] = ctx.fullscreen_inputs();
    if (!quad || !scene.target || !depth || !scene.opaque)
        return;

    const Rhi::SampledTexture inputs[] = {{"u_scene", scene.opaque}, {"u_sceneDepth", depth}};
    const Rhi::Parameter parameters[] = {
        {"u_sunUV", Vec2(ctx.sun_uv_x, ctx.sun_uv_y)},
        {"u_sunVisible", ctx.sun_visible},
        {"u_strength", 0.85f},
    };
    (void)Rhi::current_device().graphics().draw_fullscreen({
        .program = m_shader->handle(),
        .resources = *ctx.registry,
        .target = scene.target,
        .width = ctx.internal_w(),
        .height = ctx.internal_h(),
        .geometry = quad,
        .state = Rhi::Blend::Additive,
        .binding_exit = Rhi::BindingExit::Unbind,
        .textures = inputs,
        .parameters = parameters,
        .transparency = ctx.transparency,
    });
}

} // namespace Luminumbra::Rendering
