#include "SkyboxPass.h"
#include "../DiagnosticDrawTable.h"
#include "../ExposureModel.h"
#include "../GBufferTargets.h"
#include "../PerfLeverEnvironment.h"
#include "PassDepthState.h"
#include "PassGlHelpers.h"
#include "PostPass.h"
#include "core/Profiler.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/PassResources.h"

#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../SkyTwilightModel.h"
#include "../WeatherOverlayModel.h"
#include "core/IsolationConfig.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <glm/gtc/matrix_transform.hpp>

#include <optional>

namespace Luminumbra::Rendering {
namespace {
// The production overlay leaves its program current. Restore that same postcondition
// after capture, including unwinding; an inactive guard performs no GL calls.
struct WeatherProgramRestore {
    const Shader* shader = nullptr;
    ~WeatherProgramRestore() {
        if (shader) {
            shader->use();
        }
    }
};
} // namespace

SkyboxPass::SkyboxPass() = default;
SkyboxPass::~SkyboxPass() = default;

void SkyboxPass::init_shader(const std::filesystem::path& root_path) {
    invalidate_dome();
    // the atmospheric skybox (scattering, clouds, stars, aurora)
    // supersedes the original flat-gradient sky shader. It honors the same
    // uniform interface (u_sunDirection/u_moonDirection/u_sunIntensity/u_time)
    // plus defaulted u_atmosDensity/u_cloudCoverage/u_skyTint uniforms.
    m_skybox_shader =
        std::make_unique<Shader>((root_path / "res/shaders/skybox.vert").string().c_str(),
                                 (root_path / "res/shaders/skybox.frag").string().c_str());
    if (m_skybox_shader && m_skybox_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("skybox");
            layout && !m_skybox_shader->ValidateLayout(*layout)) {
            m_skybox_shader.reset();
        }
    }

    // screen-space weather overlay (rain/snow/fog/storm). Reuses
    // the fullscreen-quad vertex stage shared by the SSAO passes.
    m_weather_shader =
        std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                 (root_path / "res/shaders/weather_system.frag").string().c_str());
    // NB: weather_system.frag declares gPosition but never samples it (stripped) ->
    // the registry entry excludes it, so this validates clean + non-vacuously.
    if (m_weather_shader && m_weather_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("weather_overlay");
            layout && !m_weather_shader->ValidateLayout(*layout)) {
            m_weather_shader.reset();
        }
    }
}

void SkyboxPass::init_geometry(RenderResourceRegistry* registry) {
    m_registry = registry ? registry : &m_external;
    // Canonical 36-vertex skybox cube. The previous inline array had lost two
    // floats (106 of 108), so the last four faces rasterized as garbage
    // triangles and the upper sky rendered as black wedges (first caught by
    // skybox_visual_smoke looking up 30 degrees).
    static constexpr float skyboxVertices[] = {
        // back face (z = -1)
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        // left face (x = -1)
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        // right face (x = +1)
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        // front face (z = +1)
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        // top face (y = +1)
        -1.0f,
        1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        // bottom face (y = -1)
        -1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        -1.0f,
        1.0f,
        1.0f,
        -1.0f,
        1.0f,
    };
    static_assert(sizeof(skyboxVertices) == 108 * sizeof(float), "skybox cube must be 36 vertices");
    m_mesh = Rhi::create_dome(*m_registry, skyboxVertices);
}

void SkyboxPass::destroy_geometry() {
    Rhi::destroy_dome(*m_registry, m_mesh);
}

void SkyboxPass::reset_shader() {
    m_skybox_shader.reset();
    m_weather_shader.reset();
}

SkyboxPass::CallerState SkyboxPass::CallerState::QueryExternal() {
    return {.cull_enabled = Rhi::culling_enabled()};
}

void SkyboxPass::execute_external(const RenderContext& ctx,
                                  const Camera& camera,
                                  bool draw_weather_overlay) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_external");
    PassGl::ScopedDebugMarker group("skybox");
    return execute(ctx, camera, draw_weather_overlay, CallerState::QueryExternal());
}

namespace {
// Off OpenGL the atmosphere owns its tables, so the registry of the scene does not know them.
bool sky_table_lives(const RenderResourceRegistry& registry, Rhi::TextureHandle table) {
    if (const auto* device = Rhi::PassResources::current())
        return device->size(table, 0).first != 0;
    return registry.valid(table);
}
} // namespace

bool SkyboxPass::execute_dome(const RenderContext& ctx,
                              const Camera& camera,
                              const CallerState& caller,
                              Rhi::TextureHandle target) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_dome");
    if (!m_registry || ctx.registry != m_registry || !m_registry->valid(target) ||
        (caller.target && !m_registry->valid(caller.target)) ||
        (ctx.sky_lut_ready && (!sky_table_lives(*m_registry, ctx.sky_view) ||
                               !sky_table_lives(*m_registry, ctx.transmittance)))) {
        invalidate_dome();
        return false;
    }
    if (!m_skybox_shader || !m_skybox_shader->IsValid() ||
        !PerformanceLevers().Enabled(PerfLever::CloudReuse) || ctx.frozen_replay) {
        invalidate_dome();
        execute(ctx, camera, false, caller);
        return false;
    }
    // Translation drops out of the cube transform. Only stars and aurora use
    // time, and both exit before reading it in full daylight.
    const auto weather =
        ResolveWeatherOverlayState(*ctx.weather_state, ctx.weather_type, ctx.weather_intensity);
    const auto& cloud = ctx.cloud_state;
    const bool daylight = ctx.sky_day_factor >= 1.f && ctx.sun.direction.y <= 0.f;
    const DomeKey key{m_skybox_shader->ProgramGeneration(),
                      target,
                      glm::mat3(camera.GetViewMatrix()),
                      camera.Zoom,
                      camera.GetNearPlane(),
                      camera.GetFarPlane(),
                      static_cast<int>(ctx.screen_width),
                      static_cast<int>(ctx.screen_height),
                      static_cast<int>(ctx.isolation->backdrop),
                      ctx.sun.direction,
                      ctx.moon_direction,
                      ctx.sun.intensity,
                      ctx.moon_illumination,
                      ctx.sky_day_factor,
                      daylight ? 0.f : ctx.time_seconds,
                      glm::clamp(ResolveWeatherOvercast(weather), 0.f, 1.f),
                      ctx.sky_lut_ready,
                      ctx.sky_view,
                      ctx.transmittance,
                      cloud.scroll_offset,
                      cloud.coverage_amount,
                      cloud.biome_variation,
                      cloud.plane_height,
                      cloud.shadow_strength,
                      ctx.biome_tint,
                      ctx.volumetric_quality > 0};
    if (m_dome == key) {
        // Leave the depth state a reduced dome draw would have left.
        PassDepthState{.function = GL_GREATER, .write_mask = GL_FALSE, .test_enabled = GL_FALSE}
            .Restore();
        return true;
    }
    invalidate_dome();
    // A refused draw leaves nothing to keep.
    const auto drawn = *ctx.skybox_draw_counter;
    execute(ctx, camera, false, caller);
    if (*ctx.skybox_draw_counter != drawn)
        m_dome = key;
    return false;
}

void SkyboxPass::execute(const RenderContext& ctx,
                         const Camera& camera,
                         bool draw_weather_overlay,
                         const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute");
    if (ctx.registry != m_registry || !m_skybox_shader || !m_skybox_shader->IsValid() ||
        (ctx.fullscreen.scene.target && !m_registry->valid(ctx.fullscreen.scene.target)))
        return;
    glm::mat4 projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                (float)ctx.screen_width / (float)ctx.screen_height,
                                                camera.GetNearPlane(),
                                                camera.GetFarPlane());
    const bool sky_lut_ready = ctx.sky_lut_ready;
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const Rhi::SampledTexture textures[] = {
        {"u_skyViewLut",
         sky_lut_ready ? inputs.sky : Rhi::TextureHandle{},
         Rhi::ViewDimension::Image2D,
         !sky_lut_ready},
        {"u_transmittanceLut",
         sky_lut_ready ? inputs.transmittance : Rhi::TextureHandle{},
         Rhi::ViewDimension::Image2D,
         !sky_lut_ready}};
    const auto write = [&](Rhi::ProgramHandle) {
        //  isolation backdrop override: flat-fill the background instead of the sky
        // dome so an isolated subsystem reads against a void/greenscreen/checker. Default
        // Scene -> mode 0 (byte-stable). (Transparent is a v1 void fallback; the RGBA
        // capture chain is a v2 deferral.)
        {
            namespace SH = Luminumbra::Client::ScenarioHarness;
            const SH::IsolationConfig& iso = *ctx.isolation;
            int backdrop_mode = 0;
            glm::vec3 backdrop_color(0.02f);
            switch (iso.backdrop) {
                case SH::BackdropMode::Void:
                    backdrop_mode = 1;
                    backdrop_color = glm::vec3(0.02f);
                    break;
                case SH::BackdropMode::Greenscreen:
                    backdrop_mode = 2;
                    backdrop_color = glm::vec3(0.0f, 1.0f, 0.0f);
                    break;
                case SH::BackdropMode::Checker:
                    backdrop_mode = 3;
                    break;
                case SH::BackdropMode::Transparent:
                    backdrop_mode = 1;
                    backdrop_color = glm::vec3(0.02f);
                    break;
                case SH::BackdropMode::Scene:
                default:
                    backdrop_mode = 0;
                    break;
            }
            m_skybox_shader->setInt("u_backdropMode", backdrop_mode);
            m_skybox_shader->setVec3("u_backdropColor", backdrop_color);
        }
        glm::mat4 view = glm::mat4(glm::mat3(camera.GetViewMatrix())); // remove translation
        m_skybox_shader->setMat4("view", view);
        m_skybox_shader->setMat4("projection", projection);
        // The pipeline stores light-travel directions (sun shines downward at
        // noon). The skybox shader compares dot(viewDir, u_sunDirection) against
        // ~1 to place the sun/moon discs, so it needs the toward-body directions:
        // with the old wiring the discs sat below the horizon and never rendered.
        const glm::vec3 toward_sun = -ctx.sun.direction;
        m_skybox_shader->setVec3("u_sunDirection", toward_sun);
        m_skybox_shader->setVec3("u_moonDirection", -ctx.moon_direction);
        m_skybox_shader->setFloat("u_moonIllum", ctx.moon_illumination);
        m_skybox_shader->setInt("u_nightDetail", ctx.volumetric_quality > 0 ? 1 : 0);
        m_skybox_shader->setFloat("u_sunIntensity", ctx.sun.intensity);
        // continuous day->twilight->night factor from the
        // sun elevation (1 sun high, ~0 sun below horizon). The dome derives its
        // brightness/tint from this instead of the clamped u_sunIntensity, so the
        // dusk dome warms/darkens and the night dome goes genuinely dark in lockstep
        // with the terrain lighting that shares the same elevation signal.
        m_skybox_shader->setFloat("u_skyDayFactor", ctx.sky_day_factor);
        m_skybox_shader->setVec3("u_biomeTint", ctx.biome_tint);
        m_skybox_shader->setFloat("u_nightSkyGain",
                                  NightSkyRadianceGain(SkyTwilightGlow(toward_sun.y)));
        m_skybox_shader->setFloat("u_moonSkyLight",
                                  MoonAdaptation(ctx.moon_illumination, -ctx.moon_direction.y));
        m_skybox_shader->setFloat("u_time", ctx.time_seconds);
        m_skybox_shader->setFloat("u_displayExposure", PostPass::presented_exposure(ctx));
        // The reduced dome stays display-encoded until the composite upsamples it.
        m_skybox_shader->setInt("u_displayEncoded", caller.reduced ? 1 : 0);
        //  bind the Hillaire scattering LUTs. The sky-view LUT supplies the
        // dome COLOR and the transmittance LUT colors the sun disc; both are shared
        // with the lighting pass + aerial-perspective term for a coherent palette.
        m_skybox_shader->setInt("u_useSkyLut", sky_lut_ready ? 1 : 0);
        // dot(toward-sun, up): the transmittance LUT's mu axis. up is +Y; the
        // pipeline stores the light-travel direction, so toward-sun is -direction.
        m_skybox_shader->setFloat("u_sunCosZenith", toward_sun.y);
        // push the wind-advected cloud-coverage state to the sky-dome.
        // The shader holds GLSL defaults, but the live scroll offset/coverage must be
        // pushed each frame or the dome clouds never drift (and never register with the
        // lighting-pass cast shadow that shares cloudCoverageAt).  .
        // The dome cloud LAYER is always present at the state's fair-weather coverage
        // (default 0.45) -- matching the legacy always-on sky clouds the SkyboxVisual
        // palette gate frames; the cloud.enabled flag gates the PROJECTED CAST SHADOW
        // + wind scroll in the lighting pass, not the visual dome layer.
        {
            const CloudRenderState& cloud = ctx.cloud_state;
            const float coverage = cloud.coverage_amount;
            m_skybox_shader->setVec2("u_cloudScrollOffset", cloud.scroll_offset);
            m_skybox_shader->setFloat("u_cloudCoverageAmount", coverage);
            m_skybox_shader->setFloat("u_cloudBiomeVariation", cloud.biome_variation);
            m_skybox_shader->setFloat("u_cloudPlaneHeight", cloud.plane_height);
            m_skybox_shader->setFloat("u_cloudShadowStrength", cloud.shadow_strength);
        }

        // Twilight uniforms follow the sun elevation, adding a cool-to-warm glow only
        // above astronomical twilight and handing over to the scattering dome in daylight.
        //  (defect 5) AURORA gate -- a deep-night-only strength from the sun's RAW
        //  elevation. u_skyDayFactor cannot separate dusk (sun on the horizon) from
        //  night (sun below), so derive the gate here: the sun must be clearly below
        //  the horizon (sun_up_factor well negative) before the aurora opens. 0 through
        //  day + dusk, ramping to 1 only in deep night -> no aurora smear at dusk.
        //  (defect 3) NIGHT-STORM floor -- push the storm intensity so the shader can
        //  hold a small dark-grey sky floor at night (legible storm) without lifting
        //  the clear-night dome. 0 for clear sky.
        {
            // sun_up_factor = dot(light-travel-dir, down) = sun elevation sign; >0 day,
            // ~0 at the horizon (dusk/dawn), negative once the sun has set.
            const float sun_up_factor = glm::dot(ctx.sun.direction, glm::vec3(0.0f, -1.0f, 0.0f));
            // Open only once the sun is WELL below the horizon so the aurora is fully
            // absent through dusk/twilight (the TimeOfDaySweep aurora-gating asserts no
            // green chroma at dusk) and only the deep-night sky shows curtains: 0 at
            // sun_up_factor >= -0.22 (dusk/twilight), full by -0.42 (deep night).
            const float aurora_strength = glm::smoothstep(-0.22f, -0.42f, sun_up_factor);
            m_skybox_shader->setFloat("u_auroraStrength", aurora_strength);
            m_skybox_shader->setFloat("u_skyTwilight", SkyTwilightGlow(sun_up_factor));
            m_skybox_shader->setFloat("u_skyTwilightWarmth", SkyTwilightWarmth(sun_up_factor));

            const auto weather = ResolveWeatherOverlayState(
                *ctx.weather_state, ctx.weather_type, ctx.weather_intensity);
            const float storm_floor = glm::clamp(ResolveWeatherOvercast(weather), 0.0f, 1.0f);
            m_skybox_shader->setFloat("u_stormSkyFloor", storm_floor);
        }
    };
    const bool inherited = !caller.extent.width && !caller.extent.height;
    const Rhi::Extent size =
        inherited ? Rhi::Extent{ctx.screen_width, ctx.screen_height} : caller.extent;
    if (!Rhi::current_device().graphics().draw(
            {.program = m_skybox_shader->handle(),
             .resources = *m_registry,
             .target = caller.target,
             .width = size.width,
             .height = size.height,
             .geometry = m_mesh.geometry,
             .state = Rhi::Dome{caller.cull_enabled, inherited, caller.reduced},
             .binding_exit = Rhi::BindingExit::Unbind,
             .textures = textures,
             .write = Rhi::ParameterWriter(write)}))
        return;
    (*ctx.skybox_draw_counter)++;

    if (draw_weather_overlay && ctx.weather_type != WeatherType::None &&
        ctx.weather_intensity > 0.0f) {
        PassGl::ScopedDebugMarker weather_group("weather_overlay");
        execute_weather_overlay(ctx, camera, projection);
    }
}

void SkyboxPass::execute_weather_overlay(const RenderContext& ctx, const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_weather_overlay");
    if (ctx.weather_type == WeatherType::None || ctx.weather_intensity <= 0.0f) {
        return;
    }
    const glm::mat4 projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                      static_cast<float>(ctx.screen_width) /
                                                          static_cast<float>(ctx.screen_height),
                                                      camera.GetNearPlane(),
                                                      camera.GetFarPlane());
    execute_weather_overlay(ctx, camera, projection);
}

void SkyboxPass::execute_weather_overlay(const RenderContext& ctx,
                                         const Camera& camera,
                                         const glm::mat4& projection) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_weather_overlay");
    if (!m_weather_shader || !m_weather_shader->IsValid()) {
        return;
    }
    // The pipeline has already copied the post-water scene to the opaque snapshot.
    if (!ctx.registry)
        return;
    auto& registry = *ctx.registry;
    const auto inputs = Rhi::draw_inputs(ctx, registry);
    const auto& [scene, depth, quad] = inputs.shared;
    if (!registry.valid(scene.target) || !registry.valid(scene.opaque) || !registry.valid(quad) ||
        (depth && !registry.valid(depth)) || (inputs.normal && !registry.valid(inputs.normal)) ||
        (inputs.position && !registry.valid(inputs.position)))
        return;
    const Rhi::SampledTexture textures[] = {
        {"u_sceneColor", scene.opaque},
        {"u_sceneDepth", depth, Rhi::ViewDimension::Image2D, true},
        {"gNormal", inputs.normal, Rhi::ViewDimension::Image2D, true, 3}};
    Shader* draw_shader = m_weather_shader.get();
    WeatherProgramRestore diagnostic_program;
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        Rhi::attach_forward(
            diagnostic_attachment, registry, scene.target, {ctx.internal_w(), ctx.internal_h()});
        diagnostic_program.shader = m_weather_shader.get();
        draw_shader = capture->variant(draw_shader, false);
    }

    if (!draw_shader || (!draw_shader->DeclaredLayout() &&
                         !draw_shader->ValidateLayout(*FindPassExpectedLayout("weather_overlay"))))
        return;
    const auto write = [&](Rhi::ProgramHandle) {
        draw_shader->setFloat("u_time", ctx.time_seconds);
        draw_shader->setVec3("u_cameraPos", camera.Position);
        draw_shader->setMat4("u_inverseView", glm::inverse(camera.GetViewMatrix()));
        draw_shader->setMat4("u_inverseProjection",
                             ctx.far_world_ladder ? ctx.gbuffer_inverse_projection
                                                  : glm::inverse(projection));
        // Weather fog scattering follows the lighting-pass convention (the
        // light-travel direction), unlike the skybox disc uniforms above.
        draw_shader->setVec3("u_sunDirection", ctx.sun.direction);
        draw_shader->setVec3("u_sunColor", ctx.sun.color);
        draw_shader->setFloat("u_sunIntensity", ctx.sun.intensity);

        // the weather uniforms are SIM-DRIVEN when a replicated weather
        // state has been pushed (one-way, ): the WeatherSystem region category +
        // precip + nearest-storm + advected wind feed u_rainIntensity/u_snowIntensity/
        // u_fogDensity/u_stormIntensity/u_windDirection/u_windStrength directly. The
        // legacy set_weather DEBUG mapping (deriving the uniforms from a single
        // WeatherType+intensity) is the FALLBACK for non-driven callers. Geometry already applies
        // wetness when surface history is bound. Only standalone overlays need the legacy response.
        const auto weather =
            ResolveWeatherOverlayState(*ctx.weather_state, ctx.weather_type, ctx.weather_intensity);
        draw_shader->setFloat("u_rainIntensity", weather.rain_intensity);
        draw_shader->setFloat("u_snowIntensity", weather.snow_intensity);
        draw_shader->setFloat("u_fogDensity", weather.fog_density);
        draw_shader->setFloat("u_stormIntensity", ResolveWeatherOvercast(weather));
        if (ctx.surface_weather)
            draw_shader->setFloat("u_wetness", 0.0f);
        else
            draw_shader->setFloat("u_wetness", weather.wetness);
        draw_shader->setVec3("u_windDirection", weather.wind_direction);
        draw_shader->setFloat("u_windStrength", weather.wind_strength);

        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            capture->write_current({.mesh_path = {},
                                    .shader_variant = "weather_overlay",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::Forward,
                                    .provenance = DiagnosticProvenance::Mesh,
                                    .generated_mesh = "weather-overlay/fullscreen-quad"});
        }
    };
    (void)Rhi::current_device().graphics().draw_fullscreen(
        {.program = draw_shader->handle(),
         .resources = registry,
         .target = scene.target,
         .width = ctx.internal_w(),
         .height = ctx.internal_h(),
         .geometry = quad,
         .state = Rhi::Overlay{{}, inputs.position},
         .binding_exit = Rhi::BindingExit::Keep,
         .textures = textures,
         .write = Rhi::ParameterWriter(write),
         .transparency = ctx.transparency});
}

void SkyboxPass::composite(const RenderContext& ctx,
                           const Shader& shader,
                           Rhi::TextureHandle clouds) {
    if (!ctx.registry)
        return;
    const auto inputs = ctx.fullscreen_inputs();
    const Rhi::SampledTexture textures[] = {{"u_cloudColor", clouds},
                                            {"u_sceneDepth", inputs.sampled_depth}};
    const Rhi::Parameter parameters[] = {{"u_displayExposure", PostPass::presented_exposure(ctx)}};
    (void)Rhi::current_device().graphics().draw_fullscreen(
        {.program = shader.handle(),
         .resources = *ctx.registry,
         .target = inputs.scene.target,
         .width = ctx.internal_w(),
         .height = ctx.internal_h(),
         .geometry = inputs.quad,
         .state = Rhi::Composite{},
         .binding_exit = Rhi::BindingExit::Unbind,
         .textures = textures,
         .parameters = parameters});
}

} // namespace Luminumbra::Rendering
