#include "SkyboxPass.h"
#include "../DiagnosticDrawTable.h"
#include "../ExposureModel.h"
#include "../GBufferTargets.h"
#include "../PerfLeverEnvironment.h"
#include "core/Profiler.h"
#include "rendering/AttributedGl.h"

#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../SkyTwilightModel.h"
#include "../WeatherOverlayModel.h"
#include "PassGlHelpers.h"
#include "core/IsolationConfig.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <GLFW/glfw3.h>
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
            AttributedGl::UseProgram(glUseProgram, shader->Id());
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

void SkyboxPass::init_geometry() {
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
    glGenVertexArrays(1, &m_skybox_vao);
    glGenBuffers(1, &m_skybox_vbo);

    glBindVertexArray(m_skybox_vao);
    PassGl::label_gl_object(GL_VERTEX_ARRAY, m_skybox_vao, "skybox.vao");
    glBindBuffer(GL_ARRAY_BUFFER, m_skybox_vbo);
    PassGl::label_gl_object(GL_BUFFER, m_skybox_vbo, "skybox.vbo");
    glBufferData(GL_ARRAY_BUFFER, sizeof(skyboxVertices), &skyboxVertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)nullptr);
    glBindVertexArray(0);
}

void SkyboxPass::destroy_geometry() {
    if (m_skybox_vao) {
        glDeleteVertexArrays(1, &m_skybox_vao);
        m_skybox_vao = 0;
    }
    if (m_skybox_vbo) {
        glDeleteBuffers(1, &m_skybox_vbo);
        m_skybox_vbo = 0;
    }
}

void SkyboxPass::reset_shader() {
    m_skybox_shader.reset();
    m_weather_shader.reset();
}

SkyboxPass::CallerState SkyboxPass::CallerState::QueryExternal() {
    return {.cull_enabled = glIsEnabled(GL_CULL_FACE)};
}

void SkyboxPass::execute_external(const RenderContext& ctx,
                                  const Camera& camera,
                                  bool draw_weather_overlay) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_external");
    PassGl::ScopedDebugMarker group("skybox");
    return execute(ctx, camera, draw_weather_overlay, CallerState::QueryExternal());
}

bool SkyboxPass::execute_dome(const RenderContext& ctx,
                              const Camera& camera,
                              const CallerState& caller,
                              GLuint target) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute_dome");
    if (!target || !m_skybox_shader || !m_skybox_shader->IsValid() ||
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
                      ctx.sky_view_lut.id,
                      ctx.transmittance_lut.id,
                      cloud.scroll_offset,
                      cloud.coverage_amount,
                      cloud.biome_variation,
                      cloud.plane_height,
                      cloud.shadow_strength};
    if (m_dome == key) {
        glDepthFunc(GL_GREATER);
        return true;
    }
    invalidate_dome();
    execute(ctx, camera, false, caller);
    m_dome = key;
    return false;
}

void SkyboxPass::execute(const RenderContext& ctx,
                         const Camera& camera,
                         bool draw_weather_overlay,
                         const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL SkyboxPass.execute");
    if (!m_skybox_shader || !m_skybox_shader->IsValid())
        return;
    glDepthFunc(GL_GEQUAL);
    // The camera sits inside the skybox cube, so its upward faces wind
    // clockwise from the inside view and were backface-culled (black wedges
    // above ~50 degrees elevation, first caught by skybox_visual_smoke).
    const GLboolean cull_was_enabled = caller.cull_enabled;
    if (cull_was_enabled) {
        glDisable(GL_CULL_FACE);
    }
    m_skybox_shader->use();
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
    glm::mat4 projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                (float)ctx.screen_width / (float)ctx.screen_height,
                                                camera.GetNearPlane(),
                                                camera.GetFarPlane());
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
    m_skybox_shader->setFloat("u_sunIntensity", ctx.sun.intensity);
    // continuous day->twilight->night factor from the
    // sun elevation (1 sun high, ~0 sun below horizon). The dome derives its
    // brightness/tint from this instead of the clamped u_sunIntensity, so the
    // dusk dome warms/darkens and the night dome goes genuinely dark in lockstep
    // with the terrain lighting that shares the same elevation signal.
    m_skybox_shader->setFloat("u_skyDayFactor", ctx.sky_day_factor);
    m_skybox_shader->setFloat("u_nightSkyGain",
                              NightSkyRadianceGain(SkyTwilightGlow(toward_sun.y)));
    m_skybox_shader->setFloat("u_moonSkyLight",
                              MoonAdaptation(ctx.moon_illumination, -ctx.moon_direction.y));
    m_skybox_shader->setFloat("u_time", ctx.time_seconds);
    //  bind the Hillaire scattering LUTs. The sky-view LUT supplies the
    // dome COLOR and the transmittance LUT colors the sun disc; both are shared
    // with the lighting pass + aerial-perspective term for a coherent palette.
    const bool sky_lut_ready = ctx.sky_lut_ready;
    if (sky_lut_ready) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, ctx.sky_view_lut.id);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, ctx.transmittance_lut.id);
        m_skybox_shader->setInt("u_skyViewLut", 0);
        m_skybox_shader->setInt("u_transmittanceLut", 1);
    }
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

        const auto weather =
            ResolveWeatherOverlayState(*ctx.weather_state, ctx.weather_type, ctx.weather_intensity);
        const float storm_floor = glm::clamp(ResolveWeatherOvercast(weather), 0.0f, 1.0f);
        m_skybox_shader->setFloat("u_stormSkyFloor", storm_floor);
    }
    glBindVertexArray(m_skybox_vao);
    Luminumbra::Rendering::AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLES}, 0, 36);
    (*ctx.skybox_draw_counter)++;
    glBindVertexArray(0);
    if (sky_lut_ready) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    if (cull_was_enabled) {
        glEnable(GL_CULL_FACE);
    }
    glDepthFunc(GL_GREATER);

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
    if (!ctx.lit_scene.id || !ctx.opaque_scene.id || !ctx.screen_quad_vao) {
        return;
    }

    // Snapshot the post-skybox scene into the opaque color texture (already
    // consumed by the water pass this frame, so it is free to reuse) so the
    // overlay can read the full scene while writing back into the lighting
    // FBO color attachment.
    //
    // this snapshot copy used to be done here via
    // pipeline.m_lighting_pass->copy_lighting_color_to_opaque_texture(pipeline).
    // A pass can no longer reach RenderPipeline, so the copy is RELOCATED to the
    // RenderPipeline call site, performed under the SAME guard (weather active +
    // valid overlay shader + complete lighting FBO + screen quad) immediately
    // before this overlay runs (identical sequence point). ctx.opaque_scene
    // therefore already holds the post-water snapshot when we read it below.
    glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
    glDisable(GL_DEPTH_TEST);

    Shader* draw_shader = m_weather_shader.get();
    WeatherProgramRestore diagnostic_program;
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        GLint color_texture = 0;
        GLint attachment_type = 0;
        glGetNamedFramebufferAttachmentParameteriv(ctx.lit_scene.id,
                                                   GL_COLOR_ATTACHMENT0,
                                                   GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                                   &attachment_type);
        if (attachment_type == GL_TEXTURE) {
            glGetNamedFramebufferAttachmentParameteriv(ctx.lit_scene.id,
                                                       GL_COLOR_ATTACHMENT0,
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                       &color_texture);
        }
        diagnostic_attachment.emplace(ctx.lit_scene.id,
                                      static_cast<GLuint>(color_texture),
                                      DiagnosticExtent{ctx.internal_w(), ctx.internal_h()});
        diagnostic_program.shader = m_weather_shader.get();
        draw_shader = capture->variant(draw_shader, false);
    }

    draw_shader->use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.opaque_scene.id);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, ctx.gbuffer_depth.id);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, ctx.gbuffer_position.id);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, ctx.gbuffer_normal.id);
    draw_shader->setInt("u_sceneColor", 0);
    draw_shader->setInt("u_sceneDepth", 1);
    draw_shader->setInt("gPosition", 2);
    draw_shader->setInt("gNormal", 3);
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
    // WeatherType+intensity) is the FALLBACK for non-driven callers. The wetness
    // material response (u_wetness) is: it shifts roughness/albedo by
    // local precip and never feeds back into the sim or world_hash.
    const auto weather =
        ResolveWeatherOverlayState(*ctx.weather_state, ctx.weather_type, ctx.weather_intensity);
    draw_shader->setFloat("u_rainIntensity", weather.rain_intensity);
    draw_shader->setFloat("u_snowIntensity", weather.snow_intensity);
    draw_shader->setFloat("u_fogDensity", weather.fog_density);
    draw_shader->setFloat("u_stormIntensity", ResolveWeatherOvercast(weather));
    draw_shader->setFloat("u_wetness", weather.wetness);
    draw_shader->setVec3("u_windDirection", weather.wind_direction);
    draw_shader->setFloat("u_windStrength", weather.wind_strength);

    glBindVertexArray(ctx.screen_quad_vao);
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
    Luminumbra::Rendering::AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_DEPTH_TEST);
}

} // namespace Luminumbra::Rendering
