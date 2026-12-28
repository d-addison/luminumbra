#include "LightingPass.h"
#include "../FarWorldReplay.h"
#include "../FarWorldTerrainCoverage.h"
#include "../IndexedUniformNames.h"
#include "../PerfLeverEnvironment.h"
#include "../RenderingDefaults.h"
#include "DebugViewPass.h"
#include "PassGlHelpers.h"
#include "WaterPass.h"
#include "app/FrameAttribution.h"
#include "core/Profiler.h"
#include "core/StrictNumeric.h"
#include "rendering/PerfLeverProbe.h"
#include "rendering/rhi/Compute.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/EmbeddedShaders.h"
#include "rendering/rhi/GraphicsDevice.h"
#include "rendering/rhi/gl/Resources.h"

#include "../EnvironmentBrdfLut.gen.h"
#include "../PassShaderLayouts.h"
#include "../RenderContext.h"
#include "../RenderResourceRegistry.h"
#include "../ShadowMap.h"
#include "../SurfaceWeatherFrame.h"
#include "core/Log.h"
#include "luminumbra_common/core/Environment.h"
#include "rendering/Camera.h"
#include "rendering/ClusteredLights.h"
#include "rendering/Shader.h"
#include "rendering/ShaderSource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <stdexcept>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

// One SSBO keeps the immutable input prefix and the disjoint compute output
// together through deferred shading. The slot is rebound by every dispatch.
struct LightingPass::FarSunResources {
    using Tiles = FarWorldTerrainCoverage::SunTiles;
    static constexpr u32 kColumns = 320 * 256;
    static constexpr auto kBytes = sizeof(Tiles) + kColumns * sizeof(float);
    static_assert(offsetof(Tiles, heights) == 320 * 16);
    static_assert(sizeof(Tiles) == 320 * 16 + kColumns * sizeof(u32));
    std::unique_ptr<Tiles> tiles;
    Rhi::Program program;
    Rhi::StorageBuffer field;
    glm::vec3 travel{0.0f};
    bool uploaded = false;
    bool ready = false;

    static constexpr const char* kSource = R"glsl(#version 450 core
layout(local_size_x = 64) in;
layout(std430, binding = 6) buffer FarSun {
    vec4 farOrigins[320];
    uint farHeights[81920];
    float farVisibility[81920];
};
uniform vec3 u_toSun;
uniform int u_refresh;
uniform int u_steps;

// Trace in the receiver's own tier. Missing and folded columns cannot cast.
// Compare the lowest possible blocker to the highest receiver to avoid slope acne.
float terrainVisibility(uint slot, uint cell) {
    vec4 source = farOrigins[slot];
    if (source.w == 0.0) return 1.0;
    uint bounds = farHeights[slot * 256u + cell];
    if ((bounds & 65535u) > (bounds >> 16)) return 1.0;
    float stepSize = source.w / 16.0;
    float dy = source.w / 8192.0;
    vec2 center = source.xz + (vec2(cell % 16u, cell / 16u) + 0.5) * stepSize;
    float height = source.y + float(bounds >> 16) * dy;
    vec3 stepRay = u_toSun * (stepSize / max(length(u_toSun.xz), 0.0001));
    uint base = (slot / 64u) * 64u;
    float horizon = 0.0;
    for (int i = 1; i <= u_steps; ++i) {
        vec2 p = center + float(i) * stepRay.xz;
        ivec2 key = ivec2(floor(p / source.w));
        uint other = base + uint(key.x & 7) + 8u * uint(key.y & 7);
        vec4 tile = farOrigins[other];
        if (tile.w != source.w || any(notEqual(tile.xz, vec2(key) * source.w))) continue;
        ivec2 xy = ivec2(floor((p - tile.xz) / stepSize));
        if (any(lessThan(xy, ivec2(0))) || any(greaterThanEqual(xy, ivec2(16)))) continue;
        uint rangeY = farHeights[int(other) * 256 + xy.y * 16 + xy.x];
        if ((rangeY & 65535u) > (rangeY >> 16)) continue;
        float blocker = tile.y + float(rangeY & 65535u) * dy;
        horizon = max(horizon, (blocker - height - float(i) * stepRay.y) / stepSize);
    }
    return 1.0 - 0.8 * smoothstep(0.02, 0.25, horizon);
}

void main() {
    if (u_refresh == 0) return;
    uint id = gl_GlobalInvocationID.x;
    farVisibility[id] = terrainVisibility(id / 256u, id % 256u);
}
)glsl";

    bool init(Rhi::Program compiled) {
        program = std::move(compiled);
        if (!program)
            return false;
        program.label("shader.far_terrain_sun");
        using Rhi::ValueType;
        return Rhi::prepare_compute(program.handle(),
                                    {.name = "far_terrain_sun",
                                     .buffers = {{6, Rhi::Access::ReadWrite, kBytes}},
                                     .constants = {{"u_toSun", ValueType::Float3},
                                                   {"u_refresh", ValueType::Int},
                                                   {"u_steps", ValueType::Int}}});
    }
};

struct LightingPass::CloudResources {
    Rhi::Program program;
    Rhi::StorageImage field;
    Vec2 origin{0.0f};
    float coverage = -1.0f;
};

Rhi::CloudShadowField
LightingPass::prepare_cloud_shadows(const CloudRenderState& cloud, Vec3 eye, bool replay) {
    if (!m_clouds || !cloud.enabled || !cloud.shadow_enabled || cloud.shadow_strength <= 0.0f ||
        cloud.coverage_amount <= 0.0f)
        return {};
    auto& cache = *m_clouds;
    constexpr u32 side = 512;
    constexpr float pitch = 70.0f;
    constexpr float span = side * pitch;
    constexpr float step = 8.0f * pitch;
    const Vec3 sun = -cloud.sun_travel_dir;
    Vec2 center = Vec2(eye.x, eye.z) + cloud.scroll_offset;
    if (sun.y >= 0.05f)
        center += Vec2(sun.x, sun.z) * ((cloud.plane_height - eye.y) / sun.y);
    // Snap in cloud coordinates so overlapping cells survive a recenter unchanged.
    const Vec2 origin = glm::floor(center / step) * step - Vec2(span * 0.5f);
    const float coverage = std::clamp(cloud.coverage_amount + cloud.biome_variation, 0.0f, 1.0f);
    if (cache.coverage != coverage || cache.origin != origin) {
        if (replay)
            return {};
        if (!cache.field.handle() && !cache.field.allocate({.format = Rhi::ImageFormat::R32Float,
                                                            .width = side,
                                                            .height = side,
                                                            .linear = true},
                                                           "lighting.cloud_shadow"))
            return {};
        const Rhi::StorageView images[]{{cache.field.handle(), 0, Rhi::NextUse::Sample}};
        const Rhi::ComputeValue constants[]{origin, coverage};
        if (!Rhi::current_device().graphics().dispatch(
                {.program = cache.program.handle(),
                 .x = side / 16,
                 .y = side / 16,
                 .images = images,
                 .constants = constants,
                 .exit = Rhi::ComputeExit::UnbindImagesAndSamples})) {
            cache.coverage = -1.0f;
            return {};
        }
        cache.origin = origin;
        cache.coverage = coverage;
    }
    return {cache.field.handle(), Vec3(origin - cloud.scroll_offset, 1.0f / span)};
}

bool LightingPass::prepare_far_sun(const FarWorldTerrainCoverage& terrain, glm::vec3 sun_travel) {
    m_far_sun_stats = {};
    if (!(sun_travel.y < 0) || !std::isfinite(glm::dot(sun_travel, sun_travel)))
        return false;
    if (!m_far_sun)
        return false;
    auto& sun = *m_far_sun;
    if (!sun.tiles)
        sun.tiles = std::make_unique<FarSunResources::Tiles>();
    auto& tiles = *sun.tiles;
    if (terrain.UpdateSunTiles(tiles)) {
        sun.uploaded = false;
        sun.ready = false;
    }
    if (!sun.uploaded) {
        if (std::none_of(tiles.origins.begin(),
                         tiles.origins.end(),
                         [](const auto& origin) { return origin[3] > 0; }) ||
            (!sun.field.handle() &&
             !sun.field.allocate(FarSunResources::kBytes, "lighting.far_terrain_sun")) ||
            !sun.field.update(0, sizeof(tiles), &tiles))
            return false;
        sun.uploaded = true;
        m_far_sun_stats.uploaded_bytes = static_cast<u32>(sizeof(tiles));
    }
    // An unchanged capture needs only a binding refresh. Neither the frame number
    // nor the order of tile arrivals participates in the result.
    constexpr int steps = 16;
    const bool refresh = !sun.ready || sun.travel != sun_travel;
    const Rhi::ComputeValue constants[]{-sun_travel, refresh ? 1 : 0, steps};
    const Rhi::BufferView buffers[]{
        {sun.field.handle(), Rhi::NextUse::Storage | Rhi::NextUse::CopySource}};
    sun.ready = Rhi::current_device().graphics().dispatch(
        {.program = sun.program.handle(),
         .x = refresh ? FarSunResources::kColumns / 64 : 1u,
         .buffers = buffers,
         .constants = constants,
         .exit = Rhi::ComputeExit::KeepBindings});
    if (!sun.ready)
        return false;
    sun.travel = sun_travel;
    m_far_sun_stats.dispatches = 1;
    m_far_sun_stats.columns = refresh ? FarSunResources::kColumns : 0;
    m_far_sun_stats.max_probes = m_far_sun_stats.columns * steps;
    return true;
}

struct LightingPass::UniformNames {
    struct Lighting {
        IndexedUniformNames<kLegacyUniformLightLimit, 4> points;
        IndexedUniformNames<ShadowMap::CASCADE_COUNT> cascades;
        IndexedUniformNames<6> local_shadow;
    };
    Lighting normal;
    Lighting contribution;
    IndexedUniformNames<kMaxLiveStrikeFlashes, 3> flashes;
    IndexedUniformNames<kMaxBoltSegmentPoints, 2> bolts;
};

LightingPass::LightingPass()
    : m_uniform_names(std::make_unique<UniformNames>()) {}
LightingPass::~LightingPass() {
    reset_contributions();
}

void LightingPass::reset_contributions() {
    auto& control = DebugViewPass::controls();
    if (control.contribution_texture == m_contribution_texture) {
        control.contribution_texture = 0;
        control.contribution_image = {};
        control.contribution_view = DebugViewPass::None;
        control.contribution_size = {};
    }
    if (m_contribution)
        Rhi::destroy_attachment(*m_registry, m_contribution);
    m_contribution_texture = 0;
    m_contribution_width = 0;
    m_contribution_height = 0;
}

bool LightingPass::prepare_contributions(const RenderContext& ctx) {
    if (!DebugViewPass::contribution_extent(ctx.internal_w(), ctx.internal_h())) {
        return false;
    }
    if (m_contribution_source_program != m_lighting_shader->handle()) {
        // The normal shader participates in reload-all; rebuild the opt-in sibling lazily.
        m_contribution_shader.reset();
        m_contribution_source_program = m_lighting_shader->handle();
    }
    if (!m_contribution_shader) {
        m_uniform_names->contribution = {};
        m_contribution_shader =
            std::make_unique<Shader>(m_lighting_shader->VertexPath().c_str(),
                                     m_lighting_shader->FragmentPath().c_str(),
                                     std::vector<std::string>{},
                                     std::vector<std::string>{"LUMIN_DIAG_CONTRIBUTIONS 1"});
        if (m_contribution_shader->IsValid() &&
            !m_contribution_shader->ValidateLayout(*FindPassExpectedLayout("lighting"))) {
            m_contribution_shader.reset();
            return false;
        }
    }
    if (!m_contribution_shader->IsValid()) {
        return false;
    }
    if (m_contribution_width == ctx.internal_w() && m_contribution_height == ctx.internal_h()) {
        return static_cast<bool>(m_contribution);
    }
    reset_contributions();
    m_contribution = Rhi::create_attachment(*m_registry, {ctx.internal_w(), ctx.internal_h()});
    m_contribution_texture = Rhi::Gl::Resources::name(*m_registry, m_contribution);
    if (!m_contribution)
        return false;
    m_contribution_width = ctx.internal_w();
    m_contribution_height = ctx.internal_h();
    return true;
}

void LightingPass::init_shader(const std::filesystem::path& root_path) {
    m_contribution_shader.reset();
    m_contribution_source_program = {};
    reset_contributions();
    m_clouds.reset();
    m_far_sun.reset();
    m_root_path = root_path; // retained for the lazy lightning overlay ()
    m_uniform_names->normal = {};
    m_lighting_shader =
        std::make_unique<Shader>((root_path / "res/shaders/lighting_pass.vert").string().c_str(),
                                 (root_path / "res/shaders/lighting_pass.frag").string().c_str());

    // Validate at link time and arm rollback on reload.
    if (m_lighting_shader && m_lighting_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("lighting");
            layout && !m_lighting_shader->ValidateLayout(*layout)) {
            m_lighting_shader.reset();
            return;
        }
        // Compile with the other lighting programs at startup. Allocate the
        // field only for the first daylight draw with submitted ladder terrain.
        const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
        auto sun = std::make_unique<FarSunResources>();
        auto compiled = CreateCachedComputeProgram(FarSunResources::kSource);
        if (sun->init(std::move(compiled.program)))
            m_far_sun = std::move(sun);
        else
            LUMINUMBRA_CORE_ERROR("Far terrain sun initialization failed: {}", compiled.log);

        std::string source;
        std::string diagnostic;
        const auto path = root_path / "res/shaders/cloud_shadow.comp";
        if (LoadShaderSource(path.string().c_str(), source, diagnostic)) {
            auto result = CreateCachedComputeProgram(source);
            diagnostic = result.log;
            if (result.program &&
                Rhi::prepare_compute(result.program.handle(),
                                     {.name = "cloud_shadow",
                                      .images = {{Rhi::ImageFormat::R32Float, Rhi::Access::Write}},
                                      .constants = {{"u_origin", Rhi::ValueType::Float2},
                                                    {"u_coverage", Rhi::ValueType::Float}}})) {
                m_clouds = std::make_unique<CloudResources>();
                m_clouds->program = std::move(result.program);
                m_clouds->program.label("shader.cloud_shadow");
            }
        }
        if (!m_clouds)
            LUMINUMBRA_CORE_ERROR("Cloud shadow initialization failed: {}", diagnostic);
    }
}

void LightingPass::init_environment_brdf(RenderResourceRegistry& registry) {
    const auto table = Rhi::create_color(registry,
                                         "environment_brdf",
                                         {kEnvironmentBrdfLutSize, kEnvironmentBrdfLutSize},
                                         Rhi::ColorFormat::RG16,
                                         Rhi::Sampling::LinearClamp,
                                         "lighting.environment_brdf",
                                         Rhi::ColorUse::Sampled);
    if (!table || !Rhi::upload_half_color(registry, "environment_brdf", table, kEnvironmentBrdfLut))
        throw std::runtime_error("Unable to allocate the environment BRDF texture");
    m_brdf = table;
    m_environment_brdf = Rhi::Gl::Resources::name(registry, table);
}

void LightingPass::destroy_environment_brdf(RenderResourceRegistry& registry) {
    registry.destroy_owned("environment_brdf");
    m_brdf = {};
    m_environment_brdf = 0;
}

void LightingPass::init_lighting_fbo(RenderResourceRegistry& registry, u32 width, u32 height) {
    m_registry = &registry;
    const Rhi::Extent extent{width, height};
    Rhi::create_color(registry,
                      "lighting_color",
                      extent,
                      Rhi::ColorFormat::RGBA16,
                      Rhi::Sampling::Linear,
                      "lighting.color");
    Rhi::create_color(registry,
                      "lighting_opaque_color",
                      extent,
                      Rhi::ColorFormat::RGBA16,
                      Rhi::Sampling::LinearClamp,
                      "lighting.opaque_color_copy",
                      Rhi::ColorUse::Sampled);
    Rhi::create_depth(registry, "lighting_depth", extent, "lighting.depth");
    Rhi::create_color_target(
        registry, "lighting_fbo", "lighting_color", "lighting.fbo", "lighting_depth");
    m_lighting_fbo = {registry.lit_scene(), &registry};
    if (!m_lighting_fbo.scene.target) {
        LUMINUMBRA_CORE_ERROR("Lighting FBO not complete!");
    }
}

void LightingPass::destroy_lighting_fbo(RenderResourceRegistry& registry) {
    reset_contributions();
    // Ownership contract: the registry deletes the owned lighting GL objects.
    registry.destroy_owned("lighting_fbo");
    registry.destroy_owned("lighting_color");
    registry.destroy_owned("lighting_opaque_color");
    registry.destroy_owned("lighting_depth");
    m_lighting_fbo = {};
    // Release the lazy, framebuffer-sized lightning snapshot.
    if (m_lightning_scene_copy) {
        registry.destroy_owned("lightning_scene_copy");
        m_lightning_scene_copy = {};
        m_lightning_copy_w = 0;
        m_lightning_copy_h = 0;
    }
    m_registry = nullptr;
}

void LightingPass::reset_shader() {
    m_clouds.reset();
    m_far_sun.reset();
    m_far_sun_stats = {};
    m_contribution_shader.reset();
    m_contribution_source_program = {};
    reset_contributions();
    m_lighting_shader.reset();
    // The overlay is in the shader roster, so shutdown must drop it for the roster to
    // be empty afterwards. The next prewarm or strike builds it again.
    m_lightning_overlay_shader.reset();
    m_lightning_overlay_rejection.clear();
}

void LightingPass::copy_lighting_color_to_opaque_texture(const RenderContext& ctx) {
    if (!m_registry)
        return;
    const auto scene = Rhi::draw_inputs(ctx, *m_registry).shared.scene;
    if (!Rhi::current_device().graphics().copy_color(
            *m_registry, scene.target, scene.opaque, {ctx.internal_w(), ctx.internal_h()}))
        return;
    if (auto* probe = PerfLeverProbe::current;
        probe && probe->active == PerfLeverProbe::Pass::OpaqueSnapshot)
        ++probe->opaque_copies;
}

LightingPass::CallerState LightingPass::CallerState::QueryExternal() {
    return {.depth_test_enabled = Rhi::depth_test_enabled()};
}

void LightingPass::execute_external(const RenderContext& ctx, bool skybox_follows) {
    LUMIN_PROFILE_ZONE_N("GL LightingPass.execute_external");
    PassGl::ScopedDebugMarker group("lighting");
    return execute(ctx, CallerState::QueryExternal(), skybox_follows);
}

void LightingPass::execute(const RenderContext& ctx,
                           const CallerState& caller,
                           bool skybox_follows) {
    LUMIN_PROFILE_ZONE_N("GL LightingPass.execute");
    m_depth_copied_from_gbuffer = false;
    m_far_sun_stats = {};
    if (!m_lighting_shader || !m_lighting_shader->IsValid())
        return;
    if (!ctx.render_view && !ctx.camera)
        throw std::invalid_argument("Lighting requires a validated view or production camera");
    if (!m_registry)
        return;
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const auto& [scene, depth, quad] = inputs.shared;
    if (!m_registry->valid(scene.target) || !m_registry->valid(quad))
        return;
    if (ctx.static_studio && (!ctx.render_view || !inputs.authored))
        throw std::invalid_argument(
            "Static studio requires its exact view and material attachment");
    const glm::mat4 view = ctx.render_view ? glm::make_mat4(ctx.render_view->view().data())
                                           : ctx.camera->GetViewMatrix();
    const glm::mat4 projection =
        ctx.render_view ? glm::make_mat4(ctx.render_view->projection().data())
                        : ctx.camera->GetProjectionMatrix(static_cast<int>(ctx.screen_width),
                                                          static_cast<int>(ctx.screen_height));
    const glm::vec3 eye =
        ctx.render_view ? glm::make_vec3(ctx.render_view->eye().data()) : ctx.camera->Position;
    const float far_plane = ctx.render_view
                                ? static_cast<float>(ctx.render_view->description().far_plane)
                                : ctx.camera->GetFarPlane();
    auto& diagnostics = DebugViewPass::controls();
    diagnostics.contribution_texture = 0;
    diagnostics.contribution_image = {};
    diagnostics.contribution_view = DebugViewPass::None;
    const bool requested = diagnostics.enabled &&
                           DebugViewPass::supported_contribution(diagnostics.view) &&
                           !ctx.frozen_replay;
    const bool prepared = requested && prepare_contributions(ctx);
    // The ladder reconstructs from the original float depth, including
    // arbitrarily small positive samples. Test only against the separate
    // D32F blit the deferred state makes. Zero is both the clear value and the
    // shader's sky result.
    const bool can_test_depth =
        !ctx.far_world_ladder ||
        (ctx.fullscreen.sampled_depth && PerformanceLevers().Enabled(PerfLever::LadderSkySkip));
    const bool skip_sky =
        skybox_follows && can_test_depth && !ctx.static_studio && !requested && inputs.depth_source;
    const bool local_shadow = ctx.local_shadow && ctx.local_shadow_matrices &&
                              ctx.local_shadow_light >= 0 && !ctx.static_studio;
    using enum Rhi::ViewDimension;
    // Preview hosts omit scene-only maps. Even optional maps must resolve
    // their captured generation whenever a nonempty handle is submitted.
    const Rhi::SampledTexture textures[] = {
        {"gPosition", inputs.position, Image2D, true, 0},
        {"gNormalMaterial", inputs.normal, Image2D, true, 1},
        {"gAlbedoRoughness", inputs.albedo, Image2D, true, 2},
        {"gMetallicAO", inputs.material, Image2D, true, 3},
        {"u_ssao", inputs.occlusion, Image2D, true, 6},
        {"u_materialLUT", inputs.material_lut, Image2D, true, 8},
        {"u_aetherField", inputs.field, Image2D, !ctx.aether_active, 10},
        {"u_environmentBrdf", m_brdf, Image2D, !m_brdf, 12},
        {"u_sceneDepth", depth, Image2D, true, 4},
        {"u_authoredSurface", inputs.authored, Image2D, !ctx.static_studio, 13},
        {"u_shadowCascades", inputs.shadows, Array2D, true, 5},
        {"u_shadowTintCascades", inputs.tint, Array2D, true, 11},
        {"u_cloudField", ctx.cloud_field.texture, Image2D, true, 15},
        {"u_localShadow",
         local_shadow ? ctx.local_shadow : Rhi::TextureHandle{},
         Array2D,
         true,
         14}};
    const Rhi::Deferred state{caller.depth_test_enabled,
                              skip_sky ? inputs.depth_source : Rhi::TargetHandle{},
                              prepared ? m_contribution : Rhi::TextureHandle{},
                              prepared ? m_contribution_shader->handle() : Rhi::ProgramHandle{},
                              inputs.terrain};
    const bool far_sun = caller.terrain && ctx.far_world_ladder && !ctx.frozen_replay &&
                         !ctx.static_studio && prepare_far_sun(*caller.terrain, caller.sun_travel);
    bool contribution = false;
    const auto write = [&](Rhi::ProgramHandle selected) {
        contribution = selected == state.second_output_program;
        auto* lighting_shader =
            contribution ? m_contribution_shader.get() : m_lighting_shader.get();
        auto& uniform_names =
            contribution ? m_uniform_names->contribution : m_uniform_names->normal;
        const auto generation = lighting_shader->ProgramGeneration();
        if (contribution)
            lighting_shader->setInt("u_contributionMode", diagnostics.view);
        lighting_shader->setInt("u_farSunEnabled", far_sun ? 1 : 0);
        lighting_shader->setInt("u_farWorldLadder", ctx.far_world_ladder ? 1 : 0);
        lighting_shader->setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection);
        lighting_shader->setInt("u_staticStudio", ctx.static_studio ? 1 : 0);
        lighting_shader->setInt("u_studioReflections", ctx.studio_reflections ? 1 : 0);
        lighting_shader->setVec3("u_studioBackground", ctx.studio_background);
        lighting_shader->setInt("u_authoredEnabled", inputs.authored ? 1 : 0);
        // An authored mask may at most double at full field strength. The
        // legacy material grade remains independent of this per-part limit.
        lighting_shader->setFloat("u_authoredModulation",
                                  inputs.authored && ctx.aether_active
                                      ? glm::clamp(ctx.aether_material_modulation, 0.f, 1.f)
                                      : 0.f);
        lighting_shader->setInt("u_shadowTintEnabled", inputs.tint ? 1 : 0);
        if (ctx.aether_active && ctx.aether_extent > 0) {
            const float world_span = static_cast<float>(ctx.aether_extent) * ctx.aether_cell_size;
            lighting_shader->setFloat("u_aetherActive", 1.0f);
            lighting_shader->setVec2("u_aetherFieldWorldOrigin", ctx.aether_world_origin);
            lighting_shader->setFloat("u_aetherFieldInvWorldSpan",
                                      world_span > 0.0f ? (1.0f / world_span) : 0.0f);
        } else {
            lighting_shader->setFloat("u_aetherActive", 0.0f);
        }
        // the glow grade from the context — the defaults
        // equal the GLSL initializers, so untouched contexts stay pixel-identical.
        lighting_shader->setVec3("u_aetherGlowColor", ctx.aether_glow_color);
        lighting_shader->setFloat("u_aetherGlowIntensity", ctx.aether_glow_intensity);
        //  ( -6): emissive modulation — 0.0 default is a
        // multiply by exactly 1.0, so untouched contexts stay pixel-identical.
        lighting_shader->setFloat("u_aetherMaterialModulation", ctx.aether_material_modulation);
        //  (-8): polarity tint gate — 0.0 keeps the glow color
        // untouched (the single-channel/no-upload default).
        lighting_shader->setFloat("u_aetherPolarityActive",
                                  ctx.aether_polarity_active ? 1.0f : 0.0f);
        // the render-only snow cover (0 default = byte-identical).
        lighting_shader->setFloat("u_snowCover", ctx.snow_cover);
        if (ctx.snow_cover > .001f)
            UploadLocalPrecipitation(*lighting_shader, ctx.surface_weather);
        lighting_shader->setMat4("u_inverseView", glm::inverse(view));
        lighting_shader->setFloat("u_emissiveLutScale", ctx.emissive_lut_scale);
        lighting_shader->setVec3("u_skyAmbientColor", ctx.sky_ambient_color);
        const glm::vec3 water_light =
            WaterPass::incident_light(ctx.sun.color, ctx.sun.direction, ctx.sky_ambient_color);
        lighting_shader->setVec3("u_waterLight", water_light);
        lighting_shader->setVec3("u_waterSky",
                                 WaterPass::approximate_sky_reflection_color(
                                     ctx.sun.intensity, water_light, ctx.sky_ambient_color));
        lighting_shader->setVec3("u_viewPos", eye);
        lighting_shader->setInt("u_orthographic",
                                ctx.render_view && ctx.render_view->orthographic());
        lighting_shader->setVec3("u_sun.direction", ctx.sun.direction);
        lighting_shader->setVec3("u_sun.color", ctx.sun.color);
        // moon-shadows: the moon's TOWARD-LIGHT direction (anti-sun, overhead at
        // midnight; same convention the shader uses for u_sun.direction). The shader
        // lights + keys the cast-shadow lookup off this so moonlit terrain has real
        // directional form and shadows from the now-moon shadow cascade.
        lighting_shader->setVec3("u_moonDir", ctx.moon_light_dir);
        lighting_shader->setInt("u_nightDetail", ctx.volumetric_quality > 0 ? 1 : 0);
        lighting_shader->setFloat("u_moonIllum", ctx.moon_illumination); // rendering: lunar phase
        lighting_shader->setVec3("u_moonRadiance",
                                 ctx.moon_radiance); // rendering : dedicated moon radiance channel
        constexpr float kMoonWrapFloor = 0.09f;
        if (ctx.static_studio) {
            lighting_shader->setFloat("u_moonWrapFloor", kMoonWrapFloor);
        } else {
            // Parse the optional photo-grade override once per process.
            static const float s_moon_wrap_floor = [] {
                if (const auto value = Core::ReadEnvironment("LUMIN_MOON_WRAP_FLOOR")) {
                    float wrap_floor = kMoonWrapFloor;
                    if (Core::ParseNumber(*value, wrap_floor))
                        return wrap_floor;
                    // The static initializer bounds this diagnostic to once per process.
                    LUMINUMBRA_CORE_WARN("Invalid LUMIN_MOON_WRAP_FLOOR; using 0.09");
                }
                return kMoonWrapFloor;
            }();
            lighting_shader->setFloat("u_moonWrapFloor", s_moon_wrap_floor);
        }
        const size_t point_light_count = ctx.point_lights ? ctx.point_lights->size() : 0;
        if (point_light_count > kLegacyUniformLightLimit)
            throw std::invalid_argument("Lighting point-light count exceeds shader capacity");
        lighting_shader->setInt("u_pointLightCount", static_cast<int>(point_light_count));
        const auto strike_count = std::min(ctx.strike_light_count, point_light_count);
        lighting_shader->setInt("u_strikeLightCount", static_cast<int>(strike_count));
        for (size_t i = 0; i < point_light_count; ++i) {
            const auto& names = uniform_names.points.Get(generation, i, [](std::size_t index) {
                const std::string prefix = "u_pointLights[" + std::to_string(index) + "].";
                return IndexedUniformNames<kLegacyUniformLightLimit, 4>::Names{
                    prefix + "position", prefix + "color", prefix + "radius", prefix + "intensity"};
            });
            lighting_shader->setVec3(names[0], (*ctx.point_lights)[i].position);
            lighting_shader->setVec3(names[1], (*ctx.point_lights)[i].color);
            lighting_shader->setFloat(names[2], (*ctx.point_lights)[i].radius);
            lighting_shader->setFloat(names[3], (*ctx.point_lights)[i].intensity);
        }
        lighting_shader->setInt("u_localShadowLight", local_shadow ? ctx.local_shadow_light : -1);
        for (std::size_t i = 0; local_shadow && i < ctx.local_shadow_matrices->size(); ++i) {
            const auto& names =
                uniform_names.local_shadow.Get(generation, i, [](std::size_t index) {
                    return IndexedUniformNames<6>::Names{"u_localShadowMatrices[" +
                                                         std::to_string(index) + "]"};
                });
            lighting_shader->setMat4(names[0], (*ctx.local_shadow_matrices)[i]);
        }
        // Cave / sky-visibility ambient occlusion (render-only). Default OFF =>
        // u_caveAmbientOcclusion 0.0 => the shader's skyVis term is exactly 1.0 =>
        // pixel-identical to the pre-fix path. Enabled + tuned via the LUMIN_CAVE_AO
        // env knob ("enabled,maxDist,floor,steps,thickness"). The probe needs the
        // same projection the SSAO pass builds, plus the screen size.
        {
            lighting_shader->setMat4("u_projection",
                                     ctx.far_world_ladder ? ctx.gbuffer_projection : projection);
            lighting_shader->setVec2(
                "u_screenSize",
                glm::vec2(ctx.internal_w(),
                          ctx.internal_h())); // cave AO marches the internal G-buffer
            // The studio's neutral light ignores the requested look.
            const auto ambient_look =
                ctx.static_studio ? RuntimeLighting::kUnit : ctx.lighting.ambient;
            lighting_shader->setVec3("u_ambientLook",
                                     {ambient_look[0], ambient_look[1], ambient_look[2]});

            if (ctx.static_studio) {
                lighting_shader->setFloat("u_caveAmbientOcclusion", 0.0f);
            } else {
                static const auto s_caveAO =
                    ResolveCaveAmbientOcclusion(Core::ReadEnvironment("LUMIN_CAVE_AO"));
                lighting_shader->setFloat("u_caveAmbientOcclusion", s_caveAO.enabled);
                lighting_shader->setFloat("u_caveSkyMaxDist", s_caveAO.maxDist);
                lighting_shader->setInt("u_caveSkySteps", s_caveAO.steps);
                lighting_shader->setFloat("u_caveAmbientFloor", s_caveAO.floor);
                lighting_shader->setFloat("u_caveThickness", s_caveAO.thickness);
            }
            // Optional point-light punch (shader Patch 4, not applied); defaults keep
            // legacy behaviour. setFloat on an absent uniform is a harmless no-op.
            lighting_shader->setFloat("u_pointLightFalloff", 0.05f);
            lighting_shader->setFloat("u_pointLightInvSqMix", 0.0f);
        }
        lighting_shader->setFloat("u_farPlane", far_plane);
        // -T12: the shadow-cascade validity/refresh fixup (which MUTATES the
        // shared ShadowMap private state + calls the pipeline-private
        // get_light_space_matrices) is hoisted to make_lighting_context; the resolved
        // splits + matrices arrive via ctx.cascade_splits + ctx.light_space_matrices.
        lighting_shader->setVec4("u_cascadeSplits", ctx.cascade_splits);
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
            if (!ctx.light_space_matrices ||
                ctx.light_space_matrices->size() <= static_cast<size_t>(i)) {
                if (!ctx.static_studio)
                    throw std::invalid_argument("Missing lighting cascade matrices");
                const auto& names = uniform_names.cascades.Get(
                    generation, static_cast<std::size_t>(i), [](std::size_t index) {
                        return IndexedUniformNames<ShadowMap::CASCADE_COUNT>::Names{
                            "u_lightSpaceMatrices[" + std::to_string(index) + "]"};
                    });
                lighting_shader->setMat4(names[0], glm::mat4(1));
                continue;
            }
            const auto& names = uniform_names.cascades.Get(
                generation, static_cast<std::size_t>(i), [](std::size_t index) {
                    return IndexedUniformNames<ShadowMap::CASCADE_COUNT>::Names{
                        "u_lightSpaceMatrices[" + std::to_string(index) + "]"};
                });
            lighting_shader->setMat4(names[0],
                                     (*ctx.light_space_matrices)[static_cast<std::size_t>(i)]);
        }
        glm::vec3 terrainOrigin(floor(eye.x / CHUNK_SIZE_X) * CHUNK_SIZE_X,
                                0.0f,
                                floor(eye.z / CHUNK_SIZE_Z) * CHUNK_SIZE_Z);
        lighting_shader->setVec3("u_terrainOrigin", terrainOrigin);
        // project the wind-advected cloud coverage onto the terrain as a
        // crawling cast shadow (directSun *= 1 - cloudShadow). The uniforms must match
        // the sky-dome's cloudCoverageAt field exactly so a dome cloud and its ground
        // shadow stay registered. u_cloudShadowEnabled==0 is the zero-cost OFF path
        // (the gate captures clouds-on vs clouds-off lighting ms).  .
        {
            const CloudRenderState& cloud = ctx.cloud_state;
            const bool shadow_on =
                cloud.enabled && cloud.shadow_enabled && cloud.shadow_strength > 0.0f;
            lighting_shader->setInt("u_cloudShadowEnabled", shadow_on ? 1 : 0);
            lighting_shader->setVec3("u_cloudFieldMap", ctx.cloud_field.map);
            lighting_shader->setFloat("u_cloudPlaneHeight", cloud.plane_height);
            lighting_shader->setFloat("u_cloudShadowStrength", cloud.shadow_strength);
            lighting_shader->setVec3("u_cloudSunDir", cloud.sun_travel_dir);
        }
    };
    if (!Rhi::current_device().graphics().draw_fullscreen({.program = m_lighting_shader->handle(),
                                                           .resources = *m_registry,
                                                           .target = scene.target,
                                                           .width = ctx.internal_w(),
                                                           .height = ctx.internal_h(),
                                                           .geometry = quad,
                                                           .state = state,
                                                           .binding_exit = Rhi::BindingExit::Keep,
                                                           .textures = textures,
                                                           .write = Rhi::ParameterWriter(write)}))
        return;
    m_depth_copied_from_gbuffer = skip_sky;
    if (ctx.lighting_draws)
        ++(*ctx.lighting_draws);
    if (contribution) {
        diagnostics.contribution_texture = m_contribution_texture;
        diagnostics.contribution_image = m_contribution;
        diagnostics.contribution_size = {m_contribution_width, m_contribution_height};
        diagnostics.contribution_view = diagnostics.view;
    }
}

void LightingPass::build_lightning_overlay_shader() {
    m_uniform_names->flashes.Reset();
    m_uniform_names->bolts.Reset();
    m_lightning_overlay_rejection.clear();
    m_lightning_overlay_shader = std::make_unique<Shader>(
        (m_root_path / "res/shaders/lightning_overlay.vert").string().c_str(),
        (m_root_path / "res/shaders/lightning_overlay.frag").string().c_str());
    // Validate the overlay color and reversed-Z depth samplers. The expectation is
    // registered even when the program failed to build (it then stays in the shader
    // roster as an invalid program), so a Shader::Reload after the source is corrected
    // re-validates against it instead of adopting an unchecked layout.
    if (const ExpectedLayout* layout = FindPassExpectedLayout("lightning_overlay");
        layout && !m_lightning_overlay_shader->ValidateLayout(*layout) &&
        m_lightning_overlay_shader->IsValid()) {
        // Latch the rejection: the program is deleted and the overlay stays off, so
        // active strike frames do not rebuild and reject it again. Only an explicit
        // reload (reload_rejected_lightning_overlay) or reset_shader clears the latch.
        const std::string detail =
            ValidateReflectedLayout(m_lightning_overlay_shader->Reflected(), *layout).diagnostic;
        m_lightning_overlay_rejection =
            detail.empty() ? std::string("layout rejected") : "layout rejected: " + detail;
        m_lightning_overlay_shader.reset();
    }
}

bool LightingPass::reload_rejected_lightning_overlay(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL LightingPass.reload_rejected_lightning_overlay");
    // A layout-rejected program is deleted, so the roster reload cannot restore it. An
    // explicit reload clears the latch and builds once more; an overlay that was never
    // rejected stays as it is (lazy, or already in the roster), and frozen replay never
    // initializes.
    if (ctx.frozen_replay || m_root_path.empty() || m_lightning_overlay_rejection.empty()) {
        return m_lightning_overlay_rejection.empty();
    }
    build_lightning_overlay_shader();
    return m_lightning_overlay_rejection.empty();
}

bool LightingPass::prewarm_lightning_overlay(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL LightingPass.prewarm_lightning_overlay");
    // Same gates as the first strike: frozen replay never initializes, and an existing
    // program (valid or not) is kept and a layout-rejected one stays latched, so a failed
    // build is not retried here. Without a
    // recorded shader root (init_shader not run) the lazy path stays the fallback.
    if (ctx.frozen_replay || m_root_path.empty()) {
        return false;
    }
    if (!m_lightning_overlay_shader && m_lightning_overlay_rejection.empty()) {
        build_lightning_overlay_shader();
    }
    return m_lightning_overlay_shader && m_lightning_overlay_shader->IsValid();
}

void LightingPass::execute_lightning_overlay(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL LightingPass.execute_lightning_overlay");
    const LightningRenderState& lit = *ctx.lightning_state;
    if (!lit.active || lit.pulse_intensity <= 0.0f) {
        return; // zero-cost OFF path (no strike this frame)
    }
    const int w = static_cast<int>(ctx.internal_w()); // overlay scratch at internal res
    const int h = static_cast<int>(ctx.internal_h());
    if (w <= 0 || h <= 0 || !m_registry) {
        return;
    }

    // Lazy fallback: build the overlay program on first strike if prewarm did not.
    if (!m_lightning_overlay_shader) {
        if (!m_lightning_overlay_rejection.empty())
            return; // layout-rejected: latched until an explicit reload
        if (ctx.frozen_replay)
            return;
        build_lightning_overlay_shader();
    }
    if (!m_lightning_overlay_shader || !m_lightning_overlay_shader->IsValid()) {
        return;
    }

    const auto& shared = Rhi::draw_inputs(ctx, *m_registry).shared;
    if (!m_registry->valid(shared.scene.target) || !m_registry->valid(shared.quad) ||
        !m_registry->valid(shared.sampled_depth))
        return;
    if (!m_lightning_scene_copy || m_lightning_copy_w != w || m_lightning_copy_h != h) {
        if (ctx.frozen_replay)
            return;
        m_registry->destroy_owned("lightning_scene_copy");
        m_lightning_scene_copy = Rhi::create_color(*m_registry,
                                                   "lightning_scene_copy",
                                                   {ctx.internal_w(), ctx.internal_h()},
                                                   Rhi::ColorFormat::RGBA16,
                                                   Rhi::Sampling::LinearClamp,
                                                   "lighting.lightning_scene_copy",
                                                   Rhi::ColorUse::Sampled);
        if (!m_lightning_scene_copy)
            return;
        m_lightning_copy_w = w;
        m_lightning_copy_h = h;
    }
    const Rhi::SampledTexture textures[] = {{"u_scene", m_lightning_scene_copy},
                                            {"u_sceneDepth", shared.sampled_depth}};
    const auto generation = m_lightning_overlay_shader->ProgramGeneration();
    const auto write = [&](Rhi::ProgramHandle) {
        m_lightning_overlay_shader->setMat4("u_gbufferInverseProjection",
                                            ctx.gbuffer_inverse_projection);
        // Both selected symmetric perspective projections carry the current frame's
        // jitter in column 2. The lighting context does not populate taau_jitter_ndc.
        m_lightning_overlay_shader->setVec2("u_jitter_ndc", glm::vec2(ctx.gbuffer_projection[2]));
        m_lightning_overlay_shader->setInt("u_active", 1);
        m_lightning_overlay_shader->setFloat("u_pulse", lit.pulse_intensity);
        m_lightning_overlay_shader->setVec3("u_color", lit.pulse_color);
        const std::size_t flash_count = std::min(lit.flashes.count, kMaxLiveStrikeFlashes);
        m_lightning_overlay_shader->setInt("u_flashCount", static_cast<int>(flash_count));
        for (std::size_t i = 0; i < flash_count; ++i) {
            const auto& flash = lit.flashes.entries[i];
            const auto& names = m_uniform_names->flashes.Get(generation, i, [](std::size_t index) {
                const std::string suffix = "[" + std::to_string(index) + "]";
                return IndexedUniformNames<kMaxLiveStrikeFlashes, 3>::Names{
                    "u_flashNdc" + suffix, "u_flashPulse" + suffix, "u_flashOnscreen" + suffix};
            });
            m_lightning_overlay_shader->setVec2(names[0], flash.strike_ndc);
            m_lightning_overlay_shader->setFloat(names[1], flash.pulse);
            m_lightning_overlay_shader->setInt(names[2], flash.onscreen ? 1 : 0);
        }
        m_lightning_overlay_shader->setFloat("u_boltWidth", lit.bolt_width_ndc);
        m_lightning_overlay_shader->setFloat("u_boltGlow", lit.bolt_glow_ndc);
        m_lightning_overlay_shader->setVec2("u_groundNdc", lit.ground_ndc);
        m_lightning_overlay_shader->setFloat("u_groundFlash", lit.ground_flash);
        m_lightning_overlay_shader->setFloat("u_groundInverseDepth", lit.ground_inverse_depth);
        m_lightning_overlay_shader->setFloat(
            "u_aspect", static_cast<float>(w) / std::max(1.0f, static_cast<float>(h)));
        const int point_count = static_cast<int>(
            std::min(lit.bolt_points_ndc.size(), static_cast<std::size_t>(kMaxBoltSegmentPoints)));
        m_lightning_overlay_shader->setInt("u_boltCount", point_count);
        for (int i = 0; i < point_count; ++i) {
            const auto& names = m_uniform_names->bolts.Get(
                generation, static_cast<std::size_t>(i), [](std::size_t index) {
                    const std::string suffix = "[" + std::to_string(index) + "]";
                    return IndexedUniformNames<kMaxBoltSegmentPoints, 2>::Names{
                        "u_bolt" + suffix, "u_boltInverseDepth" + suffix};
                });
            m_lightning_overlay_shader->setVec2(names[0],
                                                lit.bolt_points_ndc[static_cast<std::size_t>(i)]);
            m_lightning_overlay_shader->setFloat(
                names[1], lit.bolt_points_ndc[static_cast<std::size_t>(i)].inverse_depth);
        }
    };
    if (!Rhi::current_device().graphics().draw_fullscreen(
            {.program = m_lightning_overlay_shader->handle(),
             .resources = *m_registry,
             .target = shared.scene.target,
             .width = ctx.internal_w(),
             .height = ctx.internal_h(),
             .geometry = shared.quad,
             .state = Rhi::Overlay{m_lightning_scene_copy},
             .binding_exit = Rhi::BindingExit::Keep,
             .textures = textures,
             .write = Rhi::ParameterWriter(write)}))
        return;
    if (ctx.lighting_draws)
        ++(*ctx.lighting_draws);
}

const char* LightingPass::far_sun_source() {
    return FarSunResources::kSource;
}
Rhi::EmbeddedShader Rhi::far_sun_shader() {
    return {"far_sun", {}, {}, LightingPass::far_sun_source()};
}

} // namespace Luminumbra::Rendering
