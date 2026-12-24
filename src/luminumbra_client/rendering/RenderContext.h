#pragma once
#include "MeshLod.h"
#include "RenderingDefaults.h"
#include "RuntimeLighting.h"

#include "RenderFrameTypes.h" // DirectionalLight/PointLight/WeatherType/Weather/Cloud/Lightning (by value/ptr)
#include "RenderResourceHandles.h"
#include "RenderResourceRegistry.h"
#include "luminumbra/core/Types.h"
#include "rhi/gl/LegacyResources.h"

#include <cstddef>
#include <glm/glm.hpp>
#include <vector>

// Group L `isolation` points at the harness IsolationConfig (fwd-decl only).
namespace Luminumbra::Client::ScenarioHarness {
struct IsolationConfig;
}
namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

// the per-frame render PASS CONTRACT.
//
// A pass receives a RenderContext& (frame/camera/time + screen/target geometry +
// typed resource handles via the registry) instead of `RenderPipeline&`. This is
// the engine-owned seam: passes read what they declare from the context and write
// to handles, with no access to RenderPipeline privates and no `friend`.
//
// Minimal during the FinalBlit pilot and grown additively as each
// pass converts; fields are added, never removed, so a converting pass only ever
// gains context it can read.

namespace Luminumbra::Rendering {

namespace Rhi {
struct GBufferSamples;
}
class Camera;
class RenderView;

struct SurfaceWeatherFrame;
struct RenderContext {
    const SurfaceWeatherFrame* surface_weather = nullptr;
    // Frame / camera / time.
    u64 frame_index = 0;
    u64 world_tick = 0;         // Absolute world clock for client-side prop finishes.
    bool frozen_replay = false; // No queries, readbacks or evidence publication.
    const Camera* camera = nullptr;
    LodView lod_view{};
    bool temporal_resolve = false;
    Rhi::TransparencyMasks transparency{};
    bool lod_crossfade_all = false;
    // Validated neutral view used verbatim by the static geometry/lighting path.
    const RenderView* render_view = nullptr;
    bool static_studio = false;
    bool studio_reflections = false;
    glm::vec3 studio_background{0.02f, 0.025f, 0.03f};
    TextureHandle authored_surface{}; // RGB emission, A authored-material selector

    float season_phase = 0.0f;
    float delta_time = 0.0f;
    glm::mat4 view = glm::mat4(1.0f);
    glm::mat4 projection = glm::mat4(1.0f);

    // Value-only depth contract. The caller supplies C's selected projection;
    // apply current jitter once, without selecting another plane. Every Ladder
    // G-buffer depth writer uses gbuffer_projection; every reader uses its inverse.
    bool far_world_ladder = false;
    glm::mat4 gbuffer_projection{1.0f};
    glm::mat4 gbuffer_inverse_projection{1.0f};
    void set_gbuffer_depth_contract(bool ladder, glm::mat4 selected_projection, glm::vec2 jitter) {
        far_world_ladder = ladder;
        selected_projection[2][0] += jitter.x;
        selected_projection[2][1] += jitter.y;
        gbuffer_projection = selected_projection;
        gbuffer_inverse_projection = glm::inverse(selected_projection);
    }

    // Backbuffer / screen geometry (== OUTPUT extent).
    u32 screen_width = 0;
    u32 screen_height = 0;

    //  render-scale seam: the internal (scaled) render extent the scaled scene
    // passes render at (== screen_* at render_scale 1.0). Passes that render into the
    // scaled G-buffer / lighting intermediates (aerial, god-rays) viewport at internal_*;
    // the taau resolve reads internal (u_texel = 1/internal) but writes output. Falls back
    // to screen_* when a builder leaves it 0 (an output-res pass).
    u32 internal_width = 0;
    u32 internal_height = 0;
    u32 internal_w() const {
        return internal_width != 0 ? internal_width : screen_width;
    }
    u32 internal_h() const {
        return internal_height != 0 ? internal_height : screen_height;
    }

    // Offscreen-target state (  preview path). When active the
    // final image is written to offscreen_fbo at offscreen_w/h instead of the
    // default framebuffer.
    bool offscreen_active = false;
    u32 offscreen_fbo = 0;
    u32 offscreen_w = 0;
    u32 offscreen_h = 0;

    // Typed resource access.
    RenderResourceRegistry* registry = nullptr;

    // Migrated passes use registry storage directly. External inputs are
    // borrowed by the context builder for the same device.
    Rhi::FullscreenInputs fullscreen{};
    Rhi::FullscreenInputs fullscreen_inputs() const;
    Rhi::TextureHandle sky_view{};
    Rhi::TextureHandle transmittance{};

    // Direct GL bindings for the remaining passes. FinalBlit resolves the
    // registry's lighting target to the presentation target.
    FboHandle lit_scene{};

    // ---  field-union (grown additively per converted pass) ---
    // Group A: shared fullscreen-quad VAO (plain GL name, reused by every
    // fullscreen pass: Ssao, Aerial, GodRays, Taau, Skybox-overlay, Lighting, Water).
    u32 screen_quad_vao = 0;
    // Group B: G-buffer attachment bindings.
    TextureHandle gbuffer_position{};
    TextureHandle gbuffer_normal{};
    // SSAO quality selector (0 legacy, 1/2 GTAO, 3 half-res GTAO) <- m_ssao_quality.
    int ssao_quality = 0;

    // Group B (remaining) — G-buffer attachment bindings.
    TextureHandle gbuffer_albedo{};   // <- gbuffer().albedo_texture
    TextureHandle gbuffer_material{}; // <- gbuffer().material_texture
    TextureHandle gbuffer_depth{};    // D32F reversed-Z: near 1, cleared sky 0
    TextureHandle motion_vectors{};   // <- gbuffer().motion_vector_texture
    FboHandle gbuffer_fbo{};          // <- gbuffer().fbo_id

    // Group C (remaining) — lighting/scene targets (lit_scene already present).
    TextureHandle lit_scene_color{};      // <- lighting_fbo().color_texture
    TextureHandle opaque_scene{};         // <- lighting_fbo().opaque_color_texture
    RenderbufferHandle lit_scene_depth{}; // D32F reversed-Z, copied from G-buffer

    // Group D — sky/atmosphere LUTs.
    TextureHandle sky_view_lut{};      // <- m_sky_lut.sky_view_texture()
    TextureHandle transmittance_lut{}; // <- m_sky_lut.transmittance_texture()
    bool sky_lut_ready = false;        // <- m_sky_lut.ready()

    // Group E (remaining) — shadow / SSAO reads.
    TextureHandle shadow_depth_array{}; // conventional depth: near 0, cleared sky 1
    // the tinted-transmission cascade (white = identity).
    TextureHandle shadow_tint_array{}; // <- m_shadow_pass->tint_texture_array()
    TextureHandle ssao_blur{};         // <- m_ssao_pass->ssao().ssaoColorBufferBlur

    Rhi::GBufferSamples gbuffer_samples(RenderResourceRegistry& resources) const;
    // Group F — terrain/material arrays (GBuffer + Lighting).
    TextureHandle material_lut{};      // <- m_materialLUT
    TextureHandle terrain_textures{};  // <- m_terrainTextureArray
    TextureHandle terrain_normals{};   // <- m_terrainNormalArray
    TextureHandle terrain_roughness{}; // <- m_terrainRoughnessArray
    int terrain_roughness_valid = 0;   // <- m_terrainRoughnessValid
    TextureHandle skinned_textures{};  // <- m_skinnedTextureArray
    int skinned_albedo_layer = 0;      // <- m_skinnedAlbedoLayer
    int skinned_normal_layer = 0;      // <- m_skinnedNormalLayer

    // Group G — aether field (Lighting).
    TextureHandle aether_field{}; // <- m_aetherFieldTexture
    bool aether_active = false;   // <- m_aetherFieldActive
    //  ( -8): a dual RG32F upload is live — the glow
    // color mixes toward the polarity poles. false = untouched glow color
    // (pixel-identical), including for every single-channel upload.
    bool aether_polarity_active = false;             // <- m_aetherPolarityActive
    int aether_extent = 0;                           // <- m_aetherFieldExtent
    float aether_cell_size = 0.0f;                   // <- m_aetherFieldCellSize
    glm::vec2 aether_world_origin = glm::vec2(0.0f); // <- m_aetherFieldWorldOrigin
    // the glow grade. Defaults mirror the
    // lighting_pass.frag GLSL initializers EXACTLY, so an untouched context is
    // pixel-identical; a game system (or the  panel) can now grade the glow.
    glm::vec3 aether_glow_color{0.30f, 0.55f, 0.95f};
    float aether_glow_intensity = 2.0f;
    //  ( -6): emissive materials scale by
    // (1 + aether * modulation). 0.0 = multiply by exactly 1.0 = pixel-identical.
    float aether_material_modulation = kDefaultAetherMaterialModulation;
    // render-only snow ground cover [0,1]; 0 = untouched.
    float snow_cover = 0.0f;

    // Group H — light/atmosphere scalars & vectors.
    DirectionalLight sun{};                        // <- m_sun (by value)
    glm::vec3 sky_ambient_color = glm::vec3(0.0f); // <- m_skyAmbientColor
    glm::vec3 moon_light_dir = glm::vec3(0.0f);    // <- m_moonLightDir
    glm::vec3 moon_direction = glm::vec3(0.0f);    // <- m_moonDirection (distinct; keep both)
    float moon_illumination =
        1.0f; // <- m_moonIllumination (rendering: lunar phase / "two night modes")
    glm::vec3 moon_radiance =
        glm::vec3(0.40f, 0.52f, 0.92f); // <- m_moonRadiance (rendering : the moon's
                                        // dedicated cool key colour; default == prior shader const)
    float sky_day_factor = 0.0f;        // <- m_skyDayFactor
    glm::vec3 biome_tint{1.f};
    float underwater_factor = 0.0f;  // <- m_underwater_factor
    float emissive_lut_scale = 0.0f; // <- kEmissiveLutScale
    glm::vec4 cascade_splits =
        glm::vec4(0.0f); // <- shadow_map.cascade_splits[1..4] (resolved at call site)
    const std::vector<glm::mat4>* light_space_matrices =
        nullptr;                                           // <- &shadow_map.light_space_matrices
    const std::vector<PointLight>* point_lights = nullptr; // <- &m_point_lights_this_frame
    std::size_t strike_light_count = 0; // Prefix of point_lights from active strikes.
    CloudRenderState cloud_state{};     // <- m_cloud_state (by value)
    const WeatherRenderState* weather_state = nullptr;     // <- &m_weather_state
    WeatherType weather_type = WeatherType::None;          // <- m_weather_type
    float weather_intensity = 0.0f;                        // <- m_weather_intensity
    const LightningRenderState* lightning_state = nullptr; // <- &m_lightning_state

    // Group I — Aerial atmosphere floats (resolved at call site AFTER LUMIN_ATMOS override).
    float aerial_density = 0.0f;      // <- atmo.aerial_density
    float aerial_max_distance = 0.0f; // <- atmo.aerial_max_distance
    float inscatter_strength = 0.0f;  // <- atmo.inscatter_strength
    float atmosphere_warmth = 0.0f;   // <- atmo.warmth

    // Group J — GodRays sun-screen (computed at call site from m_sun.direction + view/proj).
    float sun_visible = 0.0f;
    float sun_uv_x = 0.0f;
    float sun_uv_y = 0.0f;

    // Group K — frame time (single glfwGetTime snapshot per frame; parity-critical).
    float time_seconds = 0.0f; // <- glfwGetTime() snapshot (mirrors m_wall_clock_time)

    // Group L — GBuffer frame state.
    const glm::vec4* frustum_planes = nullptr;   // <- frustum_planes[6] built in render_frame
    glm::vec2 taau_jitter_ndc = glm::vec2(0.0f); // <- taau_jitter_ndc()
    glm::mat4 prev_view_proj = glm::mat4(0.0f);  // <- prev_view_proj()
    bool prev_view_proj_valid = false;           // true after first frame and outside resets
    float prev_time = 0.0f;                      // <- prev_time()
    bool motion_history_valid = false;           // previous frame view/time valid for motion
    const Client::ScenarioHarness::IsolationConfig* isolation = nullptr; // <- &m_isolation_config

    // Group M — stat out-pointers (passes that mutate stats in-place).
    std::size_t* lighting_draws = nullptr; // <- &m_last_render_pass_stats.lighting_draws
    std::size_t* skybox_draw_counter =
        nullptr; // <- &m_last_render_pass_stats.skybox_draws (size_t)

    // Group N —  rendering: exposure seam slot. Sentinel 0 = "unset" → the
    // post pass falls back to its static LUMIN_GRADE exposure.
    //  populates this with the deterministic time-of-day exposure curve;  with the
    //  metered value; photo-mode manual EV overrides. Render-only — it feeds
    // only u_exposure, never world_hash.
    float exposure = 0.0f;

    // Requested look and lighting values. Neutral by default.
    RuntimeLighting lighting;

    // Group O — froxel volumetric quality (0 = both compute stages are no-ops).
    int volumetric_quality =
        Luminumbra::Rendering::kDefaultVolumetricQuality; // <- m_volumetric_quality

    // Group P — waterfall live-water mirror. The pass reads this one-way world
    // view to extinguish a dammed/drained fall; it never mutates simulation state.
    const Systems::SHIELD_WorldSystem* world_system = nullptr;

    // Destination resolution helpers (screen vs offscreen preview target).
    FboHandle dest_fbo() const {
        return offscreen_active ? adopt_fbo(offscreen_fbo) : default_framebuffer();
    }
    u32 dest_width() const {
        return offscreen_active ? offscreen_w : screen_width;
    }
    u32 dest_height() const {
        return offscreen_active ? offscreen_h : screen_height;
    }
};

} // namespace Luminumbra::Rendering
