#include "AerialPass.h"
#include "PostPass.h"
#include "core/Profiler.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "../PassShaderLayouts.h"
#include "../WeatherOverlayModel.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <glm/gtc/matrix_transform.hpp>

namespace Luminumbra::Rendering {

AerialPass::AerialPass() = default;
AerialPass::~AerialPass() = default;

void AerialPass::init_shader(const std::filesystem::path& root_path) {
    //  analytic aerial-perspective term wiring the dormant
    // volumetric_lighting.frag as a fullscreen pass over the lit scene. Reuses
    // the SSAO fullscreen-quad vertex stage.
    m_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/ssao.vert").string().c_str(),
        (root_path / "res/shaders/volumetric_lighting.frag").string().c_str());
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("aerial_perspective");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void AerialPass::reset_shader() {
    m_shader.reset();
}

void AerialPass::set_froxel_input(int volumetric_quality, Rhi::TextureHandle integrated_texture) {
    m_volumetric_quality = volumetric_quality;
    m_froxel_integrated_texture = integrated_texture;
}

void AerialPass::execute(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL AerialPass.execute");
    if (!m_shader || !m_shader->IsValid() || !ctx.registry || !ctx.sky_lut_ready)
        return;
    const auto [scene, depth, quad] = ctx.fullscreen_inputs();
    if (!quad || !scene.target || !depth)
        return;
    const Camera& camera = *ctx.camera;
    const auto projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                 static_cast<float>(ctx.screen_width) /
                                                     static_cast<float>(ctx.screen_height),
                                                 camera.GetNearPlane(),
                                                 camera.GetFarPlane());
    const float sun_up = glm::dot(ctx.sun.direction, glm::vec3(0.0f, -1.0f, 0.0f));
    const auto weather =
        ResolveWeatherOverlayState(ctx.weather_state ? *ctx.weather_state : WeatherRenderState{},
                                   ctx.weather_type,
                                   ctx.weather_intensity);
    const bool froxel_on = m_volumetric_quality > 0 && m_froxel_integrated_texture;
    // The projection probe runs with unbound LUTs. The volume is unbound
    // explicitly in analytic mode, even after a frame with volumetrics.
    const Rhi::SampledTexture inputs[] = {
        {"gDepth", depth},
        {"u_skyViewLut", ctx.sky_view, Rhi::ViewDimension::Image2D, true},
        {"u_transmittanceLut", ctx.transmittance, Rhi::ViewDimension::Image2D, true},
        {"u_froxelIntegrated",
         froxel_on ? m_froxel_integrated_texture : Rhi::TextureHandle{},
         Rhi::ViewDimension::Volume3D,
         !froxel_on},
    };
    const Rhi::Parameter parameters[] = {
        {"u_inverseView", glm::inverse(camera.GetViewMatrix())},
        {"u_farWorldLadder", ctx.far_world_ladder ? 1 : 0},
        {"u_inverseProjection",
         ctx.far_world_ladder ? ctx.gbuffer_inverse_projection : glm::inverse(projection)},
        {"u_viewPos", camera.Position},
        {"u_sunDirection", -ctx.sun.direction},
        {"u_sunCosZenith", sun_up},
        {"u_skyDayFactor", ctx.sky_day_factor},
        {"u_underwater", ctx.underwater_factor},
        {"u_aerialDensity", ctx.aerial_density},
        {"u_aerialMaxDistance", ctx.aerial_max_distance},
        {"u_inscatterStrength", ctx.inscatter_strength},
        {"u_displayExposure", PostPass::presented_exposure(ctx)},
        {"u_atmosphereWarmth", ctx.atmosphere_warmth},
        {"u_stormIntensity", weather.storm_intensity},
        {"u_volumetricMode", froxel_on ? 1 : 0},
    };
    (void)Rhi::current_device().graphics().draw_fullscreen({
        .program = m_shader->handle(),
        .resources = *ctx.registry,
        .target = scene.target,
        .width = ctx.internal_w(),
        .height = ctx.internal_h(),
        .geometry = quad,
        .state = Rhi::Blend::SourceAlpha,
        .binding_exit = Rhi::BindingExit::Keep,
        .textures = inputs,
        .parameters = parameters,
        .transparency = ctx.transparency,
    });
}

} // namespace Luminumbra::Rendering
