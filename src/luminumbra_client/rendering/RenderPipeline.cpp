#include "RenderPipeline.h"
#include "Canopy.h"
#include "CelestialBodyModel.h" //  Tier 1: the celestial-body seam
#include "DiagnosticDrawTable.h"
#include "DiagnosticReadback.h"
#include "ExposureModel.h" //  rendering: SelectRenderExposure (manual EV precedence)
#include "FarLodSystem.h"
#include "FarWorldReplay.h"
#include "FarWorldSessionController.h"
#include "FroxelGrid.h" // froxel volume extent for the transient target plan
#include "GBufferTargets.h"
#include "GraphicsRuntimeConfig.h"
#include "ImpostorBake.h"
#include "InProcessFlip.h" // Deterministic in-process FLIP image comparison.
#include "Mesh.h"
#include "MotionVectors.h"
#include "PassShaderLayouts.h"
#include "PixelIo.h"
#include "RenderContext.h" // per-frame pass contract
#include "RenderGraph.h"   // Declarative frame graph validated against the trace.
#include "RenderSystem.h"
#include "RenderingDefaults.h"
#include "SceneRenderScale.h"
#include "ShadowCascadeSchedule.h"
#include "SubmittedLights.h"
#include "SunLightModel.h" //  rendering: SunIrradiance (transmittance-coupled sun magnitude)
#include "TerrainLayers.h"
#include "TimeOfDayModel.h" // Pure time-of-day policy helpers.
#include "TreeAtlasBake.h"
#include "UploadBudget.h"
#include "WeatherOverlayModel.h"
#include "core/EngineVersion.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "core/StrictNumeric.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_client/app/TraversalSoak.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/LightingComponents.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/DeterministicMath.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/GraphicsPresets.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/persistence/CreatedWorldArtifacts.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "luminumbra_common/world/NearTerrainMeshSnapshot.h"
#include "passes/AerialPass.h"
#include "passes/DebugViewPass.h" // render-only G-buffer debug visualizer (default-OFF)
#include "passes/DecalBoxPass.h"  // instanced oriented-box deferred decals (default-OFF)
#include "passes/FoliagePass.h"
#include "passes/FroxelPass.h"
#include "passes/GBufferPass.h"
#include "passes/GlassOitPass.h"
#include "passes/GodRaysPass.h"
#include "passes/GroundDecalPass.h" // render-only pheromone ground decal (flag-gated)
#include "passes/LightingPass.h"
#include "passes/LuminanceMeterPass.h"
#include "passes/ParticlePass.h"
#include "passes/PassGlHelpers.h"    // Push and pop debug-group markers.
#include "passes/PlantProcgenPass.h" //  render-only procedural plants (flag-gated)
#include "passes/PostPass.h"
#include "passes/ShadowPass.h"
#include "passes/SkyboxPass.h"
#include "passes/SsaoPass.h"
#include "passes/TaauPass.h"
#include "passes/WaterPass.h"
#include "passes/WaterfallPass.h"
#include "rendering/AttributedGl.h"
#include "rendering/Camera.h"
#include "rendering/PerfLeverEnvironment.h"
#include "rendering/Shader.h"
#include "rendering/TreeImpostorPolicy.h"
#include "rendering/rhi/gl/LegacyResources.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi/DrawResources.h"
#include "rhi/FarDraw.h"
#include "rhi/ParityTargets.h"
#include "rhi/Replay.h"
#include <GLFW/glfw3.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <charconv>
#include <chrono> // CPU per-phase submit cost
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <limits>
#include <luminumbra/rendering/StaticScene.h>
#include <nlohmann/json.hpp>
#include <random>
#include <stb_image.h>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

//  the Hillaire scattering-LUT implementation is compiled into this TU
// rather than added as a separate source file (the vendored meshoptimizer
// source is absent from this checkout, so a sources.cmake change that forces a
// fresh CMake configure would fail; folding the impl here keeps the build
// incremental). The.ipp opens its own Luminumbra::Rendering namespace.
#include "SkyAtmosphereLut.ipp"

namespace Luminumbra::Rendering {
using GlResources = Rhi::Gl::Resources;

namespace {

constexpr size_t kMaxFreeChunkRenderSlots = 2048;
constexpr size_t kMaxFreeWaterRenderSlots = 1024;
constexpr int kTerrainFallbackTileSize = 32;

// Dispatch, liveness and allocation must use the same declaration. Both G-buffer layouts
// have the same stage order but only the authored layout has the extra surface attachment.
struct FrameSchedule {
    RenderGraph graph;
    std::vector<std::string> order = graph.schedule();
    RenderGraphPlan initial = graph.plan_frame(order, {});
};

const FrameSchedule& frame_schedule(bool authored) {
    if (authored) {
        static const FrameSchedule with_surface{.graph = BuildLuminumbraFrameGraph(true)};
        return with_surface;
    }
    static const FrameSchedule ordinary{.graph = BuildLuminumbraFrameGraph()};
    return ordinary;
}

void set_default_shadow_cascade_splits(ShadowMap& shadow_map) {
    shadow_map.cascade_splits.resize(ShadowMap::CASCADE_COUNT + 1);
    shadow_map.cascade_splits[0] = 0.1f;
    shadow_map.cascade_splits[1] = 15.0f;
    shadow_map.cascade_splits[2] = 40.0f;
    shadow_map.cascade_splits[3] = 100.0f;
    shadow_map.cascade_splits[4] = 250.0f;
}

bool has_valid_shadow_cascade_splits(const ShadowMap& shadow_map) {
    return shadow_map.cascade_splits.size() >= ShadowMap::CASCADE_COUNT + 1;
}

void delete_chunk_slot(ChunkRenderData& data) {
    if (data.vao_id) {
        glDeleteVertexArrays(1, &data.vao_id);
        data.vao_id = 0;
    }
    if (data.vbo_id) {
        glDeleteBuffers(1, &data.vbo_id);
        data.vbo_id = 0;
    }
    if (data.ebo_id) {
        glDeleteBuffers(1, &data.ebo_id);
        data.ebo_id = 0;
    }
    data = {};
}

void delete_water_slot(WaterRenderData& data, RenderResourceRegistry& registry) {
    registry.forget_buffer_allocation(data.vbo_id);
    registry.forget_buffer_allocation(data.ebo_id);
    if (data.vao_id) {
        glDeleteVertexArrays(1, &data.vao_id);
        data.vao_id = 0;
    }
    if (data.vbo_id) {
        glDeleteBuffers(1, &data.vbo_id);
        data.vbo_id = 0;
    }
    if (data.ebo_id) {
        glDeleteBuffers(1, &data.ebo_id);
        data.ebo_id = 0;
    }
    data = {};
}

using PassGl::label_gl_object;

std::vector<unsigned char> make_terrain_fallback_texture(int width, int height, int layer) {
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) *
                                      4u);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const bool bright =
                (((x / kTerrainFallbackTileSize) + (y / kTerrainFallbackTileSize) + layer) % 2) ==
                0;
            const size_t index =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
            pixels[index + 0u] = bright ? 255 : 35;
            pixels[index + 1u] = bright ? 0 : 35;
            pixels[index + 2u] = bright ? 220 : 35;
            pixels[index + 3u] = 255;
        }
    }
    return pixels;
}

constexpr const char* kGpuTimerPassNames[] = {
    "shadow",          "gbuffer",       "ssao",
    "ssao_blur",       "lighting",      "water",
    "skybox",          "particles",     "foliage",
    "aerial",          "final_blit",    "depth_blit_to_lighting",
    "opaque_snapshot", "froxel_inject", "froxel_integrate",
    "taau_resolve",    "foliage_count", "foliage_prefix",
    "foliage_emit",    "cloud_dome",    "cloud_composite",
};

} // namespace

// --- CONSTRUCTOR / DESTRUCTOR ---

// A Ladder session reserves both bounded wanted sets once.
struct RenderPipeline::FarSessionState {
    FarSessionState(JobSystem& workers, const FarSessionHost& callbacks)
        : jobs(workers)
        , host(callbacks) {
        wanted.reserve(512);
        previous.reserve(512);
    }
    JobSystem& jobs;
    FarSessionHost host;
    std::unique_ptr<FarWorldSessionController> controller;
    std::vector<World::FarTileKey> wanted, previous;
    bool attempted = false, paused = false;
    bool pumped_while_settling = false;
    FarStreamWait stream_wait;
    double wait_ms = 0, pump_ms = 0;

    bool awaiting_authority() const {
        if (!controller)
            return !attempted;
        using Phase = FarWorldSessionController::Phase;
        const auto phase = controller->phase();
        return phase == Phase::Source || phase == Phase::Planning || phase == Phase::Admission;
    }

    bool defer_loading_warmup() const {
        return host.defer_loading_warmup || (host.benchmark_warmup && host.benchmark_warmup());
    }
};

RenderPipeline::RenderPipeline()
    : m_farlod(std::make_unique<FarLodSystem>())
    , m_far_world(std::make_unique<FarWorldRenderer>())
    , m_gbuffer_pass(std::make_unique<GBufferPass>())
    , m_shadow_pass(std::make_unique<ShadowPass>())
    , m_ssao_pass(std::make_unique<SsaoPass>())
    , m_lighting_pass(std::make_unique<LightingPass>())
    , m_water_pass(std::make_unique<WaterPass>())
    , m_skybox_pass(std::make_unique<SkyboxPass>())
    , m_particle_pass(std::make_unique<ParticlePass>())
    , m_foliage_pass(std::make_unique<FoliagePass>())
    , m_plant_procgen_pass(std::make_unique<PlantProcgenPass>())
    , m_ground_decal_pass(std::make_unique<GroundDecalPass>())
    , m_decal_box_pass(std::make_unique<DecalBoxPass>())
    , m_debug_view_pass(std::make_unique<DebugViewPass>())
    , m_post_pass(std::make_unique<PostPass>())
    , m_aerial_pass(std::make_unique<AerialPass>())
    , m_god_rays_pass(std::make_unique<GodRaysPass>())
    , m_taau_pass(std::make_unique<TaauPass>())
    , m_glass_oit_pass(std::make_unique<GlassOitPass>())
    , m_froxel_pass(std::make_unique<FroxelPass>())
    , m_waterfall_pass(std::make_unique<WaterfallPass>())
    , m_luminance_meter_pass(std::make_unique<LuminanceMeterPass>()) {
    m_shadow_pass->set_tree_caster_draw(
        [this,
         lookup = decltype(GBufferPassInput::static_model_tex)([this](const std::string& path) {
             return static_model_tex(path);
         })](Shader& caster, int cascade) {
            m_gbuffer_pass->draw_shadow_casters(
                caster,
                {.camera_position = m_shadow_pass->tree_caster_camera(),
                 .time_seconds = m_shadow_pass->tree_caster_time(),
                 .cascade = cascade,
                 .static_model_texture_array = static_model_texture_array(),
                 .static_model_tex = lookup,
                 .detail = &m_last_render_pass_stats.model_detail.shadow_cascades.at(
                     static_cast<std::size_t>(cascade))});
        });
    m_foliage_pass->begin_ground_frame();
    m_render_registry.track_backing_allocation("terrain_pool",
                                               m_chunk_geometry_pool.storage_bytes());
    m_render_registry.track_backing_allocation("legacy_far", m_legacy_far_resident_bytes);
    m_render_registry.track_backing_allocation("authored_textures",
                                               m_gbuffer_pass->texture_residency().bytes);
    const auto track_texture = [this](const char* name,
                                      const u32& id,
                                      u32 width,
                                      u32 height,
                                      u32 layers,
                                      u32 format,
                                      u32 levels) {
        TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.layers = layers;
        desc.internal_format = format;
        m_render_registry.track_texture_allocation(name, id, desc, levels);
    };
    track_texture("skinned_array",
                  m_skinnedTextureArray,
                  kSkinnedTextureResolution,
                  kSkinnedTextureResolution,
                  2,
                  GL_SRGB8_ALPHA8,
                  11);
    track_texture("static_model_albedo",
                  m_staticModelTextureArray,
                  kStaticModelTextureResolution,
                  kStaticModelTextureResolution,
                  kStaticModelTextureLayers,
                  GL_SRGB8_ALPHA8,
                  10);
    track_texture("static_model_normal",
                  m_staticModelNormalArray,
                  kStaticModelTextureResolution,
                  kStaticModelTextureResolution,
                  kStaticModelTextureLayers,
                  GL_RGBA8,
                  10);
    track_texture("static_model_surface",
                  m_staticModelSurfaceArray,
                  kStaticModelTextureResolution,
                  kStaticModelTextureResolution,
                  kStaticModelTextureLayers,
                  GL_RGBA8,
                  10);
    track_texture("material_lut", m_materialLUT, 256, 4, 1, GL_RGBA8, 1);
    m_render_registry.track_buffer_allocation(
        "screen_quad", m_screen_quad_vbo, 20u * sizeof(float));
    // Unregistered: foliage, froxels, glass, readback, cached meshes, sky and
    // lighting scratch. Their owners can register backing without changing draws.
}

// forward the one-way scent snapshot to the decal pass (render-only;
// defined here where GroundDecalPass is a complete type).
void RenderPipeline::UpdateScentDecals(const ScentFieldRenderMirror& mirror) {
    if (m_ground_decal_pass)
        m_ground_decal_pass->update_scent(mirror);
}

void RenderPipeline::UpdateGroundTraces(const TraceFieldRenderMirror& mirror) {
    if (m_ground_decal_pass && m_foliage_pass)
        m_foliage_pass->set_traces(m_ground_decal_pass->update_traces(mirror));
}

// Box decals: render-only, derived from retained part state each frame (docs/decals.md).
void RenderPipeline::SetDecalInstances(std::vector<DecalWorldInstance> instances) {
    if (m_decal_box_pass)
        m_decal_box_pass->set_instances(std::move(instances));
}

void RenderPipeline::SetDecalQuality(Materials::DecalQuality quality) {
    if (m_decal_box_pass)
        m_decal_box_pass->set_quality(quality);
}

// Render-only debug-view override (0 = off). Never feeds world_hash.
void RenderPipeline::set_debug_view(int mode) {
    if (m_debug_view_pass)
        m_debug_view_pass->set_mode(mode);
}
RenderPipeline::~RenderPipeline() {
    end_diagnostic_capture();
    cleanup_gpu_resources();
}

// --- PUBLIC INTERFACE ---

void RenderPipeline::set_taau_enabled(bool enabled) {
    if (m_taau_enabled == enabled)
        return;
    m_taau_enabled = enabled;
    m_taau_frame = 0;
    m_taau_jitter_ndc = glm::vec2(0.0f);
    m_taau_pass->invalidate_history();
    m_prev_motion_valid = false;
}

bool RenderPipeline::taau_history_valid() const {
    return m_taau_pass->history_valid();
}

HistoryState RenderPipeline::history_state(HistoryResource resource) const {
    if (resource == HistoryResource::Exposure)
        return m_luminance_meter_pass->history_state();
    if (resource == HistoryResource::Motion)
        return m_render_registry.motion_history().state();
    // AO and froxels have no temporal writer yet and remain unreadable.
    return m_taau_pass->history().state(resource);
}

void RenderPipeline::on_window_mode_change() {
    reset_view_history(HistoryReset::WindowModeChange);
}

void RenderPipeline::reset_view_history(HistoryReset reason) {
    m_taau_pass->invalidate_history(reason);
    m_prev_view_proj = glm::mat4(0.0f);
    m_prev_view_proj_valid = false;
    m_prev_motion_valid = false;
    m_render_registry.clear_palette_history(reason);
    if (InvalidatesHistory(HistoryResource::Exposure, reason)) {
        m_history_camera.reset();
        m_luminance_meter_pass->invalidate_history(reason);
        m_metered_exposure = 1.0f;
    }
}

void RenderPipeline::set_canopy(Canopy tree) {
    if (m_started)
        throw std::logic_error("canopy replacement requires startup");
    m_canopies = {std::make_shared<const Canopy>(std::move(tree))};
}

void RenderPipeline::set_canopy_variants(const Client::App::WorldContentKit& kit,
                                         const std::string& anchor,
                                         std::vector<Canopy> trees) {
    if (m_started)
        throw std::logic_error("canopy replacement requires startup");
    const auto& parts = kit.speciesVariants.at(anchor);
    if (parts.size() != trees.size() || parts.empty() || parts.size() > 5)
        throw std::invalid_argument("missing canopy variants for " + anchor);
    decltype(m_canopies) ordered;
    for (const auto& part : parts) {
        const auto match = std::find_if(
            trees.begin(), trees.end(), [&](const auto& tree) { return tree.part == part; });
        if (match == trees.end())
            throw std::invalid_argument("missing canopy part " + part);
        if (!ordered.empty() && ordered.front()->impostorRange != match->impostorRange)
            throw std::invalid_argument("inconsistent species impostor range " + anchor);
        ordered.push_back(std::make_shared<const Canopy>(std::move(*match)));
    }
    m_canopies = std::move(ordered);
}

float RenderPipeline::tree_height_bound() const {
    float bound = 0.0f;
    for (const auto& canopy : m_canopies) {
        if (canopy)
            bound = std::max(bound, canopy->center.y + canopy->radius);
    }
    if (bound > 0.0f)
        return bound;
    return m_treeImpostorRadius > 0 ? m_treeImpostorCenter.y + m_treeImpostorRadius : 0;
}

CanopySource RenderPipeline::canopy_source(const glm::vec3& camera) const {
    return m_gbuffer_pass->canopy_source(camera, tree_impostor_enabled());
}

void RenderPipeline::refresh_tree_atlases(TexturePoolConfig pool, bool shared) {
    const auto tier = TreeAtlasFor(pool);
    const auto count = std::max(std::size_t{1}, m_canopies.size());
    const auto plan = PlanTreeAtlases(pool, count, shared);
    if (m_treeImpostorsEnabled && plan.sets == m_treeAtlasPlan.sets &&
        plan.side == m_treeAtlasPlan.side && tier.grid.gridResolution == m_treeImpostorGrid) {
        m_treeAtlasPlan = plan;
        return;
    }

    // Stage a complete replacement before retiring the old generations. Pool
    // changes reuse the packed chain, and sharing releases the unused copies.
    auto bakes = m_treeBakes;
    if (!bakes.empty() && bakes.front()->grid != tier.grid.gridResolution)
        bakes.clear();
    bakes.resize(plan.sets);
    std::vector<Rhi::ImpostorImages> extra(plan.sets ? plan.sets - 1 : 0);
    Rhi::ImpostorImages primary;
    try {
        for (std::size_t i = 0; i < plan.sets; ++i) {
            const auto* tree = m_canopies.empty() ? nullptr : m_canopies[i].get();
            if (!bakes[i]) {
                bakes[i] = std::make_shared<TreeAtlasBake>(
                    BakeRuntimeTreeAtlas(m_root_path.string(), TreeMaterials(*this), tier, tree));
            }
            auto part = i ? tree->part : std::string{};
            if (m_treeAtlasAlternate)
                part = "alternate." + part;
            auto ia = bakes[i]->upload(plan.first);
            if (ia.drawable()) {
                auto& images = i ? extra[i - 1] : primary;
                images = ia.adopt(m_render_registry, plan.side, part);
            } else {
                if (tree || m_treeImpostorsEnabled)
                    throw std::runtime_error("tree atlas refused " + part + ": " + ia.error);
                m_treeImpostorCoverage = ia.alpha_coverage;
                LUMINUMBRA_CORE_WARN("Tree impostor bake failed: {}", ia.error);
                return;
            }
        }
    } catch (...) {
        primary.retire(m_render_registry);
        for (auto& images : extra)
            images.retire(m_render_registry);
        throw;
    }
    m_treeImpostorImages.retire(m_render_registry);
    for (auto& images : m_treeVariantImages)
        images.retire(m_render_registry);
    m_treeImpostorImages = primary;
    m_treeVariantImages = std::move(extra);
    m_treeBakes = std::move(bakes);
    m_treeAtlasAlternate = !m_treeAtlasAlternate;
    m_treeAtlasPlan = plan;
    m_treeImpostorsEnabled = !m_treeBakes.empty();
    if (m_treeImpostorsEnabled) {
        const auto& first = *m_treeBakes.front();
        m_treeImpostorCoverage = first.coverage;
        m_treeImpostorGrid = first.grid;
        m_treeImpostorRadius = first.radius;
        m_treeImpostorCenter = glm::vec3(first.center.x, first.center.y, first.center.z);
        m_treeImpostorRange = m_canopies.empty()
                                  ? tier.range
                                  : std::min(tier.range, m_canopies.front()->impostorRange);
    }
}

bool RenderPipeline::startup(u32 screen_width,
                             u32 screen_height,
                             const std::filesystem::path& root_path) {
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glClearDepth(0.0);
    glDepthFunc(GL_GREATER);
    m_started = false;
    m_mid_frame_program_creations = 0;
    m_screen_width = screen_width;
    m_screen_height = screen_height;
    // render-scale knob. m_render_scale is seeded from resolved graphics before
    // startup; LUMIN_RENDER_SCALE overrides for an A/B. Clamped to
    // [0.5, 1.0] -- 1.0 is byte-identical (internal==output); < 1.0 renders the scene at the
    // internal extent and the taau/final-blit sampler upscales to output.
    if (const auto value = Core::ReadEnvironment("LUMIN_RENDER_SCALE")) {
        float scale = 0.0f;
        // A complete, finite positive override wins over the config-seeded set_render_scale:
        // clamp into [0.5,1.0] to match set_render_scale's clamp (so config=0.5 + env=2.0 -> 1.0,
        // not a leaked 0.5). Invalid input keeps the configured scale, matching main_client.
        if (Core::ParseNumber(*value, scale) && scale > 0.0f)
            m_render_scale = std::clamp(scale, 0.5f, 1.0f);
    }
    m_internal_width = HistoryRenderExtent(m_screen_width, m_render_scale);
    m_internal_height = HistoryRenderExtent(m_screen_height, m_render_scale);
    // log the resolved scale so the active render resolution is observable (which of
    // resolved graphics / LUMIN_RENDER_SCALE won, and the internal extent the scene renders at).
    LUMINUMBRA_CORE_INFO(" render_scale {} -> internal {}x{} (output {}x{})",
                         m_render_scale,
                         m_internal_width,
                         m_internal_height,
                         m_screen_width,
                         m_screen_height);
    m_root_path = root_path;

    try {
        // startup runs after successful GL loading, with the client context
        // current. Never capture a GL context in the independent constructor.
        m_far_world->InstallBackend(Rhi::make_far_volume_driver());
        set_default_shadow_cascade_splits(m_shadow_pass->shadow_map());

        init_shaders();
        m_post_pass->init(root_path, m_render_registry);
        m_lighting_pass->init_environment_brdf(m_render_registry);
        // SCALED intermediates render at internal res (== output at scale 1.0).
        m_lighting_pass->init_lighting_fbo(m_render_registry, m_internal_width, m_internal_height);
        m_gbuffer_pass->init_gbuffer(m_render_registry, m_internal_width, m_internal_height);
        if (!m_shadow_pass->init_shadow_map(m_render_registry)) {
            cleanup_gpu_resources();
            return false;
        }
        m_ssao_pass->init_ssao(m_render_registry, m_internal_width, m_internal_height);
        init_screen_quad();
        m_taau_pass->init(m_render_registry,
                          screen_width,
                          screen_height); // OUTPUT res: TAAU history/backbuffer stay at output
        init_halfres_cloud();             // no-op unless cloud quality was set > 0 before startup
        m_skybox_pass->init_geometry(&m_render_registry);
        m_particle_pass->init_buffers(); //  persistent-mapped instance pool
        m_foliage_pass->init_buffers();  //  persistent-mapped scatter pool
        m_foliage_pass->use_rendered_ground();
        m_plant_procgen_pass->init_buffers(); //  dedicated procgen plant VAO/VBO/EBO
        m_ground_decal_pass->init_buffers();  // decal VAO + lazy scent texture
        m_decal_box_pass->init_buffers();     // box-decal VAO, instance UBO, atlas
        if (!m_decal_manifest) {
            // Optional data: a missing or invalid manifest leaves the pass inactive, which
            // issues no GL call (the scene stays byte-identical).
            try {
                m_decal_manifest =
                    std::make_unique<Materials::DecalManifest>(Materials::DecalManifest::LoadFile(
                        (m_root_path / "data/common/decal_stamps.json").string()));
            } catch (const std::invalid_argument&) {
                m_decal_manifest.reset();
            }
        }
        if (m_decal_manifest)
            m_decal_box_pass->configure(*m_decal_manifest);
        m_debug_view_pass->init_buffers(); // render-only debug-view VAO (default-OFF)
        load_material_texture_lut();
        load_surface_profiles();
        init_terrain_textures();
        init_skinned_texture_array();
        if (m_staticModelContentEnabled)
            register_static_model_textures(); // Tree-part bark and leaf textures.
        init_material_lut();
        const bool requested =
            TreeImpostorsRequested(Core::ReadEnvironment("LUMIN_TREE_IMPOSTORS"));
        if (m_staticModelContentEnabled) {
            // Qualify every authored mesh chain against its pinned cameras,
            // even when only one representative will be resident.
            for (const auto& tree : m_canopies) {
                auto ia = BakeCanopyAtlas(*tree, TreeMaterials(*this));
                const bool valid = ia.drawable();
                ia.discard();
                if (!valid)
                    throw std::runtime_error("canopy refused " + tree->part + ": " + ia.error);
            }
            if (requested) {
                auto pool = m_texture_pool;
                pool.pinned = m_render_registry.tracked_texture_bytes();
                refresh_tree_atlases(pool, m_sharedTreeImpostors);
            }
            if (!m_canopies.empty())
                m_gbuffer_pass->bind_canopies(m_canopies);
        }
        m_water_pass->init_water_fallback_textures(m_render_registry);
        init_gpu_pass_timers();
        // Menu/preview and direct world entry can render without PrepareHorizon.
        // Compile the sky kernels outside the timed LUT precompute as well.
        prewarm_lazy_programs();
        init_sky_lut();

        m_gbuffer_pass->init_instanced_static_mesh(m_root_path);
        m_gbuffer_pass->init_skinned_mesh(m_root_path);
        if (!m_render_registry.reserve_palette_history(m_palette_history_cap)) {
            LUMINUMBRA_CORE_ERROR("Could not reserve skinned palette history");
            cleanup_gpu_resources();
            return false;
        }

        refresh_render_pass_metadata();
        m_started = true;
        LUMINUMBRA_CORE_INFO("Render Pipeline Initialized.");
        return true;
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_ERROR("Render Pipeline startup failed: {}", e.what());
    } catch (...) {
        LUMINUMBRA_CORE_ERROR("Render Pipeline startup failed with an unknown exception.");
    }

    cleanup_gpu_resources();
    return false;
}

void RenderPipeline::shutdown() {
    if (m_started) {
        LUMINUMBRA_CORE_INFO("[shader-programs] summary mid_frame_creations={}",
                             m_mid_frame_program_creations);
    }
    end_diagnostic_capture();
    cleanup_gpu_resources();
}

void RenderPipeline::set_capture_diagnostics(const DiagnosticCaptureOptions& options) {
    end_diagnostic_capture();
    m_capture_diagnostics = options;
}

void RenderPipeline::end_diagnostic_capture() {
    m_diagnostic_capture.reset();
    m_diagnostic_deferred_only = false;
}

bool RenderPipeline::diagnostic_capture_destination_available(
    const std::filesystem::path& capture, std::span<const std::filesystem::path> sidecars) const {
    return DiagnosticCaptureDestinationAvailable(capture, m_capture_diagnostics, false, sidecars);
}

struct RenderPipeline::CaptureDestinationReservation::State {
    Persistence::CreatedWorldArtifacts journal;
    ~State() {
        (void)journal.rollback();
    }
};

RenderPipeline::CaptureDestinationReservation::CaptureDestinationReservation(
    const RenderPipeline& pipeline,
    const std::filesystem::path& capture,
    std::span<const std::filesystem::path> sidecars)
    : disabled_(!pipeline.capture_diagnostics_enabled()) {
    if (disabled_ || capture.empty() || capture.filename().empty()) {
        return;
    }
    auto pending = std::make_unique<State>();
    try {
        const auto parent =
            capture.has_parent_path() ? capture.parent_path() : std::filesystem::path(".");
        // Match the capture writers' output-directory preparation. Only the
        // exclusive marker below admits payload writes into that directory.
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
            return;
        }
        pending->journal.bind_existing_root(parent);
        auto marker = std::filesystem::canonical(parent) / CaptureManifestPath(capture).filename();
        // Match the manifest staging suffix width, preserving its filename bound.
        marker += ".lck";
        // CREATE_NEW on Windows and exclusive fopen on POSIX; no payload write
        // can precede this reservation. Rollback removes only its bound identity.
        pending->journal.write_file(marker, "");
        if (DiagnosticCaptureDestinationAvailable(
                capture, pipeline.m_capture_diagnostics, true, sidecars)) {
            state_ = std::move(pending);
        }
    } catch (const std::exception&) {
        // The pending journal also retires a marker created before a refusal.
    }
}

RenderPipeline::CaptureDestinationReservation::~CaptureDestinationReservation() = default;

bool RenderPipeline::CaptureDestinationReservation::acquired() const {
    return disabled_ || state_ != nullptr;
}

bool RenderPipeline::diagnostic_capture_ready() {
    if (m_capture_diagnostics.enabled && m_diagnostic_capture && m_frame_prepared.valid) {
        // Detachment can expose a deferred producer failure. Observe only afterward.
        (void)m_diagnostic_capture->ready();
    }
    return diagnostic_capture_refusal().empty();
}

namespace {
// A late transport refusal retracts the manifest through its retained identity.
// The destination reservation remains held until this cleanup has finished.
class DiagnosticManifestRollback {
public:
    explicit DiagnosticManifestRollback(const std::filesystem::path& capture) {
        const auto manifest = std::filesystem::absolute(CaptureManifestPath(capture));
        journal_.bind_existing_root(manifest.parent_path());
#if defined(_WIN32)
        const auto file = ::CreateFileW(manifest.c_str(),
                                        FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("Cannot retain capture manifest");
        }
#else
        const auto file = ::open(manifest.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (file < 0) {
            throw std::runtime_error("Cannot retain capture manifest");
        }
#endif
        try {
            journal_.record_staged_file(manifest, file);
        } catch (...) {
            close_file(file);
            throw;
        }
        close_file(file);
    }
    ~DiagnosticManifestRollback() {
        (void)journal_.rollback();
    }
    DiagnosticManifestRollback(const DiagnosticManifestRollback&) = delete;
    DiagnosticManifestRollback& operator=(const DiagnosticManifestRollback&) = delete;
    void preserve() {
        journal_.release();
    }

private:
    static void close_file(Persistence::CreatedWorldArtifacts::NativeFile file) {
#if defined(_WIN32)
        ::CloseHandle(file);
#else
        ::close(file);
#endif
    }
    Persistence::CreatedWorldArtifacts journal_;
};

// Removes the manifest this capture published under its destination reservation.
// An absent manifest needs no cleanup; a failed removal has nothing further to
// report beyond the refusal the caller already returns.
void RetractPublishedCaptureManifest(const std::filesystem::path& capture) noexcept {
    try {
        std::error_code error;
        (void)std::filesystem::remove(CaptureManifestPath(capture), error);
    } catch (...) {}
}
} // namespace

CaptureManifestInput RenderPipeline::diagnostic_capture_manifest() const {
    CaptureManifestInput input;
    input.build_id = {std::string(luminumbra::core::GetEngineVersionString()),
                      "engine_version_string_empty"};
    input.asset_hash.unavailable = "not observed by scenario capture";
    input.shader_hash.unavailable = "not observed by scenario capture";
    input.world_hash.unavailable = "not observed by scenario capture";
    input.width = static_cast<int>(m_screen_width);
    input.height = static_cast<int>(m_screen_height);
    if (m_diagnostic_deferred_only) {
        input.render_settings["capture_policy"] = "deferred_only_fixed_site";
    }
    const auto* snapshot = capture_camera();
    if (!snapshot || !SetCaptureManifestCamera(input, *snapshot)) {
        input.near_plane = 0;
    }
    return input;
}

std::string_view RenderPipeline::diagnostic_capture_refusal() const {
    if (!m_capture_diagnostics.enabled) {
        return {};
    }
    if (!m_diagnostic_capture || !m_frame_prepared.valid) {
        return "completed_frame_unavailable";
    }
    if (!std::as_const(*m_diagnostic_capture).ready()) {
        return "producer_coverage_incomplete";
    }
    if (m_capture_diagnostics.probe) {
        const auto& coordinates = m_capture_diagnostics.probe.value();
        if (coordinates[0] >= m_internal_width || coordinates[1] >= m_internal_height) {
            return "probe_out_of_bounds";
        }
    }
    return {};
}

bool RenderPipeline::capture_diagnostics(const std::filesystem::path& capture) {
    if (!m_capture_diagnostics.enabled) {
        return true;
    }
    // Retain successful frames for sibling captures; release on every refusal.
    CaptureCleanup cleanup(*this);
    if (capture.empty() || capture.filename().empty()) {
        return false;
    }
    // The caller published this capture's manifest before reaching here, and the
    // rollback can only take ownership of an already published file. If taking
    // it fails (descriptor exhaustion, an unreadable manifest), the destructor
    // below never exists to retract it, so retract directly instead of leaving a
    // complete manifest that has no diagnostics behind it.
    std::optional<DiagnosticManifestRollback> manifest_rollback;
    try {
        manifest_rollback.emplace(capture);
    } catch (const std::exception&) {
        RetractPublishedCaptureManifest(capture);
        return false;
    }
    try {
        if (!diagnostic_capture_ready()) {
            return false;
        }
        DiagnosticBundleFrame frame;
        frame.extent = {m_internal_width, m_internal_height};
        frame.frame = m_far_world_frame;
        frame.view = m_frame_prepared.replay_camera.view;
        frame.projection = m_frame_prepared.replay_camera.projection;
        frame.capture_filename = Filesystem::GenericUtf8PathString(capture.filename());
        frame.manifest_filename =
            Filesystem::GenericUtf8PathString(CaptureManifestPath(capture).filename());
        const bool captured =
            m_diagnostic_capture->finish(capture, m_capture_diagnostics, frame, gbuffer());
        if (captured) {
            manifest_rollback->preserve();
            cleanup.retain();
        }
        return captured;
    } catch (const std::exception&) {
        return false;
    }
}

void RenderPipeline::register_procgen_mesh(const std::string& key, std::unique_ptr<Mesh> mesh) {
    if (m_gbuffer_pass)
        m_gbuffer_pass->register_cached_mesh(key, std::move(mesh));
}
bool RenderPipeline::has_procgen_mesh(const std::string& key) const {
    return m_gbuffer_pass && m_gbuffer_pass->has_cached_mesh(key);
}

// framescan: expose the G-buffer attachments (read-only) for the what's-in-frame
// scan tool. Forwards to the owning GBufferPass.  — only returns
// existing GL texture ids; nothing is hashed or written to sim state.
const GBuffer& RenderPipeline::gbuffer() const {
    return m_gbuffer_pass->gbuffer();
}

const FrameBufferObject& RenderPipeline::lighting_fbo() const {
    return m_lighting_pass->lighting_fbo();
}

// Only the dispatch legs retarget. Preparation depends on the original
// offscreen state, and the frame already owns its timer queries.
class RenderPipeline::ParityDispatch {
public:
    explicit ParityDispatch(RenderPipeline& pipeline)
        : pipeline_(pipeline)
        , active_(pipeline.m_offscreen_target_active)
        , fbo_(pipeline.m_offscreen_target_fbo)
        , width_(pipeline.m_offscreen_target_w)
        , height_(pipeline.m_offscreen_target_h)
        , suppressed_(pipeline.m_gpu_timers_suppressed) {
        pipeline_.m_gpu_timers_suppressed = true;
    }
    ParityDispatch(const ParityDispatch&) = delete;
    ParityDispatch& operator=(const ParityDispatch&) = delete;
    ~ParityDispatch() {
        restore_target();
        pipeline_.m_gpu_timers_suppressed = suppressed_;
    }

    bool
    render_to(const Camera& camera, const Rhi::ParityTargets& targets, Rhi::TargetHandle target) {
        const auto fbo = targets.framebuffer(target);
        if (!fbo)
            return false;
        pipeline_.set_offscreen_target(fbo, pipeline_.m_screen_width, pipeline_.m_screen_height);
        pipeline_.dispatch_stages(camera);
        return Rhi::ParityTargets::clean();
    }

    void restore_target() {
        pipeline_.m_offscreen_target_active = active_;
        pipeline_.m_offscreen_target_fbo = fbo_;
        pipeline_.m_offscreen_target_w = width_;
        pipeline_.m_offscreen_target_h = height_;
    }

private:
    RenderPipeline& pipeline_;
    bool active_;
    u32 fbo_, width_, height_;
    bool suppressed_;
};

bool RenderPipeline::capture_frame_parity(const Camera& camera,
                                          const std::filesystem::path& out_dir) {
    // see the header contract. The normal render loop prepared (and
    // dispatched) this frame already; the two legs below are re-dispatches of the
    // SAME prepared frame, so any nonzero FLIP isolates a dispatch-idempotence
    // break — and, during the  migration, an execution-path divergence.
    if (!m_frame_prepared.valid) {
        LUMINUMBRA_CORE_ERROR("capture_frame_parity: no prepared frame (render a frame first)");
        return false;
    }
    if (m_taau_enabled) {
        // TAAU's history ping-pong makes leg B consume leg A's writes.
        // The parity contract requires it OFF (the default).
        LUMINUMBRA_CORE_ERROR("capture_frame_parity: requires TAAU OFF (history ping-pong breaks "
                              "dispatch idempotence)");
        return false;
    }
    if (m_screen_width > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
        m_screen_height > static_cast<u32>(std::numeric_limits<GLsizei>::max()))
        return false;
    const GLsizei w = static_cast<GLsizei>(m_screen_width);
    const GLsizei h = static_cast<GLsizei>(m_screen_height);
    std::size_t capture_bytes = 0;
    if (!CapturePixelBytes(w, h, 4, capture_bytes))
        return false;

    if (!Rhi::ParityTargets::clean()) {
        return false;
    }

    const Rhi::Extent output{m_screen_width, m_screen_height};
    std::vector<std::uint8_t> pxA(capture_bytes), pxB(capture_bytes);
    {
        Rhi::ParityTargets targets(m_render_registry);
        const auto a = targets.create_rgba(output);
        if (!a)
            return false;
        const auto b = targets.create_rgba(output);
        if (!b)
            return false;
        ParityDispatch dispatch(*this);
        if (!dispatch.render_to(camera, targets, a) || !dispatch.render_to(camera, targets, b) ||
            !targets.read_rgba(a, output, pxA) || !targets.read_rgba(b, output, pxB))
            return false;
    }
    bool ok = Rhi::ParityTargets::clean();
    const auto flip = InProcessFlip::ComputeLumaFlip(pxA.data(), pxB.data(), w, h);

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    ok = ok && !ec;
    auto write_ppm = [&](const std::vector<std::uint8_t>& px,
                         const std::filesystem::path& path) -> bool {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f)
            return false;
        f << "P6\n" << w << " " << h << "\n255\n";
        for (std::size_t i = 0; i < px.size(); i += 4u) {
            f.write(reinterpret_cast<const char*>(px.data() + i), 3);
        }
        return CloseCaptureFile(f);
    };
    ok = ok && write_ppm(pxA, out_dir / "frame_parity_a.ppm");
    ok = ok && write_ppm(pxB, out_dir / "frame_parity_b.ppm");
    {
        std::ofstream j(out_dir / "frame_parity.json", std::ios::trunc);
        ok = ok && static_cast<bool>(j);
        if (j) {
            j << "{\n"
              << "  \"schema\": \"luminumbra.render_frame_parity.v1\",\n"
              << "  \"metric\": \"" << InProcessFlip::BackendName() << "\",\n"
              << "  \"score\": " << flip.score << ",\n"
              << "  \"max_error\": " << flip.max_error << ",\n"
              << "  \"width\": " << w << ",\n"
              << "  \"height\": " << h << ",\n"
              << "  \"passed\": " << ((ok && flip.score == 0.0) ? "true" : "false") << "\n"
              << "}\n";
        }
        const bool report_written = CloseCaptureFile(j);
        ok = report_written && ok;
    }

    if (flip.score != 0.0) {
        LUMINUMBRA_CORE_ERROR(
            "capture_frame_parity: dispatch NOT idempotent — flip score {} (max {}) != 0.0",
            flip.score,
            flip.max_error);
        return false;
    }
    LUMINUMBRA_CORE_INFO("capture_frame_parity: whole-frame A/B EXACT (score 0.0, {}x{})", w, h);
    return ok;
}

bool RenderPipeline::capture_upscale_seam_parity(const Camera& camera,
                                                 const std::filesystem::path& out_dir) {
    // compare three dispatches over ONE prepared frame/context:
    //   reference: native scale 1.0
    //   leg 1:     the same scale-1 seam again (must be bit-exact)
    //   leg 2:     scale 0.67, upscaled by FinalBlit to the same output extent
    // Keeping all three in-process removes the ~0.057 cross-run capture noise floor.
    if (!m_frame_prepared.valid) {
        LUMINUMBRA_CORE_ERROR(
            "capture_upscale_seam_parity: no prepared frame (render a frame first)");
        return false;
    }
    if (m_taau_enabled) {
        LUMINUMBRA_CORE_ERROR("capture_upscale_seam_parity: requires TAAU OFF (history ping-pong "
                              "invalidates parity)");
        return false;
    }

    constexpr float kReducedScale = 0.67f;
    // Clean RTX 5070 Ti calibration (2026-07-10): 0.0112331374322083 at
    // 3840x1581 -> 2573x1059. Add ~25% headroom for driver-level raster variance
    // while remaining far below the preregistered 0.08 hard ceiling.
    constexpr double kUpscaleSeamLeg2Threshold = 0.0141;
    if (m_screen_width > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
        m_screen_height > static_cast<u32>(std::numeric_limits<GLsizei>::max()))
        return false;
    const GLsizei w = static_cast<GLsizei>(m_screen_width);
    const GLsizei h = static_cast<GLsizei>(m_screen_height);
    std::size_t capture_bytes = 0;
    if (!CapturePixelBytes(w, h, 4, capture_bytes))
        return false;

    if (!Rhi::ParityTargets::clean()) {
        return false;
    }

    auto write_ppm = [&](const std::vector<std::uint8_t>& px,
                         const std::filesystem::path& path) -> bool {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f)
            return false;
        f << "P6\n" << w << " " << h << "\n255\n";
        for (std::size_t i = 0; i < px.size(); i += 4u) {
            f.write(reinterpret_cast<const char*>(px.data() + i), 3);
        }
        return CloseCaptureFile(f);
    };

    const Rhi::Extent output{m_screen_width, m_screen_height};
    const float previous_scale = m_render_scale;
    std::vector<std::uint8_t> px_reference(capture_bytes), px_scale1(capture_bytes),
        px_scale067(capture_bytes);
    u32 native_internal_w = 0, native_internal_h = 0;
    u32 reduced_internal_w = 0, reduced_internal_h = 0;
    {
        Rhi::ParityTargets targets(m_render_registry);
        const auto reference = targets.create_rgba(output);
        if (!reference)
            return false;
        const auto scale1 = targets.create_rgba(output);
        if (!scale1)
            return false;
        const auto scale067 = targets.create_rgba(output);
        if (!scale067)
            return false;

        ParityDispatch dispatch(*this);
        const auto scale = [&](float value) {
            return resize_graphics_targets(value, m_shadow_pass->shadow_map().resolution) &&
                   Rhi::ParityTargets::clean();
        };
        const bool native = scale(1.0f);
        native_internal_w = m_internal_width;
        native_internal_h = m_internal_height;
        const bool reduced = native && dispatch.render_to(camera, targets, reference) &&
                             dispatch.render_to(camera, targets, scale1) && scale(kReducedScale);
        reduced_internal_w = m_internal_width;
        reduced_internal_h = m_internal_height;
        const bool captured = reduced && dispatch.render_to(camera, targets, scale067) &&
                              targets.read_rgba(reference, output, px_reference) &&
                              targets.read_rgba(scale1, output, px_scale1) &&
                              targets.read_rgba(scale067, output, px_scale067);

        // Even a failed read must restore and repopulate the production attachments
        // for the following frame scan. Keep timer queries suppressed until then.
        dispatch.restore_target();
        if (!scale(previous_scale))
            return false;
        dispatch_stages(camera);
        if (!Rhi::ParityTargets::clean() || !captured)
            return false;
    }
    bool ok = Rhi::ParityTargets::clean();
    const auto leg1 = InProcessFlip::ComputeLumaFlip(px_reference.data(), px_scale1.data(), w, h);
    const auto leg2 = InProcessFlip::ComputeLumaFlip(px_reference.data(), px_scale067.data(), w, h);
    const bool leg1_passed = leg1.score == 0.0;
    const bool leg2_passed = leg2.score <= kUpscaleSeamLeg2Threshold;

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    ok = ok && !ec;
    ok = ok && write_ppm(px_reference, out_dir / "upscale_seam_reference.ppm");
    ok = ok && write_ppm(px_scale1, out_dir / "upscale_seam_scale1.ppm");
    ok = ok && write_ppm(px_scale067, out_dir / "upscale_seam_scale067.ppm");
    {
        nlohmann::json report = {{"schema", "luminumbra.upscale_seam_parity.v1"},
                                 {"metric", InProcessFlip::BackendName()},
                                 {"output_width", w},
                                 {"output_height", h},
                                 {"reference",
                                  {{"scale", 1.0},
                                   {"internal_width", native_internal_w},
                                   {"internal_height", native_internal_h}}},
                                 {"leg1",
                                  {{"scale", 1.0},
                                   {"score", leg1.score},
                                   {"max_error", leg1.max_error},
                                   {"threshold", 0.0},
                                   {"passed", leg1_passed}}},
                                 {"leg2",
                                  {{"scale", kReducedScale},
                                   {"internal_width", reduced_internal_w},
                                   {"internal_height", reduced_internal_h},
                                   {"score", leg2.score},
                                   {"max_error", leg2.max_error},
                                   {"threshold", kUpscaleSeamLeg2Threshold},
                                   {"passed", leg2_passed}}},
                                 {"restored_scale", previous_scale},
                                 {"passed", ok && leg1_passed && leg2_passed}};
        std::ofstream j(out_dir / "upscale_seam_parity.json", std::ios::trunc);
        ok = ok && static_cast<bool>(j);
        if (j)
            j << report.dump(2) << '\n';
        const bool report_written = CloseCaptureFile(j);
        ok = report_written && ok;
    }

    if (!leg1_passed) {
        LUMINUMBRA_CORE_ERROR(
            "capture_upscale_seam_parity: scale-1 seam NOT exact — score {} (max {})",
            leg1.score,
            leg1.max_error);
    }
    if (!leg2_passed) {
        LUMINUMBRA_CORE_ERROR(
            "capture_upscale_seam_parity: scale-0.67 score {} exceeds threshold {}",
            leg2.score,
            kUpscaleSeamLeg2Threshold);
    }
    if (leg1_passed && leg2_passed) {
        LUMINUMBRA_CORE_INFO("capture_upscale_seam_parity: scale-1 EXACT; scale-0.67 score {} <= "
                             "{} ({}x{} -> {}x{})",
                             leg2.score,
                             kUpscaleSeamLeg2Threshold,
                             reduced_internal_w,
                             reduced_internal_h,
                             w,
                             h);
    }
    return ok && leg1_passed && leg2_passed;
}

// the SSAO pass contract, built from pipeline state. Used
// by both the render_frame call site and capture_ssao_parity so the gated ctx is
// byte-identical to the production ctx.
RenderContext RenderPipeline::make_ssao_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    ctx.screen_quad_vao = m_screen_quad_vao;
    ctx.ssao_quality = m_ssao_quality;
    ctx.gbuffer_position = GlResources::legacy_texture(
        m_render_registry, "gbuffer_position", m_gbuffer_pass->gbuffer().position_texture);
    ctx.gbuffer_normal = GlResources::legacy_texture(
        m_render_registry, "gbuffer_normal", m_gbuffer_pass->gbuffer().normal_texture);
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    return ctx;
}

// the DebugView pass contract — the four G-buffer attachments the
// diagnostic overlay samples (position/normal/albedo/depth) adopted wrap-existing, plus
// the frame camera for Depth-mode near/far linearization. Render-only; never hashed.
RenderContext RenderPipeline::make_debug_view_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frame_index = m_far_world_frame;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    const GBuffer& gb = m_gbuffer_pass->gbuffer();
    ctx.gbuffer_position =
        GlResources::legacy_texture(m_render_registry, "gbuffer_position", gb.position_texture);
    ctx.gbuffer_normal =
        GlResources::legacy_texture(m_render_registry, "gbuffer_normal", gb.normal_texture);
    ctx.gbuffer_albedo =
        GlResources::legacy_texture(m_render_registry, "gbuffer_albedo", gb.albedo_texture);
    ctx.gbuffer_depth =
        GlResources::legacy_texture(m_render_registry, "gbuffer_depth", gb.depth_texture);
    return ctx;
}

// the GroundDecal pass contract — the G-buffer view-space position the
// decal projects through, adopted wrap-existing, plus the frame camera for the inverse
// view. Render-only (one-way scent mirror); never feeds world_hash.
RenderContext RenderPipeline::make_ground_decal_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.gbuffer_position = GlResources::legacy_texture(
        m_render_registry, "gbuffer_position", m_gbuffer_pass->gbuffer().position_texture);
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    return ctx;
}

// the PlantProcgen pass contract (screen size + the single
// per-frame wall-clock snapshot that feeds u_time leaf sway). Render-only.
RenderContext RenderPipeline::make_plant_context() {
    RenderContext ctx;
    ctx.surface_weather = &m_surfaceWeather;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.registry = &m_render_registry;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.time_seconds = m_wall_clock_time;
    return ctx;
}

// the Particle pass contract (lit-scene draw target,
// g-buffer depth, sun/ambient/point-lights, screen). Handles adopted wrap-existing.
RenderContext RenderPipeline::make_particle_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.sun = m_sun;
    ctx.sky_ambient_color = m_skyAmbientColor;
    ctx.time_seconds = m_wall_clock_time; // Per-frame snapshot used for shader sway.
    ctx.point_lights = &m_point_lights_this_frame;
    // Dust tests the mote and its receiver against this frame's lighting inputs.
    ctx.shadow_depth_array = m_frame_lighting_ctx.shadow_depth_array;
    ctx.cascade_splits = m_frame_lighting_ctx.cascade_splits;
    ctx.light_space_matrices = m_frame_lighting_ctx.light_space_matrices;
    ctx.gbuffer_inverse_projection = m_frame_lighting_ctx.gbuffer_inverse_projection;
    ctx.gbuffer_normal = m_frame_lighting_ctx.gbuffer_normal;
    ctx.gbuffer_albedo = m_frame_lighting_ctx.gbuffer_albedo;
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    ctx.motion_vectors = GlResources::legacy_texture(
        m_render_registry, "gbuffer_motion", m_gbuffer_pass->gbuffer().motion_vector_texture);
    ctx.prev_view_proj = m_prev_view_proj;
    ctx.prev_view_proj_valid = m_prev_view_proj_valid;
    ctx.taau_jitter_ndc = m_taau_jitter_ndc;
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    return ctx;
}

// the Foliage pass contract (lit-scene draw target,
// sun/ambient/moon/cloud light state, screen, per-frame time for shader sway).
RenderContext RenderPipeline::make_foliage_context(const Camera& camera) {
    RenderContext ctx;
    ctx.season_phase = m_seasonPhase;
    ctx.surface_weather = &m_surfaceWeather;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.time_seconds = m_wall_clock_time;
    ctx.taau_jitter_ndc = m_taau_jitter_ndc;
    ctx.prev_view_proj = m_prev_view_proj;
    ctx.prev_time = m_prev_time;
    ctx.sun = m_sun;
    ctx.sky_ambient_color = SurfaceSkyAmbient(m_skyAmbientColor, m_sunElevationRad);
    ctx.moon_light_dir = m_moonLightDir;
    ctx.moon_radiance = MoonKeyRadiance(m_moonRadiance, m_moonUpFactor);
    ctx.moon_illumination = m_moonIllumination;
    ctx.cloud_state = m_cloud_state;
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    ctx.motion_vectors = GlResources::legacy_texture(
        m_render_registry, "gbuffer_motion", m_gbuffer_pass->gbuffer().motion_vector_texture);
    return ctx;
}

// build the Lighting pass contract from pipeline state.
// Mirrors make_water_context/make_ssao_context (adopt_texture wrap-existing GL
// names; PODs by value). The shadow-cascade fixup is HOISTED here from
// LightingPass::execute because it mutates the shared ShadowMap private state and
// calls the pipeline-private get_light_space_matrices — both unavailable to a
// friendless pass. The fixup is CPU-only (no GL), so moving it ahead of the
// Lighting GPU timer leaves the measured GPU work and every pixel unchanged.
RenderContext RenderPipeline::make_lighting_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.render_view = m_authored_view.get();
    if (m_gbuffer_pass->gbuffer().authored_texture)
        ctx.authored_surface = GlResources::legacy_texture(
            m_render_registry, "gbuffer_authored", m_gbuffer_pass->gbuffer().authored_texture);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    ctx.screen_quad_vao = m_screen_quad_vao;

    // Group B — G-buffer attachment handles (adopt-by-name; wrap-existing GL names).
    ctx.gbuffer_position = GlResources::legacy_texture(
        m_render_registry, "gbuffer_position", m_gbuffer_pass->gbuffer().position_texture);
    ctx.gbuffer_normal = GlResources::legacy_texture(
        m_render_registry, "gbuffer_normal", m_gbuffer_pass->gbuffer().normal_texture);
    ctx.gbuffer_albedo = GlResources::legacy_texture(
        m_render_registry, "gbuffer_albedo", m_gbuffer_pass->gbuffer().albedo_texture);
    ctx.gbuffer_material = GlResources::legacy_texture(
        m_render_registry, "gbuffer_material", m_gbuffer_pass->gbuffer().material_texture);
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);

    // Group E — shadow / SSAO reads.
    ctx.shadow_depth_array = GlResources::legacy_texture(
        m_render_registry, "shadow_depth_array", m_shadow_pass->shadow_map().depth_texture_array);
    // the tinted-transmission cascade (registry-owned by
    // ShadowPass; init-cleared white so empty-glass frames multiply by exactly 1.0).
    ctx.shadow_tint_array = GlResources::legacy_texture(
        m_render_registry, "shadow_tint_cascades", m_shadow_pass->tint_texture_array());
    ctx.ssao_blur = GlResources::legacy_texture(
        m_render_registry, "ssao_blur", m_ssao_pass->ssao().ssaoColorBufferBlur);

    // Group F — terrain / material arrays.
    ctx.terrain_textures =
        GlResources::legacy_texture(m_render_registry, "terrain_textures", m_terrainTextureArray);
    ctx.material_lut =
        GlResources::legacy_texture(m_render_registry, "material_lut", m_materialLUT);

    // Group G — aether field.
    ctx.aether_field =
        GlResources::legacy_texture(m_render_registry, "aether_field", m_aetherFieldTexture);
    ctx.aether_active = m_aetherFieldActive;
    ctx.aether_polarity_active = m_aetherPolarityActive; //
    ctx.aether_extent = m_aetherFieldExtent;
    ctx.aether_cell_size = m_aetherFieldCellSize;
    ctx.aether_world_origin = m_aetherFieldWorldOrigin;
    ctx.aether_glow_color = m_aetherGlowColor;                   // the glow grade
    ctx.aether_glow_intensity = m_aetherGlowIntensity;           // (defaults == GLSL consts)
    ctx.aether_material_modulation = m_aetherMaterialModulation; //  (0 = identical)
    ctx.surface_weather = &m_surfaceWeather;
    ctx.snow_cover = m_snowCover; // snow ground cover

    // Group H — light/atmosphere scalars & vectors.
    ctx.sun = m_sun;
    ctx.sky_ambient_color = SurfaceSkyAmbient(m_skyAmbientColor, m_sunElevationRad);
    ctx.moon_light_dir = m_moonLightDir;
    ctx.moon_illumination = m_moonIllumination; //  rendering (): lunar phase / two night modes
    ctx.moon_radiance = MoonKeyRadiance(m_moonRadiance, m_moonUpFactor);
    //  rendering: photo-mode manual EV OVERRIDES the auto exposure;
    // the -1 sentinel (photo mode inactive) selects it.: with
    // metering ON and a first readback consumed, the ring-fed damped servo IS the
    // auto source; otherwise the analytic TOD curve (/) remains.
    const float auto_exposure = (m_auto_exposure_metered && m_luminance_meter_pass->history_valid())
                                    ? m_metered_exposure
                                    : m_scene_exposure;
    ctx.exposure = SelectRenderExposure(
        m_exposureOverride,
        MoonScaledAutoExposure(
            auto_exposure, -m_sun.direction.y, m_moonIllumination, m_moonUpFactor));
    ctx.emissive_lut_scale = kEmissiveLutScale;
    ctx.lighting = m_runtime_lighting;
    ctx.point_lights = &m_point_lights_this_frame;
    ctx.strike_light_count = m_last_render_pass_stats.strike_lights;
    ctx.cloud_state = m_cloud_state;
    ctx.lightning_state = &m_lightning_state;

    // Shadow-cascade fixup HOISTED from LightingPass::execute (mutates the shared
    // ShadowMap private state + calls the pipeline-private get_light_space_matrices).
    ShadowMap& shadow_map = m_shadow_pass->shadow_map();
    if (!PassGl::has_valid_shadow_cascade_splits(shadow_map)) {
        LUMINUMBRA_CORE_ERROR(
            "Shadow cascade splits were invalid during lighting; restoring defaults.");
        PassGl::set_default_shadow_cascade_splits(shadow_map);
    }
    if (shadow_map.light_space_matrices.size() < ShadowMap::CASCADE_COUNT) {
        shadow_map.light_space_matrices = get_light_space_matrices(camera);
    }
    ctx.cascade_splits = glm::vec4(shadow_map.cascade_splits[1],
                                   shadow_map.cascade_splits[2],
                                   shadow_map.cascade_splits[3],
                                   shadow_map.cascade_splits[4]);
    ctx.light_space_matrices = &shadow_map.light_space_matrices;

    // Group M — stats out-pointer (execute + lightning overlay bump in place).
    ctx.lighting_draws = &m_last_render_pass_stats.lighting_draws;
    return ctx;
}

// the Skybox/sky-dome + weather-overlay pass contract.
// The dome reads isolation/sun/moon/sky-day/LUTs/cloud/weather + the per-frame
// time snapshot; the deferred weather overlay additionally reads the lit-scene
// draw target (lit_scene), the post-water opaque snapshot (opaque_scene), and the
// g-buffer depth/position/normal. Handles are adopted wrap-existing (the FBOs /
// textures are still owned by Lighting/GBuffer during the migration). Built AFTER
// the gbuffer->lighting depth blit, mirroring the production sequence. The dome's
// skybox_draws bump rides ctx.skybox_draw_counter (Group M out-pointer).
RenderContext RenderPipeline::make_skybox_context(const Camera& camera) {
    RenderContext ctx;
    ctx.surface_weather = &m_surfaceWeather;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    ctx.screen_quad_vao = m_screen_quad_vao;
    ctx.time_seconds = m_wall_clock_time;
    ctx.sun = m_sun;
    ctx.moon_direction = m_moonDirection;
    ctx.moon_illumination = m_moonIllumination;
    ctx.sky_day_factor = m_skyDayFactor;
    ctx.biome_tint = biome_tint();
    ctx.sky_lut_ready = m_sky_lut.ready();
    ctx.cloud_state = m_cloud_state;
    ctx.weather_state = &m_weather_state;
    ctx.weather_type = m_weather_type;
    ctx.weather_intensity = m_weather_intensity;
    ctx.isolation = &m_isolation_config;
    ctx.skybox_draw_counter = &m_last_render_pass_stats.skybox_draws;
    // Adopt the scattering LUTs only when ready -- exactly when the dome binds
    // them (the dome guards on ctx.sky_lut_ready; left as default {0} otherwise).
    if (m_sky_lut.ready()) {
        ctx.sky_view_lut = GlResources::legacy_texture(
            m_render_registry, "sky_view_lut", m_sky_lut.sky_view_texture());
        ctx.transmittance_lut = GlResources::legacy_texture(
            m_render_registry, "transmittance_lut", m_sky_lut.transmittance_texture());
        ctx.sky_view = m_render_registry.texture("sky_view_lut");
        ctx.transmittance = m_render_registry.texture("transmittance_lut");
    }
    // Weather-overlay reaches (also harmless for the dome path, which ignores them).
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    ctx.opaque_scene =
        adopt_texture(GlResources::texture_name(m_render_registry, "lighting_opaque_color"));
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    ctx.gbuffer_position = GlResources::legacy_texture(
        m_render_registry, "gbuffer_position", m_gbuffer_pass->gbuffer().position_texture);
    ctx.gbuffer_normal = GlResources::legacy_texture(
        m_render_registry, "gbuffer_normal", m_gbuffer_pass->gbuffer().normal_texture);
    return ctx;
}

// Terrain-submit seam. Reproduces the EXACT current
// GBuffer/Shadow submit (CullHierarchical + draw_chunks_mdi) and RETURNS the
// counts — no stats mutation, no sort/cache/readback, no hierarchy rebuild (the
// pipeline owns that, once per frame, before both passes). The only dropped
// statement vs today is `visible.reserve(renderable_chunks.size)`, a capacity
// hint with no effect on draw order or stats — so output is byte-identical.
// the Water pass contract — lit-scene draw target,
// opaque-scene + g-buffer depth for refraction/SSR, the shared quad, sun light,
// and the per-frame time snapshot. The draw list travels separately (WaterPassInput).
RenderContext RenderPipeline::make_water_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.view = m_frame_prepared.view;
    ctx.projection = m_frame_prepared.projection;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.screen_quad_vao = m_screen_quad_vao;
    ctx.time_seconds = m_wall_clock_time;
    ctx.taau_jitter_ndc = m_taau_jitter_ndc;
    ctx.prev_view_proj = m_prev_view_proj;
    ctx.prev_time = m_prev_time;
    ctx.motion_history_valid = m_prev_motion_valid;
    ctx.sun = m_sun;
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    ctx.lit_scene_depth =
        RenderbufferHandle{GlResources::depth_name(m_render_registry, "lighting_depth")};
    ctx.opaque_scene =
        adopt_texture(GlResources::texture_name(m_render_registry, "lighting_opaque_color"));
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    ctx.motion_vectors = GlResources::legacy_texture(
        m_render_registry, "gbuffer_motion", m_gbuffer_pass->gbuffer().motion_vector_texture);
    return ctx;
}

// The glass-OIT pass contract: the prepared view/projection, camera, output and
// internal extents, shared pane/fullscreen geometry, opaque color, lit-scene
// resolve target, and registry-owned lighting depth attachment. The OIT MRT and
// its accumulation textures remain pass-owned and therefore do not enter ctx.
RenderContext RenderPipeline::make_glass_oit_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.camera = &camera;
    ctx.view = m_frame_prepared.view;
    ctx.projection = m_frame_prepared.projection;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width;
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.screen_quad_vao = m_screen_quad_vao;
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    ctx.opaque_scene =
        adopt_texture(GlResources::texture_name(m_render_registry, "lighting_opaque_color"));
    // Registry-owned renderbuffer handle; the extracted body deliberately keeps
    // the existing attachment call byte-for-byte rather than changing GL behavior.
    ctx.lit_scene_depth =
        RenderbufferHandle{GlResources::depth_name(m_render_registry, "lighting_depth")};
    ctx.transparency = m_transparency;
    ctx.prev_view_proj = m_prev_view_proj;
    if (ctx.transparency) {
        ctx.motion_vectors = GlResources::legacy_texture(
            m_render_registry, "gbuffer_motion", m_gbuffer_pass->gbuffer().motion_vector_texture);
        ctx.gbuffer_depth = GlResources::legacy_texture(
            m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    }
    return ctx;
}

// The froxel pass contract: quality, camera/output extent, sun and ambient
// lighting, plus the registry-owned shadow depth/tint arrays and the cascade
// matrices/splits. Both froxel volumes remain pass-owned and stay out of ctx.
RenderContext RenderPipeline::make_froxel_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.registry = &m_render_registry;
    ctx.volumetric_quality = drawn_volumetric_quality();
    ctx.sun = m_sun;
    ctx.sky_ambient_color = m_skyAmbientColor;
    const ShadowMap& shadow_map = m_shadow_pass->shadow_map();
    if (shadow_map.cascade_splits.size() >= 5) {
        ctx.cascade_splits = glm::vec4(shadow_map.cascade_splits[1],
                                       shadow_map.cascade_splits[2],
                                       shadow_map.cascade_splits[3],
                                       shadow_map.cascade_splits[4]);
    }
    ctx.light_space_matrices = &shadow_map.light_space_matrices;
    return ctx;
}

// The waterfall pass contract: prepared camera matrices/time, sun lighting,
// internal lit-scene target, and the one-way live-water world mirror. The
// shader, site cache, and baked geometry remain pass-owned and stay out of ctx.
RenderContext RenderPipeline::make_waterfall_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.camera = &camera;
    ctx.view = m_frame_prepared.view;
    ctx.projection = m_frame_prepared.projection;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width;
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.time_seconds = m_wall_clock_time;
    ctx.sun = m_sun;
    ctx.world_system = m_frame_prepared.world_system;
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    return ctx;
}

// The luminance-meter pass contract: the resolved lighting color texture. The
// reduction program, SSBO, and asynchronous readback ring remain pass-owned.
RenderContext RenderPipeline::make_luminance_meter_context() {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.registry = &m_render_registry;
    ctx.fullscreen.scene = m_render_registry.lit_scene();
    return ctx;
}

// build the GBuffer pass contract — frame state only; the
// live-terrain submit callback, far-LOD, root path, static-model UV lane and
// tree-impostor bundle travel through GBufferPassInput (built at the call site).
RenderContext RenderPipeline::make_gbuffer_context(const Camera& camera,
                                                   const glm::vec4 frustum_planes[6]) {
    RenderContext ctx;
    ctx.season_phase = m_seasonPhase;
    ctx.surface_weather = &m_surfaceWeather;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.temporal_resolve = m_taau_enabled;
    ctx.lod_crossfade_all = m_lod_crossfade_all;
    ctx.frame_index = m_far_world_frame;
    ctx.lod_view = LodView::FromProjection(static_cast<float>(m_screen_height),
                                           m_frame_prepared.projection[1][1],
                                           m_lod_policy,
                                           m_gbuffer_pass->aiming_down_sights());
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.time_seconds = m_wall_clock_time;
    ctx.world_tick = m_celestialTick;
    ctx.taau_jitter_ndc = m_taau_jitter_ndc;
    ctx.prev_view_proj = m_prev_view_proj;
    ctx.prev_time = m_prev_time;
    ctx.terrain_roughness_valid = m_terrainRoughnessValid;
    ctx.skinned_albedo_layer = m_skinnedAlbedoLayer;
    ctx.skinned_normal_layer = m_skinnedNormalLayer;
    ctx.frustum_planes = frustum_planes;
    ctx.isolation = &m_isolation_config;
    ctx.material_lut =
        GlResources::legacy_texture(m_render_registry, "material_lut", m_materialLUT);
    ctx.terrain_textures = GlResources::legacy_texture(
        m_render_registry, "terrain_texture_array", m_terrainTextureArray);
    ctx.terrain_normals = GlResources::legacy_texture(
        m_render_registry, "terrain_normal_array", m_terrainNormalArray);
    ctx.terrain_roughness = GlResources::legacy_texture(
        m_render_registry, "terrain_roughness_array", m_terrainRoughnessArray);
    ctx.skinned_textures = GlResources::legacy_texture(
        m_render_registry, "skinned_texture_array", m_skinnedTextureArray);
    return ctx;
}

SubmitTerrainChunksFn RenderPipeline::make_terrain_submitter(bool record_coverage) {
    return [this, record_coverage](const glm::vec4(&frustum_planes)[6]) -> TerrainSubmitStats {
        auto& visible_chunks = m_visible_chunk_scratch;
        visible_chunks.clear();
        m_hierarchicalCuller.CullHierarchical(frustum_planes, visible_chunks);
        std::size_t draws = 0;
        std::size_t indices = 0;
        if (record_coverage && m_terrain_coverage_enabled && !m_far_world_paired) {
            m_terrain_coverage_live_submit_observed = true;
            m_terrain_coverage_visible.clear();
            for (const auto* chunk : visible_chunks)
                m_terrain_coverage_visible.insert(chunk->id);
        }
        draw_chunks_mdi(visible_chunks, draws, indices);
        return TerrainSubmitStats{visible_chunks.size(), draws, indices};
    };
}

// SSAO parity gate. For a MECHANICAL conversion (the GL
// sequence is a verbatim copy, only operands changed pipeline.X -> ctx.X) the sole
// risk is make_ssao_context mis-mapping a field, so we (1) assert every ctx field
// equals its raw pipeline source — the independent mapping check — and (2) prove
// the seam is deterministic by running it twice and memcmp'ing the R16F readback of
// the pass-owned blur target, across ssao_quality 0..3 (legacy / GTAO / half-res).
bool RenderPipeline::capture_ssao_parity(const std::filesystem::path& out_dir,
                                         const Camera& camera) {
    if (m_screen_width > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
        m_screen_height > static_cast<u32>(std::numeric_limits<GLsizei>::max()))
        return false;
    const GLsizei w = static_cast<GLsizei>(m_screen_width);
    const GLsizei h = static_cast<GLsizei>(m_screen_height);
    std::size_t capture_bytes = 0;
    if (!CapturePixelBytes(w, h, 4, capture_bytes))
        return false;

    if (!Rhi::ParityTargets::clean()) {
        return false;
    }

    // The report retains the output dimensions. The blur attachment follows
    // the internal G-buffer extent, even at reduced render scale.
    const Rhi::Extent internal{m_internal_width, m_internal_height};
    if (internal.width > m_screen_width || internal.height > m_screen_height ||
        !CapturePixelBytes(static_cast<int>(internal.width),
                           static_cast<int>(internal.height),
                           sizeof(float),
                           capture_bytes))
        return false;
    RenderContext ctx = make_ssao_context(camera);
    // (1) Mapping check: ctx fields must equal the raw pipeline sources.
    bool mapping_ok = ctx.screen_width == m_screen_width && ctx.screen_height == m_screen_height &&
                      ctx.screen_quad_vao == m_screen_quad_vao &&
                      ctx.ssao_quality == m_ssao_quality &&
                      ctx.gbuffer_position.id == m_gbuffer_pass->gbuffer().position_texture &&
                      ctx.gbuffer_normal.id == m_gbuffer_pass->gbuffer().normal_texture;

    const auto render_ssao = [&]() {
        {
            PassGl::ScopedDebugMarker group("ssao");
            m_ssao_pass->execute_ssao(ctx);
        }
        {
            PassGl::ScopedDebugMarker group("ssao_blur");
            m_ssao_pass->execute_blur(ctx);
        }
    };
    bool determinism_ok = true;
    std::vector<float> b1(capture_bytes / sizeof(float)), b2(b1.size());
    {
        Rhi::ParityTargets targets(m_render_registry);
        const auto blur = m_render_registry.fbo("ssao_blur_fbo");
        if (!blur)
            return false;
        for (int q = 0; q <= 3; ++q) {
            ctx.ssao_quality = q;
            render_ssao();
            if (!targets.read_ao(blur, internal, b1))
                return false;
            render_ssao();
            if (!targets.read_ao(blur, internal, b2))
                return false;
            if (b1 != b2) {
                determinism_ok = false;
            }
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const bool ok = mapping_ok && determinism_ok && !ec && Rhi::ParityTargets::clean();
    std::ofstream f(out_dir / "ssao_parity.txt", std::ios::trunc);
    if (f) {
        f << "ssao_parity: " << (ok ? "PASS" : "FAIL") << " mapping_ok=" << mapping_ok
          << " determinism_ok=" << determinism_ok << " (" << w << "x" << h << ", quality 0..3)\n";
    }
    const bool report_written = CloseCaptureFile(f);
    return report_written && ok;
}

void RenderPipeline::enable_far_world_session(JobSystem& jobs, const FarSessionHost& host) {
    if (!m_far_session && host.context && host.ready && host.attach && host.prepare && host.fence) {
        m_far_session = std::make_unique<FarSessionState>(jobs, host);
        m_far_ladder_binding.enabled = true;
    }
}

void RenderPipeline::resume_far_world_readers() {
    if (m_far_session && m_far_session->controller) {
        const auto& host = m_far_session->host;
        host.fence(host.context, false);
        m_far_session->paused = false;
    }
}

void RenderPipeline::prepare_far_world_session(Systems::SHIELD_WorldSystem& world_system,
                                               const Camera& camera,
                                               UploadPresentation presentation) {
    if (!m_far_session || m_far_world_preview || m_offscreen_target_active || m_far_world_paired ||
        !m_far_world_submission ||
        m_far_world->Selection(FarWorldPurpose::World).requested != FarWorldMode::Ladder)
        return;
    auto& state = *m_far_session;
    if (state.paused || !state.host.ready(state.host.context, world_system))
        return;
    if (!state.controller) {
        if (state.attempted || world_system.pending_publication_chunks() != 0 ||
            !world_system.get_streaming_telemetry_stats().quiescent())
            return;
        state.attempted = true;
        m_far_ladder_binding.attempted = true;
        m_far_ladder_binding.epoch = m_far_world_epoch;
        const auto caves = m_far_world->CavePolicy(FarWorldPurpose::World).requested;
        if (!caves) {
            m_far_ladder_binding.Refuse(FarWorldRefusal::InvalidCavePolicy,
                                        "Requested cave policy is unavailable.");
            return;
        }
        const World::FarWorldAuthorityProducer::FrozenPolicy policy{
            World::WorldFarVolumeIdentity(world_system,
                                          *caves,
                                          World::FarVolumeNumericProfile::RawFloat,
                                          world_system.debug_water_sim_resolution()),
            *caves,
            World::FarVolumeNumericProfile::RawFloat,
            world_system.debug_water_sim_resolution()};
        const auto limits = FarWorldSessionLimits([](const void*) noexcept {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        });
        auto controller = std::make_unique<FarWorldSessionController>(*m_far_world);
        const auto configured =
            controller->Configure(state.jobs, m_far_world_epoch, policy, limits);
        std::string error;
        std::shared_ptr<World::FarWorldAuthorityProducer> producer;
        std::shared_ptr<const Systems::SHIELD_WorldSystem> world;
        const auto refusal = FarLadderBindingRefusal(configured, [&] {
            return state.host.attach(
                state.host.context, controller->SourceConfig(), error, producer, world);
        });
        if (refusal != FarWorldRefusal::None) {
            if (refusal == FarWorldRefusal::HostAttachFailed && error.empty())
                error = "Host could not provide the authority source.";
            m_far_ladder_binding.Refuse(refusal, error);
            LUMINUMBRA_CORE_WARN(
                "Far ladder binding refused: {} {}", FarWorldRefusalName(refusal), error);
            return;
        }
        const auto attached = controller->Attach(producer, world);
        if (attached != FarWorldRefusal::None) {
            m_far_ladder_binding.Refuse(attached, "Configured source attachment refused.");
            LUMINUMBRA_CORE_WARN("Far ladder binding refused: {}", FarWorldRefusalName(attached));
            return;
        }
        state.controller = std::move(controller);
        m_far_ladder_binding.attached = true;
    }
    // Upload retries share the held frame's pump. Normal entry already has
    // the spawn camera and waits for the horizon. Benchmarks select their
    // starting pose later, including after reload actions, so defer only
    // their capture until that point.
    if (presentation == UploadPresentation::Settled && state.pumped_while_settling)
        return;
    const bool benchmark_warmup = state.host.benchmark_warmup && state.host.benchmark_warmup();
    if (presentation == UploadPresentation::Loading && state.defer_loading_warmup())
        return;

    // Preparation runs even while effective selection is still Legacy. Refresh
    // saved authority through the session, but delegate every capture pump to the
    // controller. Workers finish before any new source image copies live data.
    bool stream_wait_requested = false;
    if (!state.host.prepare(state.host.context, stream_wait_requested))
        return;
    if (World::ComputeFarWantedSet(camera.Position.x, camera.Position.z, state.wanted) !=
        World::FarWantedError::None)
        return;
    const bool wanted_changed = state.wanted != state.previous;
    // The controller can queue a successor in any phase. Fence only when the
    // producer actually starts copying published data. Keep the older eager
    // boundary as a comparison, including its coalesced readiness requests.
    const bool copy_only = PerformanceLevers().Enabled(PerfLever::FarCopyWait);
    const auto drain = [&] {
        const auto begin = std::chrono::steady_clock::now();
        world_system.quiesce_streaming_jobs_for_save();
        state.wait_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                .count();
    };
    if (!copy_only && state.stream_wait.Take(state.controller->phase(),
                                             stream_wait_requested || wanted_changed,
                                             PerformanceLevers().Enabled(PerfLever::FarWaitPrune)))
        drain();
    if (wanted_changed && state.controller->Request(state.wanted))
        state.previous = state.wanted;
    const bool warmup = presentation == UploadPresentation::Loading || benchmark_warmup;
    const auto pump_begin = std::chrono::steady_clock::now();
    state.controller->Pump(m_far_world_frame + 1, warmup, [&] {
        if (copy_only)
            drain();
    });
    // Keep the benchmark's wait and pump intervals disjoint.
    state.pump_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pump_begin)
            .count() -
        (copy_only ? state.wait_ms : 0.0);
    state.pumped_while_settling = presentation == UploadPresentation::Settled;
}

void RenderPipeline::attach_farlod_job_system(JobSystem* job_system) {
    if (m_gbuffer_pass)
        m_gbuffer_pass->attach_mesh_jobs(job_system);
    if (m_foliage_pass)
        m_foliage_pass->attach_job_system(job_system);
    if (m_farlod) {
        m_farlod->attach_job_system(job_system);
    }
}

void RenderPipeline::set_far_world_mode(FarWorldMode requested) {
    m_far_world->SetRequested(requested);
    reset_view_history(HistoryReset::CameraCut);
}

FarWorldCavePolicy
RenderPipeline::set_far_world_cave_policy(std::optional<World::FarCaveMode> requested) {
    // The renderer validates owner-thread/re-entry state, as for set_far_world_mode.
    m_far_world->SetRequestedCavePolicy(requested);
    return m_far_world->CavePolicy(FarWorldPurpose::World);
}

void RenderPipeline::wait_for_accepted_far_tile_writes() {
    m_far_world->WaitForAcceptedCacheWrites();
    if (m_farlod)
        m_farlod->wait_for_accepted_cache_writes();
}

void RenderPipeline::wait_for_world_readers() {
    // Pause only; a failed open resumes the same retained capture and target.
    if (m_far_session && m_far_session->controller) {
        m_far_session->paused = true;
        const auto& host = m_far_session->host;
        host.fence(host.context, true);
    }
    // Volume renderers own immutable authority; legacy builds/writers borrow the live world.
    m_far_world->WaitForAcceptedCacheWrites();
    if (m_farlod)
        m_farlod->wait_for_world_readers();
}

void RenderPipeline::prepare_world_swap() {
    if (m_far_session) {
        m_far_session->controller.reset();
        m_far_session->previous.clear();
        m_far_session->stream_wait = {};
        m_far_session->attempted = false;
        m_far_session->pumped_while_settling = false;
        m_far_ladder_binding = {};
        m_far_ladder_binding.enabled = true;
        m_far_session->paused = false;
    }
    m_far_world->PrepareWorldSwap();
    if (m_farlod) {
        m_farlod->prepare_world_swap();
    }
    m_waterfall_pass->destroy_geometry();
    m_capture_waterfall_geometry = false;
    m_particle_pass->clear_waterfall_spray();
    ++m_far_world_epoch;
    m_frame_prepared.valid = false;
    reset_view_history(HistoryReset::WorldSwap);
    // The drain retains resident meshes; keep their inventory until rebind or shutdown.
}

void RenderPipeline::set_far_lod_preview_anchor(const glm::vec3& center, float inner_radius_m) {
    m_far_world_preview = true;
    if (m_farlod) {
        m_farlod->set_preview_anchor(center, inner_radius_m);
    }
}

void RenderPipeline::clear_far_lod_preview_anchor() {
    m_far_world_preview = false;
    if (m_farlod) {
        m_farlod->clear_preview_anchor();
    }
}

RenderPipeline::RuntimeRenderStats RenderPipeline::get_runtime_render_stats() const {
    RuntimeRenderStats stats;
    stats.started = m_started;
    stats.terrain_gpu_chunks = m_chunk_render_data.size();
    stats.water_gpu_chunks = m_water_render_data.size();
    stats.free_terrain_slots = m_free_chunk_render_slots.size();
    stats.free_water_slots = m_free_water_render_slots.size();

    auto add_chunk_capacity = [](const ChunkRenderData& data, size_t& vertices, size_t& indices) {
        vertices += data.vertex_capacity;
        indices += data.index_capacity;
    };
    auto add_water_capacity = [](const WaterRenderData& data, size_t& vertices, size_t& indices) {
        vertices += data.vertex_capacity;
        indices += data.index_capacity;
    };

    for (const auto& [id, data] : m_chunk_render_data) {
        (void)id;
        add_chunk_capacity(data, stats.terrain_vertex_capacity, stats.terrain_index_capacity);
    }
    for (const auto& data : m_free_chunk_render_slots) {
        add_chunk_capacity(data, stats.terrain_vertex_capacity, stats.terrain_index_capacity);
    }
    for (const auto& [id, data] : m_water_render_data) {
        (void)id;
        add_water_capacity(data, stats.water_vertex_capacity, stats.water_index_capacity);
    }
    for (const auto& data : m_free_water_render_slots) {
        add_water_capacity(data, stats.water_vertex_capacity, stats.water_index_capacity);
    }

    TextureDesc model_array;
    model_array.width = kStaticModelTextureResolution;
    model_array.height = kStaticModelTextureResolution;
    model_array.layers = kStaticModelTextureLayers;
    model_array.internal_format = GL_RGBA8;
    for (const GLuint texture :
         {m_staticModelTextureArray, m_staticModelNormalArray, m_staticModelSurfaceArray}) {
        if (texture) {
            stats.static_model_texture_bytes +=
                RenderResourceRegistry::texture_allocation_bytes(model_array, 10);
        }
    }
    stats.tree_impostor_texture_bytes = m_treeAtlasPlan.bytes();
    stats.estimated_vram_bytes = m_render_registry.allocated_bytes();
    stats.texture_pool = texture_pool_meter();

    stats.geometry_shader_ok =
        m_gbuffer_pass->geometry_shader() && m_gbuffer_pass->geometry_shader()->IsValid();
    stats.lighting_shader_ok = m_lighting_pass->shader() && m_lighting_pass->shader()->IsValid();
    stats.skybox_shader_ok = m_skybox_pass->shader() && m_skybox_pass->shader()->IsValid();
    stats.shadow_shader_ok = m_shadow_pass->shader() && m_shadow_pass->shader()->IsValid();
    stats.ssao_shader_ok =
        m_ssao_pass->ssao().ssaoShader && m_ssao_pass->ssao().ssaoShader->IsValid();
    stats.ssao_blur_shader_ok =
        m_ssao_pass->ssao().blurShader && m_ssao_pass->ssao().blurShader->IsValid();
    stats.water_shader_ok = m_water_pass->shader() && m_water_pass->shader()->IsValid();
    stats.instanced_static_mesh_shader_ok =
        m_gbuffer_pass->instanced_static_mesh_shader() &&
        m_gbuffer_pass->instanced_static_mesh_shader()->IsValid();
    stats.terrain_texture_array_ok = m_terrainTextureArray != 0;
    stats.material_lut_ok = m_materialLUT != 0;
    stats.terrain_texture_fallback_layers = m_terrain_texture_fallback_layers;

    return stats;
}

void RenderPipeline::enumerate_shaders(
    const std::function<void(const char*, Shader*)>& visit) const {
    //  (-2): THE shader roster — the single enumeration of every
    // live Shader the pipeline owns. Shader health, reload-all, the dev shader
    // panel, and the auto-reload watcher all consume THIS list, so the roster
    // cannot drift between consumers by construction. A null instance is still
    // visited (health reports "not initialized"; reload/panel skip it).
    visit("geometry", m_gbuffer_pass->geometry_shader().get());
    visit("geometry_ladder", m_gbuffer_pass->geometry_shader(FarWorldMode::Ladder).get());
    visit("lighting", m_lighting_pass->shader().get());
    visit("skybox", m_skybox_pass->shader().get());
    visit("shadow", m_shadow_pass->shader().get());
    if (m_shadow_pass->tree_casters_enabled() || m_gbuffer_pass->has_held_items()) {
        visit("shadow_caster", m_shadow_pass->caster_shader().get());
    }
    visit("ssao", m_ssao_pass->ssao().ssaoShader.get());
    visit("ssao_blur", m_ssao_pass->ssao().blurShader.get());
    visit("water", m_water_pass->shader().get());
    visit("instanced_static_mesh", m_gbuffer_pass->instanced_static_mesh_shader().get());
    visit("skinned_mesh", m_gbuffer_pass->skinned_mesh_shader().get());
    visit("instanced_static_mesh_ladder",
          m_gbuffer_pass->instanced_static_mesh_shader(FarWorldMode::Ladder).get());
    visit("skinned_mesh_ladder", m_gbuffer_pass->skinned_mesh_shader(FarWorldMode::Ladder).get());
    visit("weather_overlay", m_skybox_pass->weather_shader().get());
    if (m_particle_pass) {
        visit("particles", m_particle_pass->shader().get());
    } //
    if (m_foliage_pass) {
        visit("foliage", m_foliage_pass->shader().get());
    } //
    visit("post", m_post_pass->shader());
    visit("aerial_perspective", m_aerial_pass->shader().get()); //
    // the pipeline-owned post shaders, previously UNMONITORED by health.
    visit("god_rays", m_god_rays_pass->shader().get());
    visit("cloud_composite", m_cloud_composite_shader.get());
    visit("waterfall", m_waterfall_pass->shader().get());
    // the lightning overlay (built by prewarm during world entry, otherwise on the first
    // strike). A failed build stays here as an invalid program so reload can recover it.
    if (m_lighting_pass->lightning_overlay_shader()) {
        visit("lightning_overlay", m_lighting_pass->lightning_overlay_shader().get());
    }
    // the WBOIT glass chain (built by prewarm during world entry, otherwise lazily:
    // null until glass first appears; health reports "not initialized" until then).
    if (m_glass_oit_pass->accum_shader()) {
        visit("glass_oit", m_glass_oit_pass->accum_shader().get());
    }
    if (m_glass_oit_pass->resolve_shader()) {
        visit("glass_oit_resolve", m_glass_oit_pass->resolve_shader().get());
    }
}

void RenderPipeline::enumerate_layout_rejections(
    const std::function<void(const char*, const std::string&)>& visit) const {
    // A layout-rejected program is deleted, so it is absent from enumerate_shaders; its
    // pass keeps the reason until a rebuild succeeds or the pass shuts down.
    if (!m_lighting_pass->lightning_overlay_rejection().empty()) {
        visit("lightning_overlay", m_lighting_pass->lightning_overlay_rejection());
    }
    if (!m_glass_oit_pass->accum_rejection().empty()) {
        visit("glass_oit", m_glass_oit_pass->accum_rejection());
    }
    if (!m_glass_oit_pass->resolve_rejection().empty()) {
        visit("glass_oit_resolve", m_glass_oit_pass->resolve_rejection());
    }
}

std::vector<RenderPipeline::ShaderHealthEntry> RenderPipeline::get_shader_health() const {
    std::vector<ShaderHealthEntry> health;
    enumerate_shaders([&health](const char* name, Shader* shader) {
        ShaderHealthEntry entry;
        entry.name = name;
        entry.ok = shader && shader->IsValid();
        if (shader && !shader->Diagnostic().empty()) {
            entry.diagnostic = shader->Diagnostic();
        } else if (!shader) {
            entry.diagnostic = "not initialized";
        }
        health.push_back(std::move(entry));
    });
    enumerate_layout_rejections([&health](const char* name, const std::string& reason) {
        ShaderHealthEntry entry;
        entry.name = name;
        entry.ok = false;
        entry.diagnostic = reason;
        health.push_back(std::move(entry));
    });
    return health;
}

bool RenderPipeline::reload_shader(const char* name, Shader* shader) {
    if (!shader)
        return false;
    const bool succeeded = shader->Reload();
    m_shadow_pass->on_shader_reload(name, succeeded);
    return succeeded;
}

RenderPipeline::ShaderReloadReport RenderPipeline::reload_all_shaders() {
    //  (-1, the crawl): hot-reload every roster shader from
    // res/shaders/. Per-shader rollback safety is Shader::Reload's contract — a
    // broken edit keeps any previous good program. Without a usable program the shader
    // is rejected; both cases land in `failures` with a diagnostic. Render-only; never world_hash.
    ShaderReloadReport report;
    // A glass program rejected by layout validation is deleted and so absent from the
    // roster; rebuild it first so the roster pass below reports on it like any other.
    RenderContext glass_ctx;
    glass_ctx.frozen_replay = m_far_world_paired;
    m_glass_oit_pass->reload_missing_shaders(glass_ctx, m_root_path);
    // The lightning overlay is latched after a layout rejection; an explicit reload is
    // the one thing that clears the latch and tries the build again.
    m_lighting_pass->reload_rejected_lightning_overlay(glass_ctx);
    enumerate_shaders([this, &report](const char* name, Shader* shader) {
        if (!shader)
            return;
        ++report.attempted;
        if (reload_shader(name, shader)) {
            ++report.reloaded;
        } else {
            if (shader->IsValid()) {
                ++report.kept;
            } else {
                ++report.rejected;
            }
            report.failures.push_back(std::string(name) + ": " + shader->Diagnostic());
        }
    });
    // A rebuilt program that compiled but failed layout validation was deleted again, so
    // the roster pass above never saw it; report it instead of looking successful.
    enumerate_layout_rejections([&report](const char* name, const std::string& reason) {
        report.add_failure(name, reason);
    });
    LUMINUMBRA_CORE_INFO(
        "Shader reload-all: {} attempted, {} swapped, {} kept prior program, {} rejected{}",
        report.attempted,
        report.reloaded,
        report.kept,
        report.rejected,
        report.failures.empty() ? "" : " (see failures)");
    for (const std::string& failure : report.failures) {
        LUMINUMBRA_CORE_WARN("  shader reload failed: {}", failure);
    }
    return report;
}

RenderPipeline::RenderResourceRegistryStats RenderPipeline::get_resource_registry_stats() const {
    RenderResourceRegistryStats stats;
    auto count = [](GLuint id) -> size_t {
        return id != 0 ? 1u : 0u;
    };

    stats.framebuffers += count(m_lighting_pass->lighting_fbo().fbo_id);
    stats.framebuffers += count(m_gbuffer_pass->gbuffer().fbo_id);
    stats.framebuffers += count(m_shadow_pass->shadow_map().fbo_id);
    stats.framebuffers += count(m_ssao_pass->ssao().fbo);
    stats.framebuffers += count(m_ssao_pass->ssao().blurFBO);
    stats.framebuffers += count(m_water_pass->caustics_fbo());

    stats.textures += count(m_lighting_pass->lighting_fbo().color_texture);
    stats.textures += count(m_lighting_pass->lighting_fbo().opaque_color_texture);
    stats.textures += count(m_gbuffer_pass->gbuffer().position_texture);
    stats.textures += count(m_gbuffer_pass->gbuffer().normal_texture);
    stats.textures += count(m_gbuffer_pass->gbuffer().albedo_texture);
    stats.textures += count(m_gbuffer_pass->gbuffer().material_texture);
    stats.textures += count(m_gbuffer_pass->gbuffer().depth_texture);
    stats.textures += count(m_shadow_pass->shadow_map().depth_texture_array);
    stats.textures += count(m_ssao_pass->ssao().ssaoColorBuffer);
    stats.textures += count(m_ssao_pass->ssao().ssaoColorBufferBlur);
    stats.textures += count(m_ssao_pass->ssao().noiseTexture);
    stats.textures += count(m_terrainTextureArray);
    stats.textures += count(m_terrainNormalArray);
    stats.textures += count(m_terrainRoughnessArray);
    stats.textures += m_gbuffer_pass->texture_residency().textures;
    stats.textures += count(m_skinnedTextureArray);
    stats.textures += count(m_staticModelTextureArray);
    stats.textures += count(m_staticModelNormalArray);
    stats.textures += count(m_staticModelSurfaceArray);
    stats.textures += m_render_registry.valid(m_treeImpostorImages.albedo) ? 1u : 0u;
    stats.textures += m_render_registry.valid(m_treeImpostorImages.normal) ? 1u : 0u;
    for (const auto& images : m_treeVariantImages) {
        stats.textures += m_render_registry.valid(images.albedo) ? 1u : 0u;
        stats.textures += m_render_registry.valid(images.normal) ? 1u : 0u;
    }
    stats.textures += count(m_materialLUT);
    stats.textures += count(GlResources::name(m_render_registry, m_post_pass->lut()));
    stats.textures += count(m_lighting_pass->environment_brdf_texture());
    stats.textures += count(m_water_pass->flat_normal_texture());
    stats.textures += count(m_water_pass->neutral_flow_texture());
    stats.textures += count(m_water_pass->black_fallback_texture());
    stats.textures += count(m_water_pass->underwater_texture());
    stats.textures += count(m_water_pass->caustics_texture());
    //  the three Hillaire scattering LUTs (transmittance / multi-scatter
    // / sky-view). RGB16F GL textures, debug-labelled, released in
    // cleanup_gpu_resources -> SkyAtmosphereLut::destroy so the
    // empty-after-shutdown invariant holds.
    stats.textures += count(m_sky_lut.transmittance_texture());
    stats.textures += count(m_sky_lut.multiscatter_texture());
    stats.textures += count(m_sky_lut.sky_view_texture());

    stats.renderbuffers += count(m_lighting_pass->lighting_fbo().depth_texture);
    stats.buffers += count(m_screen_quad_vbo);
    stats.buffers += m_skybox_pass->mesh().vertices ? 1u : 0u;
    stats.buffers += count(m_gbuffer_pass->instance_matrix_vbo());
    stats.buffers += count(m_gbuffer_pass->joint_palette_ssbo());
    const auto history = history_storage();
    stats.buffers += history.palette_bytes != 0 ? 1u : 0u;
    stats.textures += static_cast<std::size_t>(history.targets);
    stats.vertex_arrays += count(m_screen_quad_vao);
    stats.vertex_arrays += m_skybox_pass->mesh().geometry ? 1u : 0u;
    //  particle pass VAO + persistent-mapped instance ring buffers.
    // Released in cleanup_gpu_resources -> ParticlePass::destroy_buffers, so
    // they count 0 after shutdown (empty-after-shutdown invariant holds).
    if (m_particle_pass) {
        stats.vertex_arrays += count(m_particle_pass->vao());
        for (std::size_t ring = 0; ring < ParticlePass::kRingFrames; ++ring) {
            stats.buffers += count(m_particle_pass->instance_buffer(ring));
            stats.buffers += count(m_particle_pass->history_buffer(ring));
        }
    }
    //  foliage pass VAO + persistent-mapped scatter ring buffers (same
    // shutdown-release invariant as the particle pool above).
    if (m_foliage_pass) {
        stats.vertex_arrays += count(m_foliage_pass->vao());
        for (std::size_t ring = 0; ring < FoliagePass::kRingFrames; ++ring) {
            stats.buffers += count(m_foliage_pass->instance_buffer(ring));
        }
    }

    auto count_chunk_slot = [&stats](const ChunkRenderData& data) {
        stats.vertex_arrays += data.vao_id != 0 ? 1u : 0u;
        stats.buffers += data.vbo_id != 0 ? 1u : 0u;
        stats.buffers += data.ebo_id != 0 ? 1u : 0u;
    };
    auto count_water_slot = [&stats](const WaterRenderData& data) {
        stats.vertex_arrays += data.vao_id != 0 ? 1u : 0u;
        stats.buffers += data.vbo_id != 0 ? 1u : 0u;
        stats.buffers += data.ebo_id != 0 ? 1u : 0u;
    };

    stats.terrain_slots = m_chunk_render_data.size() + m_free_chunk_render_slots.size();
    stats.water_slots = m_water_render_data.size() + m_free_water_render_slots.size();
    for (const auto& [id, data] : m_chunk_render_data) {
        (void)id;
        count_chunk_slot(data);
    }
    for (const auto& data : m_free_chunk_render_slots) {
        count_chunk_slot(data);
    }

    // live terrain geometry is now backed by the shared pool's blocks
    // (each block: 1 VAO + vertex VBO + index EBO) plus the terrain MDI ring
    // (indirect command buffer + origin buffer per ring slot), rather than a
    // VAO/VBO/EBO per chunk. Count those here so the resource registry remains
    // accurate (debug-labelled, and empty after shutdown -- the pool/MDI buffers
    // are released in cleanup_gpu_resources).
    for (const ChunkGeometryPool::Block& block : m_chunk_geometry_pool.blocks()) {
        if (block.geometry) {
            ++stats.vertex_arrays;
            stats.buffers += 2;
        }
    }
    stats.buffers += m_mdi_stream.buffer_count();
    for (const auto& [id, data] : m_water_render_data) {
        (void)id;
        count_water_slot(data);
    }
    for (const auto& data : m_free_water_render_slots) {
        count_water_slot(data);
    }

    // Far-LOD region meshes (one VAO + VBO/EBO per resident region, ).
    stats.vertex_arrays += m_legacy_far_vertex_arrays;
    stats.buffers += m_legacy_far_vertex_arrays * 2u;

    for (const ShaderHealthEntry& shader : get_shader_health()) {
        if (shader.ok) {
            stats.shader_programs++;
        }
    }

    // GPU timer query objects are intentionally not counted here: the
    // resource-registry contract enumerates framebuffer/texture/renderbuffer/
    // buffer/vertex_array/shader_program types only, and timestamp queries are
    // transient profiling objects with no backing storage. They still receive
    // debug labels once created and are deleted in cleanup_gpu_resources, so
    // the empty-after-shutdown contract holds.

    const size_t total_resources = stats.framebuffers + stats.textures + stats.renderbuffers +
                                   stats.buffers + stats.vertex_arrays + stats.shader_programs +
                                   stats.terrain_slots + stats.water_slots;
    stats.empty_after_shutdown = !m_started && total_resources == 0u;
    return stats;
}

RenderPipeline::RenderHealthSnapshot
RenderPipeline::get_render_health_snapshot(bool drain_gl_errors) const {
    RenderHealthSnapshot snapshot;
    snapshot.runtime = get_runtime_render_stats();
    snapshot.resources = get_resource_registry_stats();
    snapshot.shaders = get_shader_health();
    snapshot.passes = m_render_pass_metadata.passes();
    snapshot.started = m_started;

    auto fail = [&snapshot](std::string message) {
        snapshot.failures.push_back(std::move(message));
    };

    if (drain_gl_errors) {
        constexpr size_t kMaxDrainedGlErrors = 256;
        for (size_t drained = 0; drained < kMaxDrainedGlErrors; ++drained) {
            const GLenum error = glGetError();
            if (error == GL_NO_ERROR) {
                break;
            }
            ++snapshot.gl_debug_errors;
        }
        if (snapshot.gl_debug_errors == kMaxDrainedGlErrors) {
            fail("GL error drain reached the safety limit");
        }
    }

    if (snapshot.gl_debug_errors != 0u) {
        fail("GL debug error count is non-zero");
    }

    if (m_started) {
        if (m_screen_width == 0u || m_screen_height == 0u) {
            fail("render target dimensions are not initialized");
        }
        if (!snapshot.runtime.terrain_texture_array_ok) {
            fail("terrain texture array is not initialized");
        }
        if (!snapshot.runtime.material_lut_ok) {
            fail("material LUT is not initialized");
        }
        if (snapshot.runtime.terrain_texture_fallback_layers != 0u) {
            fail("terrain texture array used fallback layers");
        }

        for (const ShaderHealthEntry& shader : snapshot.shaders) {
            if (!shader.ok) {
                fail("shader health failed: " + shader.name);
            }
        }

        const std::array<const char*, 8> required_passes = {
            "shadow",
            "gbuffer",
            "ssao",
            "ssao_blur",
            "lighting",
            "water",
            "skybox",
            "final_blit",
        };
        for (const char* required_pass : required_passes) {
            const bool found = std::any_of(snapshot.passes.begin(),
                                           snapshot.passes.end(),
                                           [required_pass](const RenderPassMetadata& pass) {
                                               return pass.name == required_pass;
                                           });
            if (!found) {
                fail(std::string("missing render pass metadata: ") + required_pass);
            }
        }

        // the declarative frame graph must stay a faithful mirror of
        // render_frame's real dispatch order. ALWAYS assert the declaration is internally
        // consistent (no read-before-write; the god-rays latest-opaque-snapshot edge resolves);
        // and once a frame has actually dispatched, assert the graph's schedule EQUALS the real
        // emitted stage trace -- so the declaration can never silently drift from the shipping
        // sequence (a stage added/moved/removed in render_frame without updating the graph fails
        // here). Pure CPU; render-neutral; never hashed.
        {
            const Rendering::RenderGraph frame_graph = Rendering::BuildLuminumbraFrameGraph(
                m_gbuffer_pass->gbuffer().authored_texture != 0);
            for (const std::string& violation : frame_graph.validate()) {
                fail("frame graph declaration inconsistent: " + violation);
            }
            if (!m_frame_stage_trace.empty() && frame_graph.schedule() != m_frame_stage_trace) {
                fail("frame graph schedule drifted from render_frame dispatch order");
            }
            //   ( execution migration): the graph now DRIVES the
            // passes, so every declared node must map to an executor table entry —
            // a missing mapping would silently skip a stage. (The inverse, a table
            // entry not in the graph, can never dispatch and the trace equality
            // above catches the hole it would leave.)
            for (const std::string& node : frame_graph.schedule()) {
                bool mapped = false;
                for (const auto& entry : stage_executor_table()) {
                    if (entry.first == node) {
                        mapped = true;
                        break;
                    }
                }
                if (!mapped) {
                    fail("frame-graph node has no executor table entry: " + node);
                }
            }
        }

        if (snapshot.resources.framebuffers == 0u) {
            fail("resource registry has no framebuffers while started");
        }
        if (snapshot.resources.textures == 0u) {
            fail("resource registry has no textures while started");
        }
        if (snapshot.resources.shader_programs == 0u) {
            fail("resource registry has no shader programs while started");
        }
    } else if (!snapshot.resources.empty_after_shutdown) {
        fail("resource registry is not empty after shutdown");
    }

    snapshot.passed = snapshot.failures.empty();
    return snapshot;
}

void RenderPipeline::refresh_render_pass_metadata() {
    m_render_pass_metadata.Refresh(
        m_screen_width,
        m_screen_height,
        m_shadow_pass->shadow_map().resolution,
        m_gbuffer_pass->gbuffer().authored_texture != 0,
        {m_last_render_pass_stats.shadow_draws,
         m_last_render_pass_stats.terrain_draws + m_last_render_pass_stats.far_region_draws +
             m_last_render_pass_stats.static_prop_draws -
             m_last_render_pass_stats.static_prop_glass_draws +
             m_last_render_pass_stats.skinned_draws + m_last_render_pass_stats.authored_draws,
         m_last_render_pass_stats.ssao_draws,
         m_last_render_pass_stats.ssao_blur_draws,
         m_last_render_pass_stats.lighting_draws,
         m_last_render_pass_stats.skybox_draws,
         m_last_render_pass_stats.water_draws,
         m_last_render_pass_stats.particle_draws,
         m_last_render_pass_stats.final_blits});
}

// Diagnostic metadata stays with the pass. The adapter consumes the writer
// only when an attached deferred capture requests individual commands.
void WriteTerrainIdentity(GBufferDiagnosticCapture*& capture,
                          const DiagnosticTerrainDraw& resident,
                          bool ladder) {
    if (resident.lod < 0 || resident.lod > 255) {
        // Coverage ends (the capture is marked failed); the remaining
        // draws of this and later buckets render without identities.
        capture->unsupported("terrain_resident_lod_unavailable");
        capture->clear_current_identity();
        capture = nullptr;
        return;
    }
    // Three signed coordinates, version, generation and separators fit in
    // 94 bytes. The table consumes the key synchronously.
    std::array<char, 94> key{};
    auto* end = key.data();
    const auto number = [&](auto value) {
        end = std::to_chars(end, key.data() + key.size(), value).ptr;
    };
    end = std::ranges::copy(std::string_view("terrain/"), end).out;
    number(resident.chunk[0]);
    *end++ = '/';
    number(resident.chunk[1]);
    *end++ = '/';
    number(resident.chunk[2]);
    end = std::ranges::copy(std::string_view("/version/"), end).out;
    number(resident.mesh_version);
    end = std::ranges::copy(std::string_view("/generation/"), end).out;
    number(resident.geometry_generation);
    const std::string_view mesh_key(key.data(), static_cast<std::size_t>(end - key.data()));
    capture->write_current({.mesh_path = {},
                            .shader_variant = ladder ? "terrain_mdi_ladder" : "terrain_mdi",
                            .chunk = {resident.chunk[0], resident.chunk[1], resident.chunk[2]},
                            .lod = static_cast<std::uint32_t>(resident.lod),
                            .ownership = DiagnosticOwnership::Live,
                            .pass = DiagnosticPass::GBuffer,
                            .provenance = DiagnosticProvenance::Unknown,
                            .generated_mesh = mesh_key});
    if (capture->refused()) {
        // A full identity table ends coverage: this command and every later
        // terrain command return to batched multi-draws without identities.
        capture->clear_current_identity();
        capture = nullptr;
    }
}

void RenderPipeline::draw_chunks_mdi(const std::vector<const ChunkCullEntry*>& visible_chunks,
                                     std::size_t& out_draws,
                                     std::size_t& out_indices) {
    // Replay restores scheduling, but its consumers still fence the actual storage.
    const bool diagnostic_replay = DebugViewPass::replaying();
    const auto saved_cursor = m_mdi_stream.cursor();
    ReplayRollback restore_cursor([this, diagnostic_replay, saved_cursor]() noexcept {
        if (diagnostic_replay) {
            m_mdi_stream.restore_cursor(saved_cursor);
        }
    });
    out_draws = 0;
    out_indices = 0;
    const std::size_t block_count = m_chunk_geometry_pool.block_count();
    if (visible_chunks.empty() || block_count == 0) {
        return;
    }

    // Bucket visible draws by pool block, laying out per-block contiguous runs
    // of commands in a single flat array. The chunk origin shares the same flat
    // index, and each command's baseInstance = its flat index, so the instanced
    // origin attribute (binding 1, divisor 1) fetches origins[baseInstance] for
    // that draw. This is portable to GL 4.3 (no gl_BaseInstance/gl_DrawID in the
    // shader required). One glMultiDrawElementsIndirect per block (per bucket).
    // The geometry pool bounds all bucket indices to kMaxBlocks (16).
    std::array<std::size_t, ChunkGeometryPool::kMaxBlocks> per_block_count{};
    for (const ChunkCullEntry* chunk : visible_chunks) {
        auto it = m_chunk_render_data.find(chunk->id);
        if (it == m_chunk_render_data.end())
            continue;
        const ChunkRenderData& rd = it->second;
        if (!m_chunk_geometry_pool.valid_allocation(rd.pool_handle, rd.element_count))
            continue;
        ++per_block_count[m_chunk_geometry_pool.allocation(rd.pool_handle).block_index];
    }
    std::array<std::size_t, ChunkGeometryPool::kMaxBlocks> block_offset{};
    std::size_t running = 0;
    for (std::size_t b = 0; b < block_count; ++b) {
        block_offset[b] = running;
        running += per_block_count[b];
    }
    if (running == 0) {
        return;
    }
    // Validate the pool-derived count before CPU or GPU allocation and narrowing.
    (void)TerrainStreamRing::capacity(running);

    auto* diagnostic_capture = GBufferDiagnosticCapture::Current();
    if (diagnostic_capture && !diagnostic_capture->deferred_attached()) {
        diagnostic_capture = nullptr; // The shared shadow submitter has no identity attachment.
    }
    // Capture staging is bounded by the registry's 65,536 resident records.
    // Normal rendering allocates no diagnostic staging.
    // A null array owner also avoids debug iterator-proxy allocation while disabled.
    std::unique_ptr<DiagnosticTerrainDraw[]> diagnostic_chunks;
    if (diagnostic_capture && running > 65536) {
        // Coverage ends here; the frame still renders through ordinary MDI.
        diagnostic_capture->unsupported("terrain_identity_draw_limit");
        diagnostic_capture->clear_current_identity();
        diagnostic_capture = nullptr;
    }
    if (diagnostic_capture) {
        diagnostic_chunks = std::make_unique<DiagnosticTerrainDraw[]>(running);
    }
    m_mdi_command_scratch.resize(running);
    m_mdi_origin_scratch.resize(running);
    m_mdi_resident_scratch.resize(running);

    auto write_cursor = block_offset;
    for (const ChunkCullEntry* chunk : visible_chunks) {
        auto it = m_chunk_render_data.find(chunk->id);
        if (it == m_chunk_render_data.end())
            continue;
        const ChunkRenderData& rd = it->second;
        if (!m_chunk_geometry_pool.valid_allocation(rd.pool_handle, rd.element_count))
            continue;
        const ChunkGeometryPool::Allocation& a = m_chunk_geometry_pool.allocation(rd.pool_handle);

        const std::size_t dst = write_cursor[a.block_index]++;
        m_mdi_resident_scratch[dst] = m_chunk_geometry_pool.allocation_handle(rd.pool_handle);
        DrawElementsIndirectCommand& cmd = m_mdi_command_scratch[dst];
        cmd.count = a.index_count;
        cmd.instanceCount = 1u;
        cmd.firstIndex = a.index_offset;
        cmd.baseVertex = a.vertex_offset;
        cmd.baseInstance = static_cast<u32>(dst); // origins[baseInstance]
        if (diagnostic_capture) {
            diagnostic_chunks[dst] = {.chunk = {chunk->coords.x, chunk->coords.y, chunk->coords.z},
                                      .lod = rd.diagnostic_lod,
                                      .mesh_version = rd.mesh_version,
                                      .geometry_generation = a.geometry_generation};
        }

        const glm::ivec3 cc = chunk->coords;
        m_mdi_origin_scratch[dst] = glm::vec4(static_cast<float>(cc.x * CHUNK_SIZE_X),
                                              static_cast<float>(cc.y * CHUNK_SIZE_Y),
                                              static_cast<float>(cc.z * CHUNK_SIZE_Z),
                                              0.0f);

        out_indices += a.index_count;
    }
    out_draws = running;

    static_assert(TerrainStreamRing::kSubmissionsPerFrame == ShadowMap::CASCADE_COUNT + 1);
    m_mdi_stream.submit(m_chunk_geometry_pool,
                        {.commands = m_mdi_command_scratch,
                         .origins = m_mdi_origin_scratch,
                         .residents = m_mdi_resident_scratch,
                         .per_block_count = std::span(per_block_count).first(block_count),
                         .replay = diagnostic_replay || m_gpu_timers_suppressed,
                         .frozen = m_far_world_paired,
                         .diagnostics = {diagnostic_chunks.get(), diagnostic_chunks ? running : 0},
                         .capture = diagnostic_capture,
                         .write_identity = WriteTerrainIdentity,
                         .ladder = m_frame_far_selection.effective == FarWorldMode::Ladder});
}

// --- PER-PASS GPU TIMERS ---

void RenderPipeline::init_gpu_pass_timers() {
    static_assert(sizeof(kGpuTimerPassNames) / sizeof(kGpuTimerPassNames[0]) == kGpuTimerPassCount,
                  "GPU timer pass name table must mirror GpuTimerPass");

    m_gpu_timers = {};
    m_gpu_stage_queries_created = false;

    if (!Rhi::Timestamps::supported()) {
        LUMINUMBRA_CORE_WARN("Per-pass GPU timers unavailable on this device.");
        return;
    }

    static_assert(kGpuTimerPassCount == Client::Measurement::kPassCount);
    for (GpuTimerFrameSlot& slot : m_gpu_timers.slots) {
        Rhi::Timestamps::create(slot.begin_queries.data(), Client::Measurement::kLegacyPassCount);
        Rhi::Timestamps::create(slot.end_queries.data(), Client::Measurement::kLegacyPassCount);
    }
    m_gpu_timers.supported = true;
    m_gpu_timers.counter_bits = Rhi::Timestamps::counter_bits();
}

void RenderPipeline::destroy_gpu_pass_timers() {
    for (GpuTimerFrameSlot& slot : m_gpu_timers.slots) {
        Rhi::Timestamps::destroy(slot.begin_queries.data(), kGpuTimerPassCount);
        Rhi::Timestamps::destroy(slot.end_queries.data(), kGpuTimerPassCount);
    }
    finish_gpu_pass_timing();
    if (m_pass_timing) {
        m_pass_timing->shutdown();
        m_pass_timing.reset();
    }
    m_pass_timing_recorder.reset();
    m_gpu_timers = {};
}

void RenderPipeline::set_benchmark_gpu_queries(BenchmarkGpuQueries* queries) {
    m_benchmark_gpu_queries = queries;
    refresh_scatter_gpu_timers();
}

void RenderPipeline::set_gpu_stage_attribution(bool enabled) {
    m_gpu_stage_attribution = enabled;
    if (enabled && m_gpu_timers.supported && !m_gpu_stage_queries_created) {
        constexpr auto first = Client::Measurement::kLegacyPassCount;
        constexpr auto count = kGpuTimerPassCount - first;
        for (GpuTimerFrameSlot& slot : m_gpu_timers.slots) {
            Rhi::Timestamps::create(slot.begin_queries.data() + first, count);
            Rhi::Timestamps::create(slot.end_queries.data() + first, count);
        }
        m_gpu_stage_queries_created = true;
    }
    refresh_scatter_gpu_timers();
}

void RenderPipeline::set_gpu_pass_timing(bool enabled, std::string_view renderer_report) {
    if (!enabled) {
        finish_gpu_pass_timing();
        m_pass_timing_recorder.reset();
        if (m_pass_timing) {
            m_pass_timing->shutdown();
            m_pass_timing.reset();
        }
        return;
    }
    if (m_pass_timing)
        return;
    m_pass_timing = std::make_unique<Client::Measurement::GpuPassTimingRing<Rhi::Timestamps>>();
    // Software drivers may expose functioning timestamps for CPU rasterization.
    const bool software = Rhi::Timestamps::software_renderer();
    m_pass_timing->initialize(true, !software);
    m_pass_timing_recorder =
        std::make_unique<Client::Measurement::GpuPassTimingRecorder>(true, "logs", renderer_report);
    m_pass_timing_csv_failed = false;
    if (!m_pass_timing_recorder->active())
        LUMINUMBRA_CORE_ERROR(
            "Cannot open GPU pass timing or paired attribution artifacts in logs/");
    if (!m_pass_timing->supported())
        LUMINUMBRA_CORE_WARN(
            "Per-pass GPU timing unavailable on this software or unsupported GL context");
}

void RenderPipeline::begin_gpu_pass_timing_presentation() {
    if (!m_pass_timing)
        return;
    m_pass_timing->begin_presentation();
    PassGl::group_timing() = {.owner = this,
                              .begin =
                                  [](void* owner, std::string_view label) {
                                      auto& pipeline = *static_cast<RenderPipeline*>(owner);
                                      return pipeline.m_gpu_timers_suppressed
                                                 ? Client::Measurement::kAttributedPassCount
                                                 : pipeline.m_pass_timing->begin_group(label);
                                  },
                              .end =
                                  [](void* owner, std::size_t pass) {
                                      static_cast<RenderPipeline*>(owner)->m_pass_timing->end_pass(
                                          pass);
                                  }};
}

void RenderPipeline::discard_gpu_pass_timing_presentation() {
    if (m_pass_timing) {
        PassGl::group_timing() = {};
        m_pass_timing->discard_presentation();
    }
}

void RenderPipeline::end_gpu_pass_timing_presentation() {
    if (!m_pass_timing)
        return;
    const auto attribution_frame = PassGl::group_timing().attribution_frame;
    PassGl::group_timing() = {};
    m_pass_timing->end_presentation(attribution_frame);
    drain_gpu_pass_timing();
}

void RenderPipeline::drain_gpu_pass_timing() {
    if (!m_pass_timing || !m_pass_timing_recorder)
        return;
    Client::Measurement::GpuPassTimingFrame frame;
    // The result FIFO contains at most 16 rows, independent of capture length.
    while (m_pass_timing->pop(frame)) {
        // After the first write failure keep draining the ring so it cannot back up, but log once.
        if (!m_pass_timing_csv_failed && !m_pass_timing_recorder->record(frame)) {
            m_pass_timing_csv_failed = true;
            LUMINUMBRA_CORE_ERROR("GPU pass timing CSV write failed");
        }
    }
}

bool RenderPipeline::finish_gpu_pass_timing() {
    if (!m_pass_timing_recorder)
        return true;
    if (PassGl::group_timing().owner == this)
        PassGl::group_timing() = {};
    m_pass_timing->finish_presentations();
    drain_gpu_pass_timing();
    return m_pass_timing_recorder->finish();
}

GpuPassTimer RenderPipeline::gpu_pass_timer(GpuTimerPass pass) {
    const auto index = static_cast<std::size_t>(pass);
    if (m_gpu_timers_suppressed ||
        (index >= Client::Measurement::kLegacyPassCount && !m_gpu_stage_attribution)) {
        return {};
    }
    GpuTimerFrameSlot& slot = m_gpu_timers.slots[m_gpu_timers.frame_index % kGpuTimerFrameRing];
    return {.begin_query = slot.begin_queries[index],
            .end_query = slot.end_queries[index],
            .issued = &slot.issued[index],
            .benchmark = m_benchmark_gpu_queries,
            .pass = index};
}

void RenderPipeline::refresh_scatter_gpu_timers() {
    if (m_foliage_pass) {
        m_foliage_pass->set_scatter_gpu_timers({gpu_pass_timer(GpuTimerPass::FoliageCount),
                                                gpu_pass_timer(GpuTimerPass::FoliagePrefix),
                                                gpu_pass_timer(GpuTimerPass::FoliageEmit)});
    }
}

void RenderPipeline::begin_gpu_pass_timer(GpuTimerPass pass) {
    PassGl::push_debug_group(kGpuTimerPassNames[static_cast<size_t>(pass)]);
    // Paired far-world redispatch suppresses queries, not command-stream annotations.
    // Every execution pushes here and pops before any end-helper early return.
    const auto index = static_cast<std::size_t>(pass);
    const bool stage_timers =
        index < Client::Measurement::kLegacyPassCount || m_gpu_stage_attribution;
    if (!stage_timers && !m_pass_timing) {
        return;
    }
    if (stage_timers && m_benchmark_gpu_queries && !m_gpu_timers_suppressed)
        m_benchmark_gpu_queries->begin_pass(static_cast<std::size_t>(pass));
    if (m_pass_timing && !m_gpu_timers_suppressed)
        m_pass_timing->begin_pass(index);
    // the harness's second dispatch suppresses timestamp queries (the
    // ring slot records once per frame); the debug-group markers stay balanced.
    if (!stage_timers || !m_gpu_timers.supported || m_gpu_timers_suppressed) {
        return;
    }
    GpuTimerFrameSlot& slot = m_gpu_timers.slots[m_gpu_timers.frame_index % kGpuTimerFrameRing];
    slot.issued[index] = false;
    Rhi::Timestamps::stamp(slot.begin_queries[index]);
}

void RenderPipeline::end_gpu_pass_timer(GpuTimerPass pass) {
    PassGl::pop_debug_group();
    const auto index = static_cast<std::size_t>(pass);
    const bool stage_timers =
        index < Client::Measurement::kLegacyPassCount || m_gpu_stage_attribution;
    if (!stage_timers && !m_pass_timing) {
        return;
    }
    if (stage_timers && m_benchmark_gpu_queries && !m_gpu_timers_suppressed)
        m_benchmark_gpu_queries->end_pass(static_cast<std::size_t>(pass));
    if (m_pass_timing && !m_gpu_timers_suppressed)
        m_pass_timing->end_pass(index);
    if (!stage_timers || !m_gpu_timers.supported || m_gpu_timers_suppressed) {
        return;
    }
    GpuTimerFrameSlot& slot = m_gpu_timers.slots[m_gpu_timers.frame_index % kGpuTimerFrameRing];
    Rhi::Timestamps::stamp(slot.end_queries[index]);
    slot.issued[static_cast<size_t>(pass)] = true;
}

void RenderPipeline::collect_gpu_pass_timers() {
    m_last_render_pass_stats.gpu_timers_supported = m_gpu_timers.supported;
    bool resolved_sample_this_frame = false;
    if (m_gpu_timers.supported) {
        const bool single_poll = PerformanceLevers().Enabled(PerfLever::GpuTimerPoll);
        // Read the slot written two frames ago. The slot is not reused until
        // the next frame, so polling here never has to block the CPU.
        GpuTimerFrameSlot& read_slot =
            m_gpu_timers.slots[(m_gpu_timers.frame_index + 1u) % kGpuTimerFrameRing];
        const auto count =
            m_gpu_stage_attribution ? kGpuTimerPassCount : Client::Measurement::kLegacyPassCount;
        for (size_t pass = 0; pass < count; ++pass) {
            if (!read_slot.issued[pass]) {
                if (pass >= Client::Measurement::kLegacyPassCount) {
                    m_gpu_timers.last_gpu_ms[pass] = 0.0;
                }
                continue;
            }
            // GL 4.5 query objects guarantee that earlier queries of the same
            // type are available once the later timestamp is available, so the
            // single-poll lever polls only the end stamp.
            if (!single_poll) {
                if (!Rhi::Timestamps::available(read_slot.begin_queries[pass]) ||
                    !Rhi::Timestamps::available(read_slot.end_queries[pass])) {
                    // Not resolved yet: keep the previous sample instead of stalling.
                    continue;
                }
            } else if (!Rhi::Timestamps::pair_available(read_slot.begin_queries[pass],
                                                        read_slot.end_queries[pass])) {
                continue;
            }
            const auto begin_ns = Rhi::Timestamps::result(read_slot.begin_queries[pass]);
            const auto end_ns = Rhi::Timestamps::result(read_slot.end_queries[pass]);
            read_slot.issued[pass] = false;
            const auto duration = Client::Measurement::gpu_timestamp_pair_ms(
                begin_ns, end_ns, m_gpu_timers.counter_bits);
            if (!duration) {
                m_gpu_timers.last_gpu_ms[pass] = 0.0;
                if (m_gpu_timers.non_advancing_pairs == 0) {
                    LUMINUMBRA_CORE_WARN("Per-pass GPU timers report non-advancing timestamps; "
                                         "timestamp pairs are treated as unavailable.");
                }
                ++m_gpu_timers.non_advancing_pairs;
                continue;
            }
            m_gpu_timers.last_gpu_ms[pass] = *duration;
            resolved_sample_this_frame = true;
        }
    }

    m_last_render_pass_stats.shadow_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Shadow)];
    m_last_render_pass_stats.gbuffer_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::GBuffer)];
    m_last_render_pass_stats.ssao_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Ssao)];
    m_last_render_pass_stats.ssao_blur_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::SsaoBlur)];
    m_last_render_pass_stats.lighting_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Lighting)];
    m_last_render_pass_stats.water_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Water)];
    m_last_render_pass_stats.skybox_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Skybox)];
    m_last_render_pass_stats.particle_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Particle)];
    m_last_render_pass_stats.foliage_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Foliage)]; //
    m_last_render_pass_stats.aerial_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Aerial)]; //
    //  the cloud cast-shadow sample lives INSIDE the lighting pass (a
    // per-fragment projected-coverage lookup, no separate pass), so its cost is
    // the lighting-pass GPU time on frames where the shadow is active. The
    // CloudShadow gate captures this with clouds ON vs OFF to bound the added
    // sample cost against the ≤ 0.4 ms budget (documented design, ).
    m_last_render_pass_stats.cloud_shadow_gpu_ms =
        (m_cloud_state.enabled && m_cloud_state.shadow_enabled)
            ? m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Lighting)]
            : 0.0;
    // the lightning light-pulse + bolt also live INSIDE the lighting
    // pass (full-scene additive flash + screen-space bolt rasterization, no separate
    // pass), so the transient pulse cost is the lighting-pass GPU time on frames the
    // pulse is active. PerfRegression bounds this against the ≤ 0.5 ms budget.
    m_last_render_pass_stats.lightning_pulse_gpu_ms =
        (m_lightning_state.active && m_lightning_state.pulse_intensity > 0.0f)
            ? m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::Lighting)]
            : 0.0;
    m_last_render_pass_stats.final_blit_gpu_ms =
        m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FinalBlit)];

    if (m_gpu_stage_attribution) {
        m_last_render_pass_stats.depth_blit_to_lighting_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::DepthBlitToLighting)];
        m_last_render_pass_stats.opaque_snapshot_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::OpaqueSnapshot)];
        m_last_render_pass_stats.froxel_inject_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FroxelInject)];
        m_last_render_pass_stats.froxel_integrate_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FroxelIntegrate)];
        m_last_render_pass_stats.taau_resolve_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::TaauResolve)];
        m_last_render_pass_stats.foliage_count_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FoliageCount)];
        m_last_render_pass_stats.foliage_prefix_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FoliagePrefix)];
        m_last_render_pass_stats.foliage_emit_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::FoliageEmit)];
        m_last_render_pass_stats.cloud_dome_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::CloudDome)];
        m_last_render_pass_stats.cloud_composite_gpu_ms =
            m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::CloudComposite)];
    }

    // One-time diagnostic so smoke runs prove the ring resolves real samples.
    if (resolved_sample_this_frame && !m_gpu_timers.first_sample_logged) {
        m_gpu_timers.first_sample_logged = true;
        LUMINUMBRA_CORE_INFO("Per-pass GPU timers active (ms): shadow={:.4f} gbuffer={:.4f} "
                             "ssao={:.4f} ssao_blur={:.4f} lighting={:.4f} water={:.4f} "
                             "skybox={:.4f} particles={:.4f} final_blit={:.4f}",
                             m_last_render_pass_stats.shadow_gpu_ms,
                             m_last_render_pass_stats.gbuffer_gpu_ms,
                             m_last_render_pass_stats.ssao_gpu_ms,
                             m_last_render_pass_stats.ssao_blur_gpu_ms,
                             m_last_render_pass_stats.lighting_gpu_ms,
                             m_last_render_pass_stats.water_gpu_ms,
                             m_last_render_pass_stats.skybox_gpu_ms,
                             m_last_render_pass_stats.particle_gpu_ms,
                             m_last_render_pass_stats.final_blit_gpu_ms);
    }
}

void RenderPipeline::finish_gpu_pass_timer_frame() {
    if (!m_gpu_timers.supported) {
        return;
    }
    // Preserve the capture labels and the point at which they are applied.
    if (!m_gpu_timers.labeled && m_gpu_timers.frame_index + 1u >= kGpuTimerFrameRing) {
        for (size_t slot_index = 0; slot_index < kGpuTimerFrameRing; ++slot_index) {
            const GpuTimerFrameSlot& slot = m_gpu_timers.slots[slot_index];
            for (size_t pass = 0; pass < Client::Measurement::kLegacyPassCount; ++pass) {
                const std::string base = "gpu_timer." + std::string(kGpuTimerPassNames[pass]) +
                                         "." + std::to_string(slot_index);
                Rhi::Timestamps::label(slot.begin_queries[pass], base + ".begin");
                Rhi::Timestamps::label(slot.end_queries[pass], base + ".end");
            }
        }
        m_gpu_timers.labeled = true;
    }
    ++m_gpu_timers.frame_index;
    if (m_gpu_stage_attribution) {
        refresh_scatter_gpu_timers();
    }
}

RendererLightingState RenderPipeline::lighting_state() const {
    return {.bloom = m_bloom_quality > 0,
            .volumetric_lighting = m_volumetric_quality > 0,
            .bloom_intensity = PostPass::kBloomGain};
}

ResolvedRuntimeLighting RenderPipeline::resolve_lighting() const {
    return ResolveRuntimeLighting(m_lighting_request.caps,
                                  m_lighting_request.settings,
                                  m_lighting_request.scene,
                                  m_lighting_request.look,
                                  lighting_state());
}

// Resolving builds refusal text, so do it only when an input changed.
void RenderPipeline::refresh_runtime_lighting() {
    const auto state = lighting_state();
    if (m_resolved_lighting_state == state)
        return;
    m_runtime_lighting = resolve_lighting().values;
    m_resolved_lighting_state = state;
}

std::size_t RenderPipeline::gather_lights(entt::registry& registry, const glm::vec3& camera_pos) {
    m_landmarks.clear();
    if (m_authored_draws)
        OfferAuthoredLights(m_landmarks, *m_authored_draws, camera_pos);
    auto view =
        registry
            .view<const Components::TransformComponent, const Components::PointLightComponent>();

    auto& cands = m_light_candidate_scratch;
    cands.clear();
    for (auto entity : view) {
        auto const& transform = view.get<const Components::TransformComponent>(entity);
        auto const& light_data = view.get<const Components::PointLightComponent>(entity);
        PointLight light;
        light.position = transform.position;
        light.color = light_data.color;
        light.radius = light_data.radius;
        light.intensity = light_data.intensity;
        if (const auto* cave = registry.try_get<CaveLightSite>(entity)) {
            OfferLandmark(m_landmarks, {cave->site, light, {}}, camera_pos);
            continue;
        }
        const glm::vec3 d =
            glm::vec3(light.position.x, light.position.y, light.position.z) - camera_pos;
        cands.push_back({light, glm::dot(d, d)});
    }
    for (const auto& landmark : m_landmarks) {
        const auto delta = landmark.light.position - camera_pos;
        cands.push_back({landmark.light, glm::dot(delta, delta)});
    }
    AppendSubmittedLights(m_light_submissions->accepted(), camera_pos, cands);
    m_light_submissions->reset_frame();
    if (m_point_lights_this_frame.capacity() < kLegacyUniformLightLimit) {
        m_point_lights_this_frame.reserve(kLegacyUniformLightLimit);
        ++m_preparation_scratch_allocations;
    }
    const bool enabled =
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Lightning);
    const LightningRenderState quiet;
    return GatherFramePointLights(
        cands, enabled ? m_lightning_state : quiet, m_point_lights_this_frame);
}

void RenderPipeline::build_chunk_snapshots(const std::vector<Chunk*>& renderable_chunks) {
    auto& snapshots = m_frame_prepared.renderable_chunk_snapshots;
    snapshots.clear();
    if (snapshots.capacity() < renderable_chunks.size()) {
        snapshots.reserve(renderable_chunks.size());
        ++m_preparation_scratch_allocations;
    }
    m_terrain_residency.begin_frame();

    for (const auto* chunk : renderable_chunks) {
        if (!chunk) {
            continue;
        }

        ChunkMeshSnapshot snapshot;
        snapshot.id = chunk->get_id();
        snapshot.coords = chunk->get_coords();
        snapshot.source_chunk = chunk;
        snapshot.mesh_version = chunk->mesh_version.load(std::memory_order_acquire);
        snapshot.near_terrain_snapshot =
            chunk->near_terrain_snapshot.load(std::memory_order_acquire);
        snapshot.water_mesh_version = chunk->water_mesh_version.load(std::memory_order_acquire);
        snapshot.terrain_vertex_count = chunk->mesh_vertices.size();
        snapshot.terrain_index_count = chunk->mesh_indices.size();
        snapshot.water_vertex_count = chunk->water_mesh_vertices.size();
        snapshot.water_index_count = chunk->water_mesh_indices.size();

        const u32 version_after_metadata = chunk->mesh_version.load(std::memory_order_acquire);
        const u32 water_version_after_metadata =
            chunk->water_mesh_version.load(std::memory_order_acquire);
        if (version_after_metadata != snapshot.mesh_version) {
            snapshot.near_terrain_snapshot.reset();
            snapshot.mesh_version = version_after_metadata;
            snapshot.terrain_vertex_count = 0;
            snapshot.terrain_index_count = 0;
        }
        if (water_version_after_metadata != snapshot.water_mesh_version) {
            snapshot.water_metadata_valid = false;
            snapshot.water_mesh_version = water_version_after_metadata;
            snapshot.water_vertex_count = 0;
            snapshot.water_index_count = 0;
        }

        snapshots.push_back(snapshot);
        if (snapshot.has_terrain_mesh()) {
            m_terrain_residency.mark(snapshot.id);
        }
    }
    m_terrain_residency.end_frame();
}

void RenderPipeline::ensure_terrain_culling_hierarchy(
    const std::vector<ChunkMeshSnapshot>& renderable_chunks) {
    const bool needs_rebuild =
        !m_terrainCullingCache.valid ||
        m_terrainCullingCache.residency_revision != m_terrain_residency.revision();
    if (!needs_rebuild) {
        m_last_render_pass_stats.culling_hierarchy_chunks = m_terrainCullingCache.chunk_count;
        return;
    }

    m_hierarchicalCuller.BuildHierarchy(renderable_chunks);
    ++m_shadow_terrain_revision;
    m_terrainCullingCache.residency_revision = m_terrain_residency.revision();
    m_terrainCullingCache.chunk_count = m_terrain_residency.size();
    m_terrainCullingCache.valid = true;
    m_last_render_pass_stats.culling_hierarchy_rebuilds++;
    m_last_render_pass_stats.culling_hierarchy_chunks = m_terrain_residency.size();
}

void RenderPipeline::render_frame(entt::registry& registry,
                                  Systems::SHIELD_WorldSystem& world_system,
                                  const Camera& camera,
                                  float deltaTime,
                                  bool wireframe,
                                  UploadPresentation presentation,
                                  DiagnosticCapturePolicy capture_policy,
                                  SkyAtmosphereLut::Publication sky_publication) {
    end_diagnostic_capture();
    m_water_pass->invalidate_visibility();
    if (!m_started) {
        return;
    }
    // Include preparation (sky refresh) and dispatch, even on early return.
    // Count at glCreateProgram so a binary hit cannot hide a first-frame load.
    struct CountFramePrograms {
        std::uint64_t& total;
        const std::uint64_t before = AttributedGl::programs().creations();
        ~CountFramePrograms() {
            total += AttributedGl::programs().creations() - before;
        }
    } count_frame_programs{m_mid_frame_program_creations};

    //   (the  unlock): prepare once (ALL per-frame CPU mutation),
    // dispatch once (the pure GPU stage sequence over the prepared state), then the
    // per-frame epilogue. Byte-identical to the pre-split monolith by construction —
    // the bodies moved verbatim. The harness (capture_frame_parity) reuses the same
    // prepared frame and dispatches TWICE, which must be bit-identical.
    if (m_terrain_coverage_enabled) {
        ++m_terrain_coverage_frame;
        m_terrain_coverage_live_submit_observed = false;
        m_terrain_coverage_visible.clear();
    }
    const auto purpose = m_offscreen_target_active ? FarWorldPurpose::OffscreenPreview
                         : m_far_world_preview     ? FarWorldPurpose::Preview
                                                   : FarWorldPurpose::World;
    const auto far_session_begin = std::chrono::steady_clock::now();
    if (m_far_session && purpose == FarWorldPurpose::World) {
        m_far_session->wait_ms = m_far_session->pump_ms = 0;
        prepare_far_world_session(world_system, camera, presentation);
    }
    const auto far_session_end = std::chrono::steady_clock::now();
    select_frame_far_world(
        FarWorldSubmissionOverride(
            ApplyLegacyFarWorldEnable(m_far_world->Selection(purpose), m_legacy_far_enabled),
            m_far_world_submission),
        camera);
    // Compare against the last submitted view, ignoring held upload frames.
    if (m_history_camera) {
        if (glm::distance(camera.Position, m_history_camera->position) >
            ShadowCascadeSchedule::kJumpDistanceM) {
            reset_view_history(HistoryReset::Teleport);
        } else if (glm::dot(camera.Front, m_history_camera->forward) <
                   ShadowCascadeSchedule::kSnapTurnCosine) {
            reset_view_history(HistoryReset::CameraCut);
        }
    }
    m_far_world_advanced = false;
    ++m_far_world_frame;
    prepare_frame(
        registry, world_system, camera, deltaTime, wireframe, presentation, sky_publication);
    // prepare_frame resets the counters, including on a held upload frame.
    if (m_far_session && purpose == FarWorldPurpose::World) {
        m_last_render_pass_stats.cpu_far_session_ms =
            std::chrono::duration<double, std::milli>(far_session_end - far_session_begin).count();
        m_last_render_pass_stats.cpu_far_wait_ms = m_far_session->wait_ms;
        m_last_render_pass_stats.cpu_far_pump_ms = m_far_session->pump_ms;
    }
    if (!m_frame_prepared.valid)
        return;
    if (m_far_session && purpose == FarWorldPurpose::World)
        m_far_session->pumped_while_settling = false;
    // Retain the exact ON temporal inputs before the frame epilogue updates them.
    m_far_world_pair_prev_view_proj = m_prev_view_proj;
    m_far_world_pair_prev_view_proj_valid = m_prev_view_proj_valid;
    m_far_world_pair_prev_time = m_prev_time;
    m_far_world_pair_prev_motion_valid = m_prev_motion_valid;
    m_far_world_pair_taau = m_taau_pass->history_state();
    m_far_world_pair_taau_enabled = m_taau_enabled;
    m_far_world_pair_jitter_frame = m_taau_frame;
    m_far_world_pair_jitter = m_taau_jitter_ndc;
    m_far_world_pair_mdi_cursor = m_mdi_stream.cursor();
    std::unique_ptr<DiagnosticFrameCapture> diagnostic_frame;
    if (m_capture_diagnostics.enabled && m_diagnostic_capture_armed &&
        purpose == FarWorldPurpose::World) {
        std::size_t retained = 0;
        // The current manifest contract describes unjittered output-sized planes.
        // Refuse scaled/jittered captures rather than mislabel their pixel camera.
        if (!m_taau_enabled && m_internal_width == m_screen_width &&
            m_internal_height == m_screen_height &&
            DiagnosticFrameCapture::Admitted({m_internal_width, m_internal_height}, retained)) {
            diagnostic_frame = std::make_unique<DiagnosticFrameCapture>(
                DiagnosticExtent{m_internal_width, m_internal_height});
        }
    }
    const bool deferred_only_capture =
        diagnostic_frame && capture_policy == DiagnosticCapturePolicy::DeferredOnlyFixedSite;
    dispatch_stages(camera, deferred_only_capture);
    if (auto* scope = GBufferDiagnosticCapture::Current();
        diagnostic_frame && scope && !deferred_only_capture) {
        if ((m_plant_procgen_pass && m_plant_procgen_pass->enabled() &&
             m_plant_procgen_pass->index_count() > 0) ||
            (m_ground_decal_pass && m_ground_decal_pass->active()) ||
            (m_decal_box_pass && m_decal_box_pass->active())) {
            scope->unsupported("later_deferred_contributors");
        }
        // Forward contributors are not represented by the deferred surface plane.
        // Until separate planes exist, their presence prevents complete publication.
        if (m_last_render_pass_stats.water_draws || m_last_render_pass_stats.foliage_draws ||
            m_last_render_pass_stats.particle_draws || !m_glass_pane_items.empty() ||
            m_gbuffer_pass->static_glass() || m_capture_waterfall_geometry) {
            scope->unsupported("forward_contributors");
        }
    }
    m_far_world_pair_taau_after = m_taau_pass->history_state();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    finish_gpu_pass_timer_frame();
    refresh_render_pass_metadata();

    //  record CPU per-phase submit cost (this frame).
    {
        auto ms = [](auto a, auto b) {
            return std::chrono::duration<double, std::milli>(b - a).count();
        };
        const auto _cpu_end = std::chrono::steady_clock::now();
        m_last_render_pass_stats.cpu_prepare_ms = ms(m_cpu_frame_t0, m_cpu_frame_prep);
        m_last_render_pass_stats.cpu_shadow_ms = ms(m_cpu_frame_prep, m_cpu_frame_shadow);
        m_last_render_pass_stats.cpu_gbuffer_ms = ms(m_cpu_frame_shadow, m_cpu_frame_gbuf);
        m_last_render_pass_stats.cpu_post_ms = ms(m_cpu_frame_gbuf, _cpu_end);
        m_last_render_pass_stats.cpu_static_prop_ms =
            m_gbuffer_pass ? m_gbuffer_pass->last_static_prop_cpu_ms() : 0.0;
    }

    // every pass marker must be balanced by frame end, else the
    // Nsight/RenderDoc capture (which the  tracer decision depends on)
    // is garbled even though pixels are unaffected. Cheap debug-only guard.
    assert(PassGl::debug_group_depth() == 0 &&
           "unbalanced GL debug-group push/pop in render_frame");

    //  TAAU: remember this frame's UNJITTERED view-proj so next frame's G-buffer can write
    // screen-space motion vectors (reproject each surface point's world position to where it was).
    m_history_camera = HistoryCamera{camera.Position, camera.Front};
    m_prev_view_proj_valid = m_render_registry.publish_motion();
    if (m_prev_view_proj_valid) {
        m_prev_view_proj = m_frame_prepared.projection * m_frame_prepared.view;
    } else {
        m_prev_view_proj = glm::mat4(0.0f);
        // No matching motion frame exists for the color and depth just resolved.
        m_taau_pass->invalidate_history();
    }
    //  TAAU: also remember this frame's wind wall-clock so next frame's instanced vertex shader
    // can reconstruct where each wind-swayed vertex WAS (camera-only reprojection ghosts
    // tree-tops).
    m_prev_time = static_cast<float>(Client::presentation_clock().now(glfwGetTime));
    m_prev_motion_valid = m_prev_view_proj_valid;
    // Scatter preparation happens before render_frame. Open admission for the
    // next rendered frame here, so nested sweeps/previews need no outer loop.
    m_diagnostic_capture = std::move(diagnostic_frame);
    m_diagnostic_deferred_only = deferred_only_capture;
    if (auto* sample = Client::Measurement::TraversalResourceScope::current()) {
        sample->gpu_bytes = m_render_registry.allocated_bytes();
        sample->retired = m_chunk_geometry_pool.retired_count();
    }
    m_plant_procgen_pass->begin_plant_frame();
    m_foliage_pass->begin_ground_frame();
}

FarReplayCamera RenderPipeline::replay_camera(const Camera& camera) const {
    FarReplayCamera result;
    const auto view = camera.GetViewMatrix();
    const auto projection = camera.GetProjectionMatrix(static_cast<int>(m_screen_width),
                                                       static_cast<int>(m_screen_height));
    std::copy_n(glm::value_ptr(view), 16, result.view.begin());
    std::copy_n(glm::value_ptr(projection), 16, result.projection.begin());
    result.zoom = camera.Zoom;
    result.near_plane = camera.GetNearPlane();
    result.far_plane = camera.GetFarPlane();
    result.width = m_screen_width;
    result.height = m_screen_height;
    result.internal_width = m_internal_width;
    result.internal_height = m_internal_height;
    result.target = m_offscreen_target_fbo;
    result.target_width = m_offscreen_target_w;
    result.target_height = m_offscreen_target_h;
    result.offscreen = m_offscreen_target_active;
    return result;
}

bool RenderPipeline::render_far_world_off_pair(const Camera& camera) {
    if (!m_started || !m_frame_prepared.valid || m_far_world_paired)
        return false;
    // Frozen dispatch cannot initialize glass resources omitted by an earlier frame.
    // Refuse before detaching attribution or mutating the prepared frame and GL state.
    if (!m_glass_pane_items.empty() && !m_glass_quad_vao) {
        return false;
    }
    if ((!m_glass_pane_items.empty() || m_gbuffer_pass->static_glass()) &&
        (!m_glass_oit_pass->has_targets() || !m_glass_oit_pass->accum_shader() ||
         !m_glass_oit_pass->accum_shader()->IsValid() || !m_glass_oit_pass->resolve_shader() ||
         !m_glass_oit_pass->resolve_shader()->IsValid() || !m_screen_quad_vao)) {
        return false;
    }
    const bool history_matches = m_taau_enabled == m_far_world_pair_taau_enabled &&
                                 m_taau_frame == m_far_world_pair_jitter_frame &&
                                 m_taau_jitter_ndc == m_far_world_pair_jitter &&
                                 m_taau_pass->history_state() == m_far_world_pair_taau_after;
    if (CheckFarReplay(m_started,
                       m_frame_prepared.valid,
                       m_far_world_paired,
                       m_frame_prepared.replay_camera,
                       replay_camera(camera),
                       history_matches) != FarReplayRefusal::None)
        return false;
    static_assert(std::is_nothrow_swappable_v<RenderContext>);
    auto state = Rhi::make_replay_state();
    std::unique_ptr<RenderView> authored_view;
    bool replay_ready = false;
    const ReplayRollback release_replay(
        [this]() noexcept { m_taau_pass->release_replay(m_render_registry); });
    // The redispatch rewrites the live G-buffer planes, and rollback restores GL state but not
    // pixels. A retained distant-ON diagnostic frame would then pair its IDs with distant-OFF
    // planes, so retire it on every exit once the redispatch has started. Publish before replaying.
    bool gbuffer_rewritten = false;
    const ReplayRollback retire_diagnostics([this, &gbuffer_rewritten]() noexcept {
        if (gbuffer_rewritten) {
            end_diagnostic_capture();
        }
    });
    RunFarWorldReplay(
        *state,
        [this, &authored_view] {
            // Allocate/copy before begin. Rollback uses swaps and scalar assignments only.
            return [this,
                    &authored_view,
                    selected = m_frame_far_selection,
                    stats = m_last_render_pass_stats,
                    timers = m_gpu_timers_suppressed,
                    previous_view_projection = m_prev_view_proj,
                    previous_view_projection_valid = m_prev_view_proj_valid,
                    previous_time = m_prev_time,
                    previous_motion_valid = m_prev_motion_valid,
                    jitter_frame = m_taau_frame,
                    jitter = m_taau_jitter_ndc,
                    cursor = m_mdi_stream.cursor(),
                    trace = m_frame_stage_trace,
                    plan = m_frame_plan,
                    deferred_only = m_frame_deferred_only,
                    rays = m_frame_god_rays_ctx,
                    commands = m_mdi_command_scratch,
                    origins = m_mdi_origin_scratch,
                    residents = m_mdi_resident_scratch,
                    lighting = m_frame_lighting_ctx,
                    quality = m_volumetric_quality,
                    adopted = m_render_registry.adopted_state(),
                    shadow_time = m_cpu_frame_shadow,
                    gbuffer_time = m_cpu_frame_gbuf,
                    matrices = m_shadow_pass->shadow_map().light_space_matrices,
                    splits = m_shadow_pass->shadow_map().cascade_splits,
                    tint_dirty = m_shadow_pass->tint_dirty()]() mutable noexcept {
                m_frame_far_selection = selected;
                m_last_render_pass_stats = stats;
                m_gpu_timers_suppressed = timers;
                m_prev_view_proj = previous_view_projection;
                m_prev_view_proj_valid = previous_view_projection_valid;
                m_prev_time = previous_time;
                m_prev_motion_valid = previous_motion_valid;
                m_taau_frame = jitter_frame;
                m_taau_jitter_ndc = jitter;
                m_mdi_stream.restore_cursor(cursor);
                m_frame_stage_trace.swap(trace);
                std::swap(m_frame_plan, plan);
                m_frame_deferred_only = deferred_only;
                std::swap(m_frame_god_rays_ctx, rays);
                m_mdi_command_scratch.swap(commands);
                m_mdi_origin_scratch.swap(origins);
                m_mdi_resident_scratch.swap(residents);
                // Context contains vectors: swap to keep exception rollback nonthrowing.
                std::swap(m_frame_lighting_ctx, lighting);
                m_render_registry.restore_adopted_state(adopted);
                m_volumetric_quality = quality;
                m_cpu_frame_shadow = shadow_time;
                m_cpu_frame_gbuf = gbuffer_time;
                m_shadow_pass->shadow_map().light_space_matrices.swap(matrices);
                m_shadow_pass->shadow_map().cascade_splits.swap(splits);
                m_shadow_pass->restore_tint_dirty(tint_dirty);
                m_authored_view = std::move(authored_view);
                m_far_world_paired = false;
            };
        },
        [this, &authored_view] {
            authored_view = std::move(m_authored_view);
            m_prev_view_proj = m_far_world_pair_prev_view_proj;
            m_prev_view_proj_valid = m_far_world_pair_prev_view_proj_valid;
            m_prev_time = m_far_world_pair_prev_time;
            m_prev_motion_valid = m_far_world_pair_prev_motion_valid;
            m_taau_frame = m_far_world_pair_jitter_frame;
            m_taau_jitter_ndc = m_far_world_pair_jitter;
            m_mdi_stream.restore_cursor(m_far_world_pair_mdi_cursor);
            m_mdi_stream.reset_occlusion();
            m_far_world_paired = true;
            m_gpu_timers_suppressed = !FarReplayEffects{true}.Timers();
            m_frame_far_selection = FarWorldSubmissionOverride(m_frame_far_selection, false);
        },
        [this, &camera, &replay_ready, &gbuffer_rewritten] {
            replay_ready = !m_taau_enabled || m_taau_pass->prepare_replay(m_render_registry);
            if (replay_ready) {
                gbuffer_rewritten = true;
                dispatch_stages(camera);
            }
        });
    return replay_ready;
}

void RenderPipeline::select_frame_far_world(FarWorldSelection selection, const Camera& camera) {
    m_frame_far_selection =
        m_gbuffer_pass->SelectFarWorldRenderer(m_far_ladder_binding.Resolve(selection));
    const auto plane = FarWorldPlane(m_frame_far_selection.effective);
    if (camera.GetFarPlane() != plane) {
        reset_view_history(HistoryReset::CameraCut);
    }
    camera.SelectFarWorldPlane(m_frame_far_selection.effective);
}

void RenderPipeline::prepare_frame(entt::registry& registry,
                                   Systems::SHIELD_WorldSystem& world_system,
                                   const Camera& camera,
                                   float deltaTime,
                                   bool wireframe,
                                   UploadPresentation presentation,
                                   SkyAtmosphereLut::Publication sky_publication) {
    m_frame_prepared.valid = false;
    refresh_runtime_lighting();
    m_mdi_stream.begin_frame();
    m_frame_stage_trace.clear();
    m_cpu_frame_t0 = std::chrono::steady_clock::now(); // CPU per-phase submit cost

    // One presentation snapshot per frame, shared by every pass
    // via RenderContext.time_seconds so converted passes are deterministic w.r.t.
    // each other (no per-pass glfwGetTime drift). Render-only (u_time sway etc.).
    // Keep animated material inputs fixed during the timing-only replay. The
    // pixel capture clock deliberately selects synchronous sky publication.
    m_wall_clock_time = PerfLeverProbe::current
                            ? 0.0f
                            : static_cast<float>(Client::presentation_clock().now(glfwGetTime));

    update_time_of_day(deltaTime, sky_publication);

    // consume the newest COMPLETED luminance readback (never
    // blocks; a stale N-frame-old value is the contract) and advance the damped
    // exposure servo toward the mid-grey key. Flag OFF -> the analytic
    // AutoExposureForElevation curve stays the auto source.
    if (m_auto_exposure_metered && m_luminance_meter_pass->initialized()) {
        const void* p = nullptr;
        std::size_t n = 0;
        if (m_luminance_meter_pass->consume(&p, &n) && n >= sizeof(float)) {
            constexpr float kMeterKey = 0.18f;         // mid-grey target
            constexpr float kMeterMinExposure = 0.25f; // stop clamps (servo bounds)
            constexpr float kMeterMaxExposure = 4.0f;
            constexpr float kMeterAdaptRate = 0.08f; // eye-adaptation damping
            float avg = *static_cast<const float*>(p);
            avg = std::clamp(avg, 1e-4f, 64.0f);
            const float target = std::clamp(kMeterKey / avg, kMeterMinExposure, kMeterMaxExposure);
            m_metered_exposure += (target - m_metered_exposure) * kMeterAdaptRate;
        }
    }
    const auto strike_lights = gather_lights(registry, camera.Position);
    // Underwater is a water-volume membership query, not a global height cutoff.
    // Dry caves below sea/lake level retain their air lighting.
    m_underwater_factor = world_system.IsUnderwater(camera.Position) ? 1.0f : 0.0f;
    m_last_mesh_upload_stats = {};
    const auto assets = m_gbuffer_pass->prepare_meshes(registry, m_root_path, presentation);
    m_last_mesh_upload_stats.asset_budget = assets.work;
    m_last_mesh_upload_stats.asset_uploads_deferred = assets.pending;
    const auto snapshot_start = std::chrono::steady_clock::now();
    const auto& renderable_chunks = world_system.renderable_chunks_view();
    build_chunk_snapshots(renderable_chunks);
    const auto& renderable_chunk_snapshots = m_frame_prepared.renderable_chunk_snapshots;
    m_last_mesh_upload_stats.snapshot_count = renderable_chunk_snapshots.size();
    m_last_render_pass_stats = {};
    m_last_render_pass_stats.point_lights = m_point_lights_this_frame.size();
    m_last_render_pass_stats.strike_lights = strike_lights;
    m_last_render_pass_stats.snapshot_count = renderable_chunk_snapshots.size();
    //  carry the sky-LUT precompute (startup one-shot) + this frame's
    // sky-view refresh cost (set by update_time_of_day above, before this reset).
    m_last_render_pass_stats.sky_full_precompute_ms = m_sky_full_precompute_ms;
    m_last_render_pass_stats.sky_view_refresh_ms = m_sky_view_refresh_ms;

    // Publish GPU timings recorded two frames ago without stalling, then
    // record this frame's passes into the current ring slot below.
    collect_gpu_pass_timers();

    const double snapshot_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snapshot_start)
            .count();
    manage_chunk_gpu_resources(renderable_chunk_snapshots, camera, snapshot_ms, presentation);
    manage_water_gpu_resources(renderable_chunk_snapshots, camera, presentation);
    // Keep draining near uploads while the first immutable source is being
    // prepared. A terminal refusal or deferred benchmark entry still advances
    // and draws the fallback.
    const bool waiting_for_authority =
        presentation == UploadPresentation::Loading && m_far_session &&
        !m_far_session->defer_loading_warmup() && m_far_world_submission &&
        m_frame_far_selection.refusal == FarWorldRefusal::ImmutableAuthorityUnavailable &&
        m_far_session->awaiting_authority();
    if (!draw_upload_frame(presentation, render_uploads_settled()) || waiting_for_authority) {
        // No consumer is submitted while a hidden entry or capture wait drains.
        // Do not advance temporal history, far-world scheduling, particles or
        // the legacy render-call GPU query ring.
        m_last_render_pass_stats.cpu_prepare_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                      m_cpu_frame_t0)
                .count();
        return;
    }
    ensure_terrain_culling_hierarchy(renderable_chunk_snapshots);
    if (m_frame_far_selection.effective == FarWorldMode::Ladder) {
        m_far_world->BeginLiveOwnership(m_far_world_frame);
        for (const auto& chunk : renderable_chunk_snapshots) {
            const auto found = m_chunk_render_data.find(chunk.id);
            FarWorldLiveUpload upload;
            upload.cell = {chunk.coords.x, chunk.coords.y, chunk.coords.z, 0};
            upload.snapshot_version = chunk.mesh_version;
            if (chunk.has_terrain_mesh() && found != m_chunk_render_data.end()) {
                const auto& data = found->second;
                // Ownership describes the retained surface actually drawn,
                // even while a newer snapshot waits in the upload queue.
                data.SetPresentedTerrainUpload(upload, m_chunk_geometry_pool);
            }
            const auto water_found = m_water_render_data.find(chunk.id);
            upload.water_snapshot_version = chunk.water_mesh_version;
            if (water_found != m_water_render_data.end()) {
                const auto& water_data = water_found->second;
                water_data.SetPresentedLadderWaterUpload(
                    upload,
                    m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Water) &&
                        m_water_pass->shader() && m_water_pass->shader()->IsValid());
            }
            if (!m_far_world->AddLiveUpload(upload))
                break;
        }
        // Failure deliberately leaves no published mask. Submit refuses the
        // entire far stage this frame rather than claiming a truncated live set.
        m_far_world->FinishLiveOwnership();
    }

    // Far-LOD scheduling: ring-diff the wanted region set, integrate
    // finished tile builds (mesh uploads), and evict. Draws happen inside the
    // G-buffer pass after the live chunks.
    //
    // Skipped while an OFFSCREEN target is bound (the worldgen preview's FBO-capture
    // path, WorldgenPreview::render): that path does not need the streaming far-field.
    // The LIVE preview (render_to_backbuffer) DOES run far-LOD so the diorama shows the
    // far field; it stays use-after-free safe because the preview drains far-LOD off its
    // candidate world before freeing it (swap_pending_into_live + the dtor call
    // prepare_world_swap). The preview enable hook applies only to compatibility.
    // Render-side only: orders far-tile work within a tier.
    m_far_world->SetCameraHeading(camera.Front.x, camera.Front.z, deltaTime);
    AdvanceSelectedFarWorld(
        m_frame_far_selection,
        [&] {
            auto* legacy = legacy_far_compatibility();
            if (legacy) {
                legacy->update(world_system, camera.Position);
                m_legacy_far_resident_bytes = legacy->stats().resident_bytes;
                m_legacy_far_vertex_arrays = legacy->resident_vertex_array_count();
            }
            m_far_world_advanced = legacy != nullptr;
        },
        [&] {
            m_far_world_advanced = m_far_world->PrepareFrame(
                m_far_world_frame, {camera.Position.x, camera.Position.y, camera.Position.z});
            // Republish refusal before dispatch checks for a Legacy fallback.
            select_frame_far_world(
                FarWorldSubmissionOverride(
                    ApplyLegacyFarWorldEnable(m_far_world->Selection(FarWorldPurpose::World),
                                              m_legacy_far_enabled),
                    m_far_world_submission),
                camera);
        });

    prepare_camera_projection(camera);

    // Adding to projection[2].xy shifts raster NDC by the negative offset.
    // Motion::JitterPixels is measured right/down at render resolution.
    if (m_taau_enabled && m_internal_width && m_internal_height) {
        const auto jitter = Motion::JitterPixels(m_taau_frame);
        m_taau_jitter_ndc =
            glm::vec2(-2.0 * jitter.x / m_internal_width, 2.0 * jitter.y / m_internal_height);
        ++m_taau_frame;
    } else {
        m_taau_jitter_ndc = glm::vec2(0.0f);
    }

    m_waterfall_pass->update_liveness(world_system, m_particle_pass.get(), camera.Position);

    // particle MOTION advances in prepare (once per frame), so the
    // dispatch below only draws — running dispatch twice must not double-advance
    // motion. Guarded identically to the particles stage's execute.
    if (m_particle_pass &&
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Particles)) {
        m_particle_pass->update(deltaTime);
    }

    // publish the prepared frame dispatch_stages reads.
    m_frame_prepared.registry = &registry;
    m_frame_prepared.world_system = &world_system;
    m_frame_prepared.delta_time = deltaTime;
    m_frame_prepared.wireframe = wireframe;
    m_frame_prepared.valid = true;

    m_cpu_frame_prep = std::chrono::steady_clock::now(); //
}

void RenderPipeline::prepare_camera_projection(const Camera& camera) {
    // One production seam publishes the unjittered projection, culling planes
    // and capture metadata. The depth contract adds jitter to this matrix for
    // all Ladder G-buffer writers and reconstruction consumers.
    const auto projection = camera.GetProjectionMatrix(static_cast<int>(m_screen_width),
                                                       static_cast<int>(m_screen_height));
    const auto view = camera.GetViewMatrix();
    m_frame_prepared.far_plane = camera.GetFarPlane();
    m_frame_prepared.projection = projection;
    m_frame_prepared.view = view;
    m_frame_prepared.replay_camera = replay_camera(camera);
    // Culling planes come from this frame's camera, never from an earlier pose. A cached
    // plane set that tolerated minor rotations left the terrain at the leading screen edge
    // culled against the previous pose, so a slow turn dropped chunks that had just entered
    // view and the empty sub-horizon dome showed through as a black wedge. Extracting six
    // planes costs a few dozen multiplies, so there is nothing worth caching.
    PassGl::ExtractFrustumPlanes(projection * view, m_frame_prepared.frustum_planes);
}

void RenderPipeline::dispatch_stages(const Camera& camera, bool deferred_only_capture) {
    // A full redispatch must not reuse a reduced frame's attribution or label.
    // Discard it only once the caller has admitted the redispatch.
    if (!deferred_only_capture && m_diagnostic_deferred_only) {
        end_diagnostic_capture();
    }
    DebugViewPass::controls().wireframe = m_frame_prepared.wireframe;
    auto diagnostic_frame = m_debug_view_pass && (DebugViewPass::geometry_requested() ||
                                                  DebugViewPass::controls().enabled)
                                ? m_debug_view_pass->begin_frame(make_debug_view_context(camera))
                                : nullptr;
    // the pure GPU stage sequence over the prepared frame. Each
    // execute_stage_* body moved VERBATIM from the pre-split render_frame and
    // reads only FramePrepared + pipeline members. This function must be
    // IDEMPOTENT per prepared frame (bit-identical pixels when run twice) — no
    // wall-clock reads, no motion/history advances, no per-frame counters in any
    // stage; those live in prepare_frame. Gated by -Mode RenderParityFrame == 0.0.

    // Clear before stage selection. Deferred captures may omit the glass stages.
    m_transparency = m_taau_enabled
                         ? Rhi::prepare_transparency_masks(m_render_registry,
                                                           {m_internal_width, m_internal_height},
                                                           m_far_world_paired)
                         : Rhi::TransparencyMasks{};

    // Ensure no VAO is bound at start to prevent artifacts
    glBindVertexArray(0);

    glEnable(GL_DEPTH_TEST);

    // The scene owns depth writes; transparent stages restore them before exit.
    glDepthMask(GL_TRUE);

    // The wireframe toggle now adds a depth-tested mask over the shaded frame.
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    // reset the frame-graph stage trace, then record each stage id as it
    // dispatches. This is render_frame's REAL dispatch order -- the golden the declarative
    // RenderGraph (BuildLuminumbraFrameGraph) is gated against (schedule == this trace), so the
    // declaration can never silently drift from the shipping sequence. Emitted unconditionally at
    // each stage's slot (a conditional stage that does no GL work still holds its place in the
    // order). Pure CPU observability: never a GL call, never world_hash.
    m_frame_stage_trace.clear();
    m_frame_deferred_only = deferred_only_capture;

    // Static glass meshes become known in the G-buffer, and the chunk-ordered water list
    // is ready at the first snapshot. Until then only unconditional pruning is safe.
    const auto& schedule = frame_schedule(m_gbuffer_pass->gbuffer().authored_texture != 0);
    const auto& kSchedule = schedule.order;
    const auto* plan = &schedule.initial;
    for (const std::string& node : kSchedule) {
        void (RenderPipeline::*fn)(const Camera&) = nullptr;
        for (const auto& entry : stage_executor_table()) {
            if (entry.first == node) {
                fn = entry.second;
                break;
            }
        }
        // Unmapped node = a declaration/executor drift the ctest pins; loud in debug.
        assert(fn && "frame-graph node has no executor table entry");
        // The fixed graph has a bounded number of stages. Exclude every A4
        // unsupported producer before submission, retaining the graph trace and
        // G-buffer timer/state epilogue even when procedural plants are omitted.
        if (deferred_only_capture &&
            (fn == &RenderPipeline::execute_stage_plant_procgen ||
             fn == &RenderPipeline::execute_stage_ground_decals ||
             fn == &RenderPipeline::execute_stage_water ||
             fn == &RenderPipeline::execute_stage_waterfall ||
             fn == &RenderPipeline::execute_stage_glass_oit_accum ||
             fn == &RenderPipeline::execute_stage_glass_oit_resolve ||
             fn == &RenderPipeline::execute_stage_foliage ||
             fn == &RenderPipeline::execute_stage_weather_opaque_snapshot ||
             fn == &RenderPipeline::execute_stage_weather_overlay ||
             fn == &RenderPipeline::execute_stage_particles)) {
            record_frame_stage(node.c_str());
            if (fn == &RenderPipeline::execute_stage_plant_procgen) {
                finish_gbuffer_stage();
            }
            continue;
        }
        // Dry water still establishes the lighting binding and services visibility captures
        // and timing probes. Its draw list is empty, so it does not demand the snapshot.
        if (!plan->runs(node) && fn != &RenderPipeline::execute_stage_water) {
            record_frame_stage(node.c_str());
            continue;
        }
        if (fn)
            (this->*fn)(camera);
        if (fn == &RenderPipeline::execute_stage_opaque_snapshot)
            plan = &m_frame_plan;
        if (diagnostic_frame && node == "ground_decals") {
            // Include later deferred surfaces and decal contributors, then retire
            // attribution before SSAO, lighting and post-processing.
            DebugViewPass::end_frame(diagnostic_frame, make_debug_view_context(camera));
        }
    }
}

const std::vector<std::pair<std::string, RenderPipeline::StageExecutorFn>>&
RenderPipeline::stage_executor_table() {
    // Keep entries in the authored graph order for review. Dispatch resolves by node name.
    static const std::vector<std::pair<std::string, StageExecutorFn>> kTable = {
        {"shadow", &RenderPipeline::execute_stage_shadow},
        {"gbuffer", &RenderPipeline::execute_stage_gbuffer},
        {"plant_procgen", &RenderPipeline::execute_stage_plant_procgen},
        {"ground_decals", &RenderPipeline::execute_stage_ground_decals},
        {"ssao", &RenderPipeline::execute_stage_ssao},
        {"ssao_blur", &RenderPipeline::execute_stage_ssao_blur},
        {"lighting", &RenderPipeline::execute_stage_lighting},
        {"depth_blit_to_lighting", &RenderPipeline::execute_stage_depth_blit_to_lighting},
        {"skybox", &RenderPipeline::execute_stage_skybox},
        {"opaque_snapshot", &RenderPipeline::execute_stage_opaque_snapshot},
        {"water", &RenderPipeline::execute_stage_water},
        {"waterfall", &RenderPipeline::execute_stage_waterfall},
        {"glass_oit_accum", &RenderPipeline::execute_stage_glass_oit_accum},
        {"glass_oit_resolve", &RenderPipeline::execute_stage_glass_oit_resolve},
        {"god_rays_opaque_snapshot", &RenderPipeline::execute_stage_god_rays_opaque_snapshot},
        {"god_rays", &RenderPipeline::execute_stage_god_rays},
        {"foliage", &RenderPipeline::execute_stage_foliage},
        {"weather_opaque_snapshot", &RenderPipeline::execute_stage_weather_opaque_snapshot},
        {"weather_overlay", &RenderPipeline::execute_stage_weather_overlay},
        {"froxel_inject", &RenderPipeline::execute_stage_froxel_inject},
        {"froxel_integrate", &RenderPipeline::execute_stage_froxel_integrate},
        {"aerial", &RenderPipeline::execute_stage_aerial},
        {"taau_resolve", &RenderPipeline::execute_stage_taau_resolve},
        {"luminance_meter", &RenderPipeline::execute_stage_luminance_meter},
        {"particles", &RenderPipeline::execute_stage_particles},
        {"lightning_overlay", &RenderPipeline::execute_stage_lightning_overlay},
        {"final_blit", &RenderPipeline::execute_stage_final_blit},
        {"debug_view", &RenderPipeline::execute_stage_debug_view},
    };
    return kTable;
}

void RenderPipeline::execute_stage_shadow(const Camera& camera) {
    // 1. SHADOW PASS
    //  (T10): precompute light-space matrices (pipeline-private) + the
    // terrain-submit callback at the call site; the pass submits one per cascade.
    record_frame_stage("shadow");
    begin_gpu_pass_timer(GpuTimerPass::Shadow);
    {
        RenderContext shadow_ctx;
        shadow_ctx.frozen_replay = m_far_world_paired;
        shadow_ctx.registry = &m_render_registry;
        shadow_ctx.camera = &camera;
        shadow_ctx.time_seconds = m_wall_clock_time;
        shadow_ctx.frustum_planes = m_frame_prepared.frustum_planes;
        shadow_ctx.lod_view = LodView::FromProjection(static_cast<float>(m_screen_height),
                                                      m_frame_prepared.projection[1][1],
                                                      m_lod_policy,
                                                      m_gbuffer_pass->aiming_down_sights());
        shadow_ctx.world_system = m_frame_prepared.world_system;
        if (m_shadow_pass->tree_casters_enabled() && !m_far_world_paired &&
            m_frame_prepared.registry) {
            m_gbuffer_pass->prepare_shadow_casters(
                shadow_ctx, *m_frame_prepared.registry, tree_impostor_enabled());
        }
        m_shadow_pass->set_tree_caster_frame(
            camera.Position, m_wall_clock_time, !m_gbuffer_pass->shadow_caster_positions().empty());
        ShadowPassInput shadow_input;
        if (!m_far_world_paired && m_frame_prepared.registry &&
            m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Terrain) &&
            m_gbuffer_pass->prepare_held_items(shadow_ctx, *m_frame_prepared.registry)) {
            shadow_input.held_items = m_gbuffer_pass.get();
            shadow_input.cascade_detail = m_last_render_pass_stats.model_detail.shadow_cascades;
            shadow_input.static_model_texture_array = static_model_texture_array();
            shadow_input.static_model_tex = [this](const std::string& path) {
                return static_model_tex(path);
            };
        }
        shadow_input.light_space_matrices = get_light_space_matrices(camera);
        shadow_input.submit_terrain = make_terrain_submitter();
        shadow_input.terrain_revision = m_shadow_terrain_revision;
        // translucent occluders for the tint cascade.
        shadow_input.glass_items = &m_glass_pane_items;
        shadow_input.glass_vao = m_glass_quad_vao;
        // Amortised-cascade schedule inputs (ignored while every interval is one).
        // m_far_world_frame advances once per rendered frame, so replays and parity
        // dispatches of the same frame plan identically. Offscreen targets (previews,
        // captures) always refresh every cascade.
        shadow_input.frame_index = m_far_world_frame;
        shadow_input.camera_position = camera.Position;
        shadow_input.camera_forward = camera.Front;
        shadow_input.light_direction =
            glm::dot(m_sun.direction, glm::vec3(0.0f, -1.0f, 0.0f)) < 0.0f ? m_moonLightDir
                                                                           : m_sun.direction;
        shadow_input.resize_generation = m_resize_generation;
        shadow_input.force_full_refresh = m_offscreen_target_active;
        // Startup establishes reversed Z; scene stages retain that convention.
        // dispatch_stages establishes depth writes/testing and back-face culling.
        const ShadowPass::CallerState caller{.depth = {.function = Rhi::DepthCompare::Greater,
                                                       .write_mask = true,
                                                       .test_enabled = true},
                                             .clip_origin = Rhi::ClipOrigin::LowerLeft,
                                             .clip_depth = Rhi::ClipDepth::ZeroToOne,
                                             .clear_depth = 0.0,
                                             .cull_face = Rhi::CullFace::Back,
                                             .cull_enabled = true};
        const auto& map = m_shadow_pass->shadow_map();
        if (m_far_world_paired || m_gpu_timers_suppressed || DebugViewPass::replaying() ||
            GBufferDiagnosticCapture::Current() || m_terrain_coverage_enabled ||
            m_far_world_full_manifest) {
            m_mdi_stream.reset_occlusion();
        } else {
            m_mdi_stream.begin_occlusion({.resources = &m_render_registry,
                                          .depth = map.targets.depth,
                                          .width = map.resolution,
                                          .height = map.resolution,
                                          .frame = m_far_world_frame,
                                          .resize = m_resize_generation,
                                          .eye = camera.Position,
                                          .forward = camera.Front,
                                          .cascades = shadow_input.light_space_matrices});
        }
        const Rhi::TerrainStream::PrimitiveScope primitives(m_mdi_stream);
        const auto shadow_stats = m_shadow_pass->execute(shadow_ctx, shadow_input, caller);
        for (std::size_t i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
            m_last_render_pass_stats.shadow_cascade_visible_chunks[i] =
                shadow_stats[i].visible_chunks;
            m_last_render_pass_stats.shadow_cascade_draws[i] += shadow_stats[i].draws;
            m_last_render_pass_stats.shadow_draws += shadow_stats[i].draws;
            m_last_render_pass_stats.shadow_indices_drawn += shadow_stats[i].indices;
        }
    }
    end_gpu_pass_timer(GpuTimerPass::Shadow);
    m_cpu_frame_shadow = std::chrono::steady_clock::now(); //
    glViewport(0,
               0,
               static_cast<GLsizei>(m_internal_width),
               static_cast<GLsizei>(m_internal_height)); // scene renders at internal res
}

void RenderPipeline::load_surface_profiles() {
    auto& frame = m_surfaceWeather;
    frame.profiles.clear();
    const auto finish = [&](const char* name, double retention) {
        frame.profiles[name] = glm::vec4(static_cast<float>(retention), 0.32f, -0.20f, 0.004f);
    };
    finish("matte_dielectric", LUMINUMBRA_RETENTION_matte_dielectric);
    finish("painted_worn_metal", LUMINUMBRA_RETENTION_painted_worn_metal);
    finish("glass", LUMINUMBRA_RETENTION_glass);
    Filesystem::ContentInput input(m_root_path / "data/common/physical_materials.json");
    if (input) {
        const std::string bytes(std::istreambuf_iterator<char>(input), {});
        const auto registry = Materials::PhysicalMaterialRegistry::Parse(bytes);
        for (const auto& material : registry.Materials()) {
            const auto& wet = material.wetness;
            frame.profiles[material.id] = {
                wet.retention, wet.darkening, wet.roughnessDelta, wet.dryingRatePerS};
        }
    }
    frame.ground = glm::mat4(frame.Profile("stone"),
                             frame.Profile("soil"),
                             frame.Profile("fibre"),
                             frame.Profile("soil"));
}

void RenderPipeline::prepare_ground_contact(const Camera& camera) {
    auto& contact = m_surfaceWeather.contact;
    contact = glm::vec4(0);
    const auto* world = m_frame_prepared.world_system;
    if (m_terrain_layer_means.empty() || !world)
        return;
    if (m_ground_patch_world != world) {
        m_ground_patch.Invalidate();
        m_ground_patch_world = world;
    }
    // A paired replay must see exactly the ground of the frame it repeats.
    const bool changed =
        !m_far_world_paired &&
        m_ground_patch.Follow({camera.Position.x, camera.Position.z}, [&](float x, float z) {
            const float height = world->GetTerrainHeightAt(x, z);
            const auto id = static_cast<std::size_t>(
                World::MarchingCubes::TerrainSurfaceMaterialAt(*world, x, z, height));
            const auto& lut = m_material_texture_lut;
            const int layer = id < lut.texture_layer.size() ? lut.texture_layer[id] : -1;
            if (layer < 0 || static_cast<std::size_t>(layer) >= m_terrain_layer_means.size())
                return glm::vec4(0, 0, 0, GroundPatch::unknown);
            const glm::vec3 mean(m_terrain_layer_means[static_cast<std::size_t>(layer)]);
            return glm::vec4(mean * lut.albedo_scale[id] * lut.albedo_tint[id], height);
        });
    if ((changed || !m_ground_patch_texture) &&
        !m_ground_patch_texture.upload(m_ground_patch.Texels(), GroundPatch::side))
        return;
    m_ground_patch_texture.bind();
    contact = {camera.Position.x, camera.Position.z, GroundPatch::reach, 1.0f};
}

void RenderPipeline::prepare_surface_weather(const Camera& camera) {
    const auto weather =
        ResolveWeatherOverlayState(m_weather_state, m_weather_type, m_weather_intensity);
    auto& frame = m_surfaceWeather;
    frame.Prepare(weather.surface, weather.wetness);
    frame.snow_cover = m_snowCover;
    auto& local = frame.local;
    local.roof = glm::vec4(0);
    if (!weather.surface.tick && weather.wetness <= 0.0f && m_snowCover <= .001f)
        return;

    local.Terrain({camera.Position.x, camera.Position.z}, [&](float x, float z) {
        return m_frame_prepared.world_system->GetTerrainHeightAt(x, z);
    });
    m_gbuffer_pass->prepare_static_props(*m_frame_prepared.registry, m_far_world_paired);
    m_gbuffer_pass->shelter_ground(local, glm::vec4(m_treeImpostorCenter, m_treeImpostorRadius));

    constexpr float step = LocalPrecipitation::step;
    const float left = local.roof.x;
    const float top = local.roof.y;
    if (m_authored_draws) {
        for (const auto& draw : m_authored_draws->draws) {
            const auto& box = draw.world_bounds;
            if (box.maximum[0] < left || box.maximum[2] < top || box.minimum[0] > left + 3 * step ||
                box.minimum[2] > top + 3 * step)
                continue;
            for (int row = 0; row < 4; ++row) {
                for (int col = 0; col < 4; ++col) {
                    const float x = left + step * static_cast<float>(col);
                    const float z = top + step * static_cast<float>(row);
                    if (box.minimum[0] <= x && x <= box.maximum[0] && box.minimum[2] <= z &&
                        z <= box.maximum[2])
                        local.heights[row][col] =
                            std::max(local.heights[row][col], static_cast<float>(box.maximum[1]));
                }
            }
        }
    }
}

void RenderPipeline::execute_stage_gbuffer(const Camera& camera) {
    prepare_surface_weather(camera);
    prepare_ground_contact(camera);
    entt::registry& registry = *m_frame_prepared.registry;
    glm::vec4 frustum_planes[6];
    std::memcpy(frustum_planes, m_frame_prepared.frustum_planes, sizeof(frustum_planes));

    // 2. GEOMETRY / G-BUFFER PASS (-T11: routed through the RenderContext seam).
    record_frame_stage("gbuffer");
    begin_gpu_pass_timer(GpuTimerPass::GBuffer);
    const PerfLeverProbe::Interval timing(PerfLeverProbe::Pass::GBuffer);
    {
        RenderContext gbuffer_ctx = make_gbuffer_context(camera, frustum_planes);
        gbuffer_ctx.frozen_replay = m_far_world_paired;
        GBufferPassInput gbuffer_input;
        if (m_gpu_timers_suppressed || m_far_world_paired) {
            gbuffer_input.motion = GBufferPassInput::MotionPublication::Replay;
            gbuffer_ctx.prev_view_proj = m_far_world_pair_prev_view_proj;
            gbuffer_ctx.prev_time = m_far_world_pair_prev_time;
        } else {
            gbuffer_input.motion = GBufferPassInput::MotionPublication::FrameEnd;
        }
        gbuffer_input.texture_pool = texture_pool_meter().config;
        if (m_farlod) {
            auto& live = m_farlod->submitted_live_terrain();
            live.clear();
            gbuffer_input.submitted_live_terrain = &live;
            gbuffer_input.resident_live_terrain = &m_farlod->resident_live_terrain();
        }
        m_authored_view.reset();
        if (m_authored_draws && !m_authored_draws->draws.empty()) {
            if (m_taau_enabled || m_render_scale != 1.0f)
                throw std::invalid_argument(
                    "Authored static draws require scale 1 and TAAU disabled");
            RenderViewDescription description;
            const glm::mat4 view = camera.GetViewMatrix();
            const glm::mat4 projection =
                gbuffer_ctx.far_world_ladder
                    ? gbuffer_ctx.gbuffer_projection
                    : camera.GetProjectionMatrix(static_cast<int>(m_screen_width),
                                                 static_cast<int>(m_screen_height));
            for (size_t i = 0; i < 16; ++i) {
                description.view[i] = glm::value_ptr(view)[i];
                description.projection[i] = glm::value_ptr(projection)[i];
            }
            description.width = m_screen_width;
            description.height = m_screen_height;
            description.near_plane = camera.GetNearPlane();
            description.far_plane = camera.GetFarPlane();
            description.revision =
                1; // Per-frame value; external capture host owns revision publication.
            m_authored_view = std::make_unique<RenderView>(RenderView::Validate(description));
            gbuffer_input.authored_draws = m_authored_draws;
            gbuffer_input.authored_view = m_authored_view.get();
        }
        // G-buffer submission also records the successful live draws supporting props.
        // Shadow submission keeps the same cull/draw sequence without publishing support.
        gbuffer_input.submit_terrain_chunks =
            [this](const glm::vec4(&planes)[6]) -> TerrainSubmitStats {
            auto& visible_chunks = m_visible_chunk_scratch;
            visible_chunks.clear();
            m_hierarchicalCuller.CullHierarchical(planes, visible_chunks);
            if (m_terrain_coverage_enabled && !m_far_world_paired) {
                m_terrain_coverage_live_submit_observed = true;
                m_terrain_coverage_visible.clear();
                for (const auto* chunk : visible_chunks) {
                    m_terrain_coverage_visible.insert(chunk->id);
                }
            }
            std::size_t draws = 0;
            std::size_t indices = 0;
            draw_chunks_mdi(visible_chunks, draws, indices);
            if (m_farlod) {
                auto& live = m_farlod->submitted_live_terrain();
                // Only successful MDI commands have origins; zero draws ignores stale scratch.
                live.assign_origins(std::span<const glm::vec4>(m_mdi_origin_scratch.data(), draws));
            }
            return TerrainSubmitStats{visible_chunks.size(), draws, indices};
        };
        gbuffer_input.far_selection = m_frame_far_selection;
        // Full-manifest qualification and paired replay require every draw.
        gbuffer_input.session_visibility =
            m_far_session && m_far_session->controller && !m_far_world_full_manifest &&
            !m_far_world_paired && !m_offscreen_target_active && !m_terrain_coverage_enabled;
        gbuffer_input.legacy_far = legacy_far_compatibility();
        if (m_frame_far_selection.effective == FarWorldMode::Ladder)
            gbuffer_input.ladder_terrain_coverage = &m_far_world->TerrainCoverage();
        if (m_frame_far_selection.effective == FarWorldMode::Ladder)
            gbuffer_input.submit_ladder = [this, &camera](const FarWorldPrepareDraw& prepare) {
                // The renderer is GL-free, so its debug group lives at the call site.
                PassGl::ScopedDebugGroup group("far_world");
                const auto begin = std::chrono::steady_clock::now();
                const Rhi::TerrainStream::FarScope far_scope(m_mdi_stream);
                const auto result = m_far_world->Submit(
                    {camera.Position.x, camera.Position.y, camera.Position.z}, prepare);
                m_last_render_pass_stats.cpu_far_submit_ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              begin)
                        .count();
                m_last_render_pass_stats.far_mdi_commands = result.mdi_commands;
                m_last_render_pass_stats.far_mdi_indices = result.mdi_indices;
                return result;
            };
        gbuffer_input.gpu_instances = !m_far_world_paired;
        gbuffer_input.root_path = m_root_path;
        gbuffer_input.static_model_texture_array = static_model_texture_array();
        gbuffer_input.static_model_normal_array = static_model_normal_array();
        gbuffer_input.static_model_surface_array = static_model_surface_array();
        gbuffer_input.static_model_tex = [this](const std::string& mesh_path) {
            return static_model_tex(mesh_path);
        };
        gbuffer_input.tree_impostor_enabled = tree_impostor_enabled();
        gbuffer_input.tree_impostor_images = m_treeImpostorImages;
        gbuffer_input.tree_variant_images = m_treeVariantImages;
        gbuffer_input.shared_tree_impostors = m_sharedTreeImpostors;
        gbuffer_input.tree_impostor_range = m_treeImpostorRange;
        gbuffer_input.tree_impostor_grid = tree_impostor_grid();
        gbuffer_input.tree_impostor_radius = tree_impostor_radius();
        gbuffer_input.tree_impostor_center = tree_impostor_center();
        const GBufferPass::CallerState caller{.cull_enabled = GL_TRUE};
        if (m_far_world_paired || m_gpu_timers_suppressed || DebugViewPass::replaying() ||
            GBufferDiagnosticCapture::Current() || m_terrain_coverage_enabled ||
            m_far_world_full_manifest) {
            m_mdi_stream.reset_occlusion();
        } else {
            m_mdi_stream.begin_occlusion({.resources = &m_render_registry,
                                          .depth = m_render_registry.texture("gbuffer_depth"),
                                          .width = gbuffer_ctx.internal_w(),
                                          .height = gbuffer_ctx.internal_h(),
                                          .frame = m_far_world_frame,
                                          .resize = m_resize_generation,
                                          .eye = camera.Position,
                                          .forward = camera.Front,
                                          .projection = gbuffer_ctx.gbuffer_projection,
                                          .view = camera.GetViewMatrix()});
        }
        const Rhi::TerrainStream::PrimitiveScope primitives(m_mdi_stream);
        const GBufferDrawStats gstats =
            m_gbuffer_pass->execute(gbuffer_ctx, registry, gbuffer_input, caller);
        if (gstats.refusal != FarWorldRefusal::None)
            m_frame_far_selection.refusal = gstats.refusal;
        // Held totals already include every scheduled depth layer.
        m_last_render_pass_stats.instances = gstats.instances;
        m_last_render_pass_stats.held_items = gstats.held_items;
        m_last_render_pass_stats.model_detail.gbuffer.merge(gstats.model_detail);
        m_last_render_pass_stats.terrain_visible_chunks = gstats.terrain_visible_chunks;
        m_last_render_pass_stats.terrain_draws += gstats.terrain_draws;
        m_last_render_pass_stats.terrain_indices_drawn += gstats.terrain_indices;
        m_last_render_pass_stats.far_region_draws += gstats.far_region_draws;
        m_last_render_pass_stats.far_indices_drawn += gstats.far_indices;
        m_last_render_pass_stats.skinned_draws += gstats.skinned_draws;
        m_last_render_pass_stats.skinned_indices_drawn += gstats.skinned_indices;
        m_last_render_pass_stats.static_prop_draws += gstats.static_prop_draws;
        m_last_render_pass_stats.static_prop_triangles += gstats.static_prop_triangles;
        m_last_render_pass_stats.authored_draws += gstats.authored_draws;
        m_last_render_pass_stats.authored_indices_drawn += gstats.authored_indices;
    }
    if (!m_far_world_paired)
        m_far_world->CaptureDiagnostic(m_frame_far_selection,
                                       m_far_world_frame,
                                       {camera.Position.x, camera.Position.y, camera.Position.z},
                                       camera.GetFarPlane(),
                                       m_far_world_advanced,
                                       m_last_render_pass_stats.far_region_draws,
                                       m_last_render_pass_stats.far_indices_drawn,
                                       m_far_world_epoch);
    m_cpu_frame_gbuf = std::chrono::steady_clock::now(); //
}

void RenderPipeline::execute_stage_plant_procgen(const Camera& camera) {
    {
        PassGl::ScopedDebugGroup group("plant_procgen");
        // 2a.  (render.plant_procgen): draw the procedural plants into the
        // SAME G-buffer the static meshes just wrote. The combined world-space mesh
        // is baked + pushed by the client (set_plants); OFF by default, so this is a
        // no-op (zero GL work) and the render is byte-identical. Bind the G-buffer
        // FBO + its surface outputs and depth-test (GL_GREATER) so the plants occlude /
        // are occluded correctly, mirroring the far-field injection below.
        // NOTE : the GBuffer GPU-timer bracket spans gbuffer -> plant_procgen (it
        // opened in execute_stage_gbuffer and closes here) — preserved verbatim.
        record_frame_stage("plant_procgen");
        if (m_plant_procgen_pass && m_plant_procgen_pass->enabled() &&
            m_plant_procgen_pass->index_count() > 0) {
            glBindFramebuffer(GL_FRAMEBUFFER, m_gbuffer_pass->gbuffer().fbo_id);
            const GLenum pp_bufs[] = {GL_COLOR_ATTACHMENT0,
                                      GL_COLOR_ATTACHMENT1,
                                      GL_COLOR_ATTACHMENT2,
                                      GL_COLOR_ATTACHMENT3,
                                      GL_NONE,
                                      GL_COLOR_ATTACHMENT5};
            PreserveReplayObject(ReplayObjectKind::Framebuffer, m_gbuffer_pass->gbuffer().fbo_id);
            // A nearer plant must also occlude any emission behind it.
            glDrawBuffers(m_gbuffer_pass->gbuffer().authored_texture ? 6 : 4, pp_bufs);
            glViewport(0,
                       0,
                       static_cast<GLsizei>(m_internal_width),
                       static_cast<GLsizei>(m_internal_height)); // into internal G-buffer
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_GREATER);
            glDepthMask(GL_TRUE);
            glDisable(GL_CULL_FACE); // procgen branches/leaves are 2-sided
            RenderContext plant_ctx = make_plant_context();
            m_plant_procgen_pass->execute(plant_ctx, camera);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
    }
    finish_gbuffer_stage();
}

void RenderPipeline::finish_gbuffer_stage() {
    end_gpu_pass_timer(GpuTimerPass::GBuffer);
    glBindVertexArray(0); // Unbind after gbuffer pass
    glDisable(GL_CULL_FACE);
}

void RenderPipeline::execute_stage_ground_decals(const Camera& camera) {
    PassGl::ScopedDebugGroup group("ground_decals");
    // Blend ground traces into albedo before the additive pheromone trails.
    // Both mirrors are client-only and share the G-buffer projection.
    record_frame_stage("ground_decals");
    if (m_ground_decal_pass && m_ground_decal_pass->active()) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_gbuffer_pass->gbuffer().fbo_id);
        const GLenum gd_bufs[1] = {GL_COLOR_ATTACHMENT2}; // albedo only
        PreserveReplayObject(ReplayObjectKind::Framebuffer, m_gbuffer_pass->gbuffer().fbo_id);
        glDrawBuffers(1, gd_bufs);
        glViewport(0,
                   0,
                   static_cast<GLsizei>(m_internal_width),
                   static_cast<GLsizei>(m_internal_height)); // into internal G-buffer
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        RenderContext decal_ctx = make_ground_decal_context(camera);
        for (const bool trace : {true, false}) {
            if (trace && !m_ground_decal_pass->traces_active())
                continue;
            glBlendFuncSeparate(GL_SRC_ALPHA,
                                trace ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE,
                                trace ? GL_ZERO : GL_SRC_ALPHA,
                                GL_ONE);
            m_ground_decal_pass->execute(decal_ctx, trace);
        }
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        const GLenum gd_restore[4] = {
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        glDrawBuffers(4, gd_restore);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    // Box decals: albedo + reoriented normal + roughness delta (docs/decals.md, {#decals}).
    // active() is false for an empty set or quality Off, so such scenes issue no GL call here.
    if (m_decal_box_pass && m_decal_box_pass->active()) {
        PreserveReplayObject(ReplayObjectKind::Framebuffer, m_gbuffer_pass->gbuffer().fbo_id);
        m_decal_box_pass->execute(
            make_ground_decal_context(camera), m_gbuffer_pass->gbuffer(), camera.GetViewMatrix());
    }
}

void RenderPipeline::execute_stage_ssao(const Camera& camera) {
    // 3. SSAO PASS (-T02: routed through the RenderContext seam).
    // (: the ssao/ssao_blur pair each build their own ctx — make_ssao_context is
    // a pure projection of frame-stable pipeline state, so rebuild == the old reuse.)
    {
        RenderContext ctx = make_ssao_context(camera);
        record_frame_stage("ssao");
        begin_gpu_pass_timer(GpuTimerPass::Ssao);
        m_ssao_pass->execute_ssao(ctx);
        m_last_render_pass_stats.ssao_draws++;
        end_gpu_pass_timer(GpuTimerPass::Ssao);
        glBindVertexArray(0); // Unbind after SSAO
    }
}

void RenderPipeline::execute_stage_ssao_blur(const Camera& camera) {
    {
        RenderContext ctx = make_ssao_context(camera);
        record_frame_stage("ssao_blur");
        begin_gpu_pass_timer(GpuTimerPass::SsaoBlur);
        m_ssao_pass->execute_blur(ctx);
        m_last_render_pass_stats.ssao_blur_draws++;
        end_gpu_pass_timer(GpuTimerPass::SsaoBlur);
        glBindVertexArray(0); // Unbind after SSAO blur
    }
}

void RenderPipeline::execute_stage_lighting(const Camera& camera) {
    // 4. LIGHTING PASS (Renders to m_lighting_fbo) — -T12 RenderContext seam.
    glEnable(GL_CULL_FACE);
    // Built ONCE per dispatch and kept as m_frame_lighting_ctx: the same ctx is
    // reused by the opaque-copy (step 7) and lightning-overlay (step 8b) stages —
    // the fields they read are frame-stable, so reuse == rebuild (the pre-split
    // code built it once at function scope for exactly this reuse).
    // make_lighting_context also runs the hoisted shadow-cascade fixup (CPU-only,
    // render-neutral) before the GPU timer.
    record_frame_stage("lighting");
    m_frame_lighting_ctx = make_lighting_context(camera);
    begin_gpu_pass_timer(GpuTimerPass::Lighting);
    // G-buffer establishes depth testing; plant/decal stages retain or restore it,
    // SSAO only changes bindings, and diagnostic replay restores its entry state.
    LightingPass::CallerState caller{.depth_test_enabled = true};
    if (m_frame_lighting_ctx.far_world_ladder && !m_far_world_paired) {
        caller.terrain = &m_far_world->TerrainCoverage();
        // Use the clock-derived geometric sun. The atmosphere LUT can still be
        // displaying a previous frame while the next sky view is in flight.
        caller.sun_travel = ComputeSunGeometry(m_timeOfDay, m_seasonSunDeclination).direction;
    }
    const bool sky_replaces_color = m_cloud_quality > 0 && m_halfres_cloud.fbo &&
                                    m_cloud_composite_shader && m_cloud_composite_shader->IsValid();
    m_lighting_pass->execute(m_frame_lighting_ctx, caller, sky_replaces_color);
    end_gpu_pass_timer(GpuTimerPass::Lighting);
    glBindVertexArray(0); // Unbind after lighting pass
}

void RenderPipeline::execute_stage_depth_blit_to_lighting(const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL depth_blit_to_lighting");
    (void)camera;
    // 5. COPY DEPTH TO LIGHTING FBO SO SKYBOX AND WATER SHARE THE G-BUFFER OCCLUSION
    record_frame_stage("depth_blit_to_lighting");
    begin_gpu_pass_timer(GpuTimerPass::DepthBlitToLighting);
    // Both attachments are internal-sized. Keep the read/draw bindings even
    // when the deferred draw already populated the depth attachment.
    const Rhi::Extent extent{m_internal_width, m_internal_height};
    (void)Rhi::current_device().graphics().copy_depth({m_render_registry,
                                                       m_render_registry.fbo("gbuffer_fbo"),
                                                       m_render_registry.lit_scene().target,
                                                       extent,
                                                       extent},
                                                      m_lighting_pass->depth_copied_from_gbuffer());
    end_gpu_pass_timer(GpuTimerPass::DepthBlitToLighting);
}

void RenderPipeline::execute_stage_skybox(const Camera& camera) {
    // 6. SKYBOX / SKY-DOME PASS (Renders to m_lighting_fbo before transparent water blends)
    // build the skybox ctx AFTER the gbuffer->lighting depth
    // blit (step 5) so the adopted handles + state match the production sequence.
    record_frame_stage("skybox");
    begin_gpu_pass_timer(GpuTimerPass::Skybox);
    RenderContext skybox_ctx = make_skybox_context(camera);
    // Lighting explicitly enables culling; neither lighting nor the depth blit changes it.
    // Both cloud-resolution paths therefore enter the dome with culling enabled.
    if (m_cloud_quality > 0 && m_halfres_cloud.fbo && m_cloud_composite_shader &&
        m_cloud_composite_shader->IsValid()) {
        // Render-optimization (cloud-raymarch-optimization, ): raymarch the
        // sky dome at reduced resolution, then depth-mask-composite it into the
        // lighting FBO. The expensive cloud march pays for 1/4 (half) or 1/16
        // (quarter) of the fragments.  (no world_hash impact); sky
        // pixels only (scene depth == far plane), reproducing the legacy GL_GEQUAL
        // sky mask. Quality 0 takes the byte-identical legacy path below.
        //
        // (a) Dome -> reduced-res FBO. No depth attachment / depth test off: the
        //     dome fills every texel (the sky mask is reapplied at composite time).
        begin_gpu_pass_timer(GpuTimerPass::CloudDome);
        const auto target =
            GlResources::import_target(m_render_registry, "cloud_halfres", m_halfres_cloud.fbo);
        const bool reused =
            m_skybox_pass->execute_dome(skybox_ctx,
                                        camera,
                                        {.cull_enabled = true,
                                         .target = target,
                                         .extent = {m_halfres_cloud.width, m_halfres_cloud.height},
                                         .reduced = true},
                                        m_halfres_cloud.color_texture);
        end_gpu_pass_timer(GpuTimerPass::CloudDome);
        begin_gpu_pass_timer(GpuTimerPass::CloudComposite);
        const auto clouds = GlResources::import_texture(
            m_render_registry, "cloud_halfres", m_halfres_cloud.color_texture);
        SkyboxPass::composite(skybox_ctx, *m_cloud_composite_shader, clouds);
        // A reused dome still contributes one sky draw through the composite.
        if (reused)
            ++m_last_render_pass_stats.skybox_draws;
        end_gpu_pass_timer(GpuTimerPass::CloudComposite);
    } else {
        begin_gpu_pass_timer(GpuTimerPass::CloudDome);
        m_skybox_pass->execute(skybox_ctx,
                               camera,
                               false,
                               {.cull_enabled = true,
                                .target = skybox_ctx.fullscreen.scene.target,
                                .extent = {m_internal_width, m_internal_height}});
        end_gpu_pass_timer(GpuTimerPass::CloudDome);
    }
    end_gpu_pass_timer(GpuTimerPass::Skybox);
}

Rendering::RenderGraphPlan RenderPipeline::plan_frame_passes() const {
    const auto& schedule = frame_schedule(m_gbuffer_pass->gbuffer().authored_texture != 0);
    Rendering::FrameGraphFacts facts;
    facts.water_has_draws = !m_frame_water_input.draw_items.empty();
    facts.glass_has_work =
        (!m_glass_pane_items.empty() && m_glass_quad_vao != 0) || m_gbuffer_pass->static_glass();
    // The resolve stage needs the fullscreen quad and a usable shader. A resolve shader that
    // exists but failed to build can never run; a missing one is still created lazily by the
    // accumulation stage, so it does not count as unavailable.
    const std::unique_ptr<Shader>& resolve_shader = m_glass_oit_pass->resolve_shader();
    facts.glass_can_resolve =
        m_screen_quad_vao != 0 && !(resolve_shader && !resolve_shader->IsValid());
    // A diagnostic capture records the accumulation draws and reports an unavailable resolve.
    facts.glass_capture_active = GBufferDiagnosticCapture::Current() != nullptr;
    facts.snapshot_read_outside = m_terrain_coverage_enabled || m_water_visibility_capture_enabled;
    facts.weather_overlay_runs = weather_overlay_will_run();
    facts.god_rays_run = m_god_rays_pass->can_execute(m_frame_god_rays_ctx);
    facts.aerial_runs = m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Aerial);
    facts.froxels_enabled = drawn_volumetric_quality() > 0;
    facts.lighting_readback = m_terrain_coverage_enabled;
    facts.force_snapshot = !PerformanceLevers().Enabled(PerfLever::OpaqueCopyPrune);
    facts.deferred_only = m_frame_deferred_only;
    return schedule.graph.plan_frame(schedule.order, Rendering::BuildFrameGraphInputs(facts));
}

void RenderPipeline::execute_stage_opaque_snapshot(const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL opaque_snapshot");
    // Prepare once in the original chunk order, before deciding whether to copy.
    const auto& renderable_chunk_snapshots = m_frame_prepared.renderable_chunk_snapshots;
    // The timing fixture needs a dry input even if a distant streamed chunk
    // contains water. Keep the graph, water pass and both skip decisions live.
    m_frame_water_input.draw_items.clear();
    if (!PerfLeverProbe::current &&
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Water)) {
        for (const auto& chunk : renderable_chunk_snapshots) {
            auto it = m_water_render_data.find(chunk.id);
            if (it != m_water_render_data.end() &&
                WaterPreparationDrawConsumes(it->second.element_count) &&
                (m_frame_far_selection.effective != FarWorldMode::Ladder ||
                 it->second.PresentedLadderWaterEligible(m_water_pass->shader() &&
                                                         m_water_pass->shader()->IsValid()))) {
                glm::mat4 model = glm::translate(
                    glm::mat4(1.0f),
                    glm::vec3(chunk.coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z)));
                m_frame_water_input.draw_items.push_back(
                    {model, it->second.vao_id, it->second.element_count});
            }
        }
    }
    // 7. SNAPSHOT THE LIT OPAQUE+SKY SCENE, THEN WATER PASS BLENDS OVER IT.
    // Water keeps depth writes off for transparency. Drawing the sky first prevents
    // cloud/aurora sky pixels from overwriting water over far-depth/background
    // samples while still giving refraction a stable pre-water color source.
    record_frame_stage("opaque_snapshot");
    // Water and glass read this pre-water snapshot; rays and weather refresh it at their own
    // stages. Terrain capture reads it from outside the graph. The graph declares those reads,
    // so the copy is pruned exactly when no live stage consumes it.
    m_frame_god_rays_ctx = make_god_rays_context(camera);
    m_frame_god_rays_ctx.transparency = m_transparency;
    auto frame_plan = plan_frame_passes();
    // Frozen replay borrows the already admitted targets and restores the original plan.
    if (!m_far_world_paired && (frame_plan.live != m_frame_plan.live ||
                                frame_plan.external_outputs != m_frame_plan.external_outputs ||
                                frame_plan.unknown_inputs != m_frame_plan.unknown_inputs)) {
        m_transient_plan_valid = false;
    }
    m_frame_plan = std::move(frame_plan);
    if (!m_far_world_paired)
        refresh_transient_target_plan();

    const PerfLeverProbe::Interval timing(PerfLeverProbe::Pass::OpaqueSnapshot);
    const bool snapshot_pruned = m_frame_plan.prunes("opaque_snapshot");
    if (!snapshot_pruned) {
        begin_gpu_pass_timer(GpuTimerPass::OpaqueSnapshot);
        m_lighting_pass->copy_lighting_color_to_opaque_texture(m_frame_lighting_ctx);
        end_gpu_pass_timer(GpuTimerPass::OpaqueSnapshot);
    }
}

void RenderPipeline::execute_stage_water(const Camera& camera) {
    glBindFramebuffer(GL_FRAMEBUFFER, m_lighting_pass->lighting_fbo().fbo_id);
    record_frame_stage("water");
    if (m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Water)) {
        // Consume the chunk-ordered list prepared before the opaque snapshot.
        RenderContext water_ctx = make_water_context(camera);
        const auto& water_input = m_frame_water_input;
        begin_gpu_pass_timer(GpuTimerPass::Water);
        const WaterDrawStats water_stats = m_water_pass->execute(
            water_ctx, water_input, camera, m_water_visibility_capture_enabled);
        m_last_render_pass_stats.water_draws += water_stats.water_draws;
        m_last_render_pass_stats.water_indices_drawn += water_stats.water_indices;
        end_gpu_pass_timer(GpuTimerPass::Water);
        glBindVertexArray(0); // Unbind after water pass
    }
}

const WaterVisibilityMask& RenderPipeline::water_visibility_mask() const {
    if (!m_water_visibility_capture_enabled ||
        !m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Water)) {
        static const WaterVisibilityMask empty;
        return empty;
    }
    return m_water_pass->visibility_mask();
}

void RenderPipeline::execute_stage_waterfall(const Camera& camera) {
    PassGl::ScopedDebugGroup group("waterfall");
    record_frame_stage("waterfall");
    const RenderContext ctx = make_waterfall_context(camera);
    m_waterfall_pass->execute(ctx);
}

void RenderPipeline::refresh_transient_target_plan() {
    if (m_transient_plan_valid && m_transient_plan_generation == m_resize_generation) {
        return;
    }
    const auto& schedule = frame_schedule(m_gbuffer_pass->gbuffer().authored_texture != 0);
    std::vector<Rendering::TransientTargetDesc> targets;
    auto add = [&targets](const char* resource, const TextureDesc& desc) {
        Rendering::TransientTargetDesc target;
        target.resource = resource;
        target.shape = {desc.width,
                        desc.height,
                        desc.depth,
                        desc.layers,
                        desc.internal_format,
                        desc.min_filter,
                        desc.mag_filter,
                        desc.wrap_s,
                        desc.wrap_t,
                        desc.wrap_r};
        target.bytes = RenderResourceRegistry::texture_allocation_bytes(desc);
        target.history = desc.lifetime == ResourceLifetime::History;
        targets.push_back(std::move(target));
    };
    // The AO targets as the SSAO pass allocated them.
    if (const TextureDesc* raw = m_render_registry.owned_texture_desc("ssao_raw")) {
        add("ssao.raw", *raw);
    }
    if (const TextureDesc* blur = m_render_registry.owned_texture_desc("ssao_blur")) {
        add("ssao.blur", *blur);
    }
    // The glass accumulation targets as GlassOitPass::create_targets allocates them: internal
    // extent, NEAREST, default wrap. The reveal shape equals the SSAO raw shape.
    TextureDesc oit;
    oit.width = m_internal_width;
    oit.height = m_internal_height;
    oit.min_filter = GL_NEAREST;
    oit.mag_filter = GL_NEAREST;
    oit.internal_format = GL_RGBA16F;
    oit.format = GL_RGBA;
    oit.type = GL_FLOAT;
    add("oit.accum", oit);
    oit.internal_format = GL_R16F;
    oit.format = GL_RED;
    add("oit.reveal", oit);
    // Aerial's optional volume read uses no storage when the analytic path runs alone.
    // Both volumes overlap in the integrate stage when enabled.
    if (m_frame_plan.runs("froxel_integrate")) {
        TextureDesc froxel;
        froxel.width = static_cast<u32>(Rendering::Froxel::kGridX);
        froxel.height = static_cast<u32>(Rendering::Froxel::kGridY);
        froxel.depth = static_cast<u32>(Rendering::Froxel::kGridZ);
        froxel.internal_format = GL_RGBA16F;
        froxel.format = GL_RGBA;
        froxel.type = GL_FLOAT;
        add("froxel.scatter", froxel);
        add("froxel.integrated", froxel);
    }

    m_transient_plan = Rendering::PlanFrameTransientTargets(schedule.graph, m_frame_plan, targets);
    for (const std::string& violation : m_transient_plan.violations) {
        LUMINUMBRA_CORE_ERROR("Transient render targets refused: {}", violation);
    }
    const auto previous_peak = m_transient_pool.stats().peak_unaliased_targets;
    const bool resized = m_transient_plan_generation != m_resize_generation;
    m_transient_pool.record(m_transient_plan);
    m_transient_plan_valid = true;
    m_transient_plan_generation = m_resize_generation;
    if (!resized && m_transient_pool.stats().peak_unaliased_targets == previous_peak)
        return;
    LUMINUMBRA_CORE_INFO("Transient render targets: {}, pooled bytes {} (high water {}), "
                         "declared bytes {}, physical bytes {} (high water {}), "
                         "peak objects {} / {} unaliased",
                         m_transient_plan.describe(),
                         m_transient_pool.stats().pooled_bytes,
                         m_transient_pool.stats().high_water_pooled_bytes,
                         m_transient_pool.stats().declared_bytes,
                         m_transient_pool.stats().physical_bytes,
                         m_transient_pool.stats().high_water_physical_bytes,
                         m_transient_pool.stats().peak_allocations,
                         m_transient_pool.stats().peak_unaliased_targets);
}

void RenderPipeline::execute_stage_glass_oit_accum(const Camera& camera) {
    PassGl::ScopedDebugGroup group("glass_oit_accum");
    record_frame_stage("glass_oit_accum");
    RenderContext ctx = make_glass_oit_context(camera);
    GlassOitPassInput input;
    input.glass_items = &m_glass_pane_items;
    input.glass_vao = m_glass_quad_vao;
    input.meshes = m_gbuffer_pass->static_glass();
    input.root_path = m_root_path;
    // A donor offer only applies at target creation. Retire an invalidated loan before
    // accumulation, even when the extent did not change. Replay uses its admitted MRT.
    if (!m_far_world_paired) {
        const bool reveal_reuses_ssao = m_transient_plan.donor_of("oit.reveal") == "ssao.raw";
        if (!reveal_reuses_ssao && m_glass_oit_pass->reveal_is_borrowed())
            m_glass_oit_pass->destroy_targets();
        m_glass_oit_pass->set_borrowed_reveal_target(
            reveal_reuses_ssao ? GlResources::texture_name(m_render_registry, "ssao_raw") : 0u);
    }
    m_glass_oit_pass->execute_accum(ctx, input);
    if (m_glass_oit_pass->accumulated()) {
        m_last_render_pass_stats.static_prop_draws += m_gbuffer_pass->prop_glass_draws();
        m_last_render_pass_stats.static_prop_glass_draws += m_gbuffer_pass->prop_glass_draws();
        m_last_render_pass_stats.static_prop_triangles += m_gbuffer_pass->prop_glass_triangles();
        m_last_render_pass_stats.model_detail.glass.merge(m_gbuffer_pass->glass_detail());
        m_last_render_pass_stats.held_items.main_triangles +=
            m_gbuffer_pass->held_glass_triangles();
    }
    if (input.meshes.authored && m_glass_oit_pass->accumulated()) {
        m_last_render_pass_stats.authored_draws += input.meshes.authored.draws;
        m_last_render_pass_stats.authored_indices_drawn += input.meshes.authored.indices;
    }
}

void RenderPipeline::execute_stage_glass_oit_resolve(const Camera& camera) {
    PassGl::ScopedDebugGroup group("glass_oit_resolve");
    record_frame_stage("glass_oit_resolve");
    RenderContext ctx = make_glass_oit_context(camera);
    GlassOitPassInput input;
    input.glass_items = &m_glass_pane_items;
    input.glass_vao = m_glass_quad_vao;
    input.meshes = m_gbuffer_pass->static_glass();
    input.root_path = m_root_path;
    m_glass_oit_pass->execute_resolve(ctx, input);
}

bool RenderPipeline::weather_overlay_will_run() const {
    const FrameBufferObject& lighting_fbo = m_lighting_pass->lighting_fbo();
    const bool overlay_will_run =
        m_weather_type != WeatherType::None && m_weather_intensity > 0.0f &&
        m_skybox_pass->weather_shader() && m_skybox_pass->weather_shader()->IsValid() &&
        lighting_fbo.fbo_id && lighting_fbo.opaque_color_texture && m_screen_quad_vao;
    return overlay_will_run;
}

void RenderPipeline::execute_stage_weather_opaque_snapshot(const Camera& camera) {
    PassGl::ScopedDebugGroup group("weather_opaque_snapshot");
    LUMIN_PROFILE_ZONE_N("GL weather_opaque_snapshot");
    // Snapshot the resolved scene including rays and grass for the common weather grade.
    RenderContext weather_ctx = make_skybox_context(camera);
    record_frame_stage("weather_opaque_snapshot");
    m_lighting_pass->copy_lighting_color_to_opaque_texture(weather_ctx);
}

void RenderPipeline::execute_stage_god_rays_opaque_snapshot(const Camera&) {
    PassGl::ScopedDebugGroup group("god_rays_opaque_snapshot");
    LUMIN_PROFILE_ZONE_N("GL god_rays_opaque_snapshot");
    record_frame_stage("god_rays_opaque_snapshot");
    m_lighting_pass->copy_lighting_color_to_opaque_texture(m_frame_god_rays_ctx);
}

void RenderPipeline::execute_stage_weather_overlay(const Camera& camera) {
    PassGl::ScopedDebugGroup group("weather_overlay");
    // 7a. WEATHER OVERLAY (owned by SkyboxPass): defer until after water so
    // screen-space rain/fog remains a full-scene composite while sky/cloud/aurora
    // still render before water.
    RenderContext weather_ctx = make_skybox_context(camera);
    weather_ctx.transparency = m_transparency;
    record_frame_stage("weather_overlay");
    m_skybox_pass->execute_weather_overlay(weather_ctx, camera);
    glBindVertexArray(0);
}

void RenderPipeline::execute_stage_froxel_inject(const Camera& camera) {
    record_frame_stage("froxel_inject");
    RenderContext ctx = make_froxel_context(camera);
    begin_gpu_pass_timer(GpuTimerPass::FroxelInject);
    if (!m_froxel_pass->execute_inject(ctx, m_root_path)) {
        m_volumetric_quality = 0;
    }
    end_gpu_pass_timer(GpuTimerPass::FroxelInject);
}

void RenderPipeline::prewarm_lazy_programs() {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.volumetric_quality = m_volumetric_quality;
    if (ctx.frozen_replay)
        return;

    // Group variants by the pass that owns their lifetime. Use the same builders
    // as first use so defines, validation, feature gates and failure latches agree.
    // Glass targets and the meter readback ring still wait for actual work.
    struct VariantGroup {
        const char* programs;
        void (*prewarm)(RenderPipeline&, const RenderContext&);
    };
    static constexpr VariantGroup kShaderVariantManifest[] = {
        {"sky_view,transmittance,multiscatter",
         [](RenderPipeline& pipeline, const RenderContext&) {
             pipeline.m_sky_lut.prewarm_gpu_compute();
         }},
        {"froxel_inject,froxel_integrate",
         [](RenderPipeline& pipeline, const RenderContext& context) {
             pipeline.m_froxel_pass->prewarm(context, pipeline.m_root_path);
         }},
        {"glass_oit,glass_oit_resolve",
         [](RenderPipeline& pipeline, const RenderContext& context) {
             pipeline.m_glass_oit_pass->prewarm(context, pipeline.m_root_path);
         }},
        {"lightning_overlay",
         [](RenderPipeline& pipeline, const RenderContext& context) {
             pipeline.m_lighting_pass->prewarm_lightning_overlay(context);
         }},
        {"instance_cull,hiz_pyramid",
         [](RenderPipeline& pipeline, const RenderContext&) {
             pipeline.m_gbuffer_pass->prewarm_instance_culling(pipeline.m_root_path);
             pipeline.m_mdi_stream.prewarm_occlusion(pipeline.m_root_path,
                                                     Core::ReadEnvironment("LUMIN_HIZ") != "0");
         }},
        {"luminance_reduce",
         [](RenderPipeline& pipeline, const RenderContext& context) {
             pipeline.m_luminance_meter_pass->prewarm(context, pipeline.m_root_path);
         }},
    };

    for (const auto& group : kShaderVariantManifest) {
        const auto before = AttributedGl::programs().creations();
        group.prewarm(*this, ctx);
        const auto created = AttributedGl::programs().creations() - before;
        if (created != 0)
            LUMINUMBRA_CORE_TRACE(
                "[shader-programs] prewarm variants={} created={}", group.programs, created);
    }
}

void RenderPipeline::execute_stage_froxel_integrate(const Camera& camera) {
    record_frame_stage("froxel_integrate");
    RenderContext ctx = make_froxel_context(camera);
    begin_gpu_pass_timer(GpuTimerPass::FroxelIntegrate);
    m_froxel_pass->execute_integrate(ctx);
    end_gpu_pass_timer(GpuTimerPass::FroxelIntegrate);
}

void RenderPipeline::execute_stage_aerial(const Camera& camera) {
    // 7b. AERIAL-PERSPECTIVE PASS: analytic distance-fog in-scatter
    // over the lit scene, wiring the dormant volumetric_lighting.frag. Reads the
    // SAME sky-view/transmittance LUT the skybox uses so the fog palette stays
    // coherent with the sky (warm pinks/oranges at low sun). Budget ≤ 0.3 ms.
    record_frame_stage("aerial");
    RenderContext aerial_ctx = make_aerial_context(camera);
    aerial_ctx.transparency = m_transparency;
    if (!m_far_world_paired)
        m_aerial_pass->set_froxel_input(drawn_volumetric_quality(),
                                        m_froxel_pass->integrated_texture());
    begin_gpu_pass_timer(GpuTimerPass::Aerial);
    m_aerial_pass->execute(aerial_ctx);
    end_gpu_pass_timer(GpuTimerPass::Aerial);
    glBindVertexArray(0);
}

void RenderPipeline::execute_stage_god_rays(const Camera&) {
    PassGl::ScopedDebugGroup group("god_rays");
    record_frame_stage("god_rays");
    m_god_rays_pass->execute(m_frame_god_rays_ctx);
}

void RenderPipeline::execute_stage_foliage(const Camera& camera) {
    // 7c. FOLIAGE PASS (, ): instanced ground-cover scatter blended
    // into the lit HDR target. Depth-tested against the scene depth (blitted into
    // the lighting FBO at step 5), so the cards occlude correctly. The scatter
    // instances are rebuilt by the scenario/client driver (the deterministic
    // placement hash + the  wind bridge) BEFORE this; here we only draw. A
    // no-op (zero GL draws) when foliage is disabled / empty, so all existing
    // visual gates stay byte-stable.  (one-way, never feeds the sim).
    record_frame_stage("foliage");
    if (m_foliage_pass &&
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Foliage)) {
        RenderContext foliage_ctx = make_foliage_context(camera);
        foliage_ctx.frozen_replay = m_far_world_paired;
        begin_gpu_pass_timer(GpuTimerPass::Foliage);
        // Skybox preserves culling; water/glass restore it enabled, waterfall
        // preserves it, and god rays only change depth/blend. Skipped stages retain it.
        const FoliagePass::CallerState caller{.cull_enabled = GL_TRUE};
        const std::size_t foliage_drawn = m_foliage_pass->execute(foliage_ctx, camera, caller);
        // Submission is observable even when the indirect count has no CPU readback.
        if (foliage_drawn > 0 || (!m_foliage_pass->frame_instance_count_known() &&
                                  m_foliage_pass->last_draw_calls() > 0)) {
            m_last_render_pass_stats.foliage_draws += m_foliage_pass->last_draw_calls();
            m_last_render_pass_stats.foliage_instances_drawn += foliage_drawn;
            m_last_render_pass_stats.foliage_instance_capacity =
                m_foliage_pass->instance_capacity();
            m_last_render_pass_stats.foliage_instance_count_known =
                m_foliage_pass->frame_instance_count_known();
        }
        end_gpu_pass_timer(GpuTimerPass::Foliage);
        glBindVertexArray(0);
    }
}

void RenderPipeline::execute_stage_taau_resolve(const Camera& camera) {
    (void)camera;
    //  TAAU : resolve the OPAQUE lit color BEFORE the transparent particle/lightning
    // composite. Transparents can't write the gbuffer motion-vector MRT, so a resolve placed
    // after them would temporally blend them along the opaque surface's motion (or zero for sky)
    // -> smeared rain streaks / ghosted bolt. Resolving first keeps history particle-free and lets
    // particles + lightning composite fresh on the stable resolved image. Flag-gated (render.taau);
    // OFF -> no-op. (Pre- this ran just before the blit; moving it up is render-only,
    // gate-neutral when TAAU is OFF, which is the default and what every visual gate runs with.)
    record_frame_stage("taau_resolve");
    if (m_taau_enabled) {
        RenderContext taau_ctx = make_taau_context();
        begin_gpu_pass_timer(GpuTimerPass::TaauResolve);
        m_taau_pass->execute(taau_ctx, m_far_world_paired ? &m_far_world_pair_taau : nullptr);
        end_gpu_pass_timer(GpuTimerPass::TaauResolve);
    }
}

void RenderPipeline::execute_stage_luminance_meter(const Camera& camera) {
    PassGl::ScopedDebugGroup group("luminance_meter");
    (void)camera;
    //  (/,  ): mean-log-luminance of the resolved
    // lit scene -> a 1-float SSBO -> the AsyncReadbackRing. Submit-only here (the
    // damped servo consumes in prepare_frame, stale-safe, never blocking). Flag
    // OFF (the default) is a zero-GL no-op; the trace slot is still recorded.
    // Dispatch-idempotent: re-running recomputes the SAME value into the SSBO and
    // ring-submits again. The current frame does not consume that new sample, so
    // pixels remain unchanged until the next frame's exposure update.
    record_frame_stage("luminance_meter");
    if (!m_auto_exposure_metered || !FarReplayEffects{m_far_world_paired}.ExposureReadback()) {
        return;
    }
    const RenderContext ctx = make_luminance_meter_context();
    if (!m_luminance_meter_pass->execute(ctx, m_root_path)) {
        m_auto_exposure_metered = false;
    }
}

void RenderPipeline::execute_stage_particles(const Camera& camera) {
    // 8. PARTICLE PASS: forward-lit, soft-faded transparent particles
    // blended into the lit HDR target after the skybox. Render-only motion is
    // advanced in prepare_frame; the descriptor schedule (the sim-deterministic
    // surface) is rebuilt by the scenario driver, NOT here. A no-op (zero GL
    // draws) when no emitters exist, so all existing visual gates stay byte-stable.
    record_frame_stage("particles");
    if (m_particle_pass &&
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Particles)) {
        // motion advance hoisted to prepare_frame (dispatch only draws).
        RenderContext particle_ctx = make_particle_context(camera);
        begin_gpu_pass_timer(GpuTimerPass::Particle);
        const ParticlePass::CallerState caller{.cull_enabled = GL_TRUE};
        const std::size_t particles_drawn = m_particle_pass->execute(particle_ctx, camera, caller);
        end_gpu_pass_timer(GpuTimerPass::Particle);
        // stat bumps relocated out of the pass; bump only
        // when the pass actually drew (preserves the original guarded behavior).
        if (particles_drawn > 0) {
            m_last_render_pass_stats.particle_draws++;
            m_last_render_pass_stats.particles_drawn += particles_drawn;
        }
        glBindVertexArray(0);
    }
}

void RenderPipeline::execute_stage_lightning_overlay(const Camera& camera) {
    PassGl::ScopedDebugGroup group("lightning_overlay");
    (void)camera;
    // 8b. LIGHTNING OVERLAY (, ): the full-scene light-pulse + screen-space
    // bolt, composited over the lit terrain AND the sky (drawn after the skybox).
    // A no-op when no strike is active (zero added cost). Its transient cost is
    // captured by the FinalBlit-adjacent timing; the PerfRegression budget (≤ 0.5 ms)
    // is bounded by the overlay being a single additive full-screen quad.
    record_frame_stage("lightning_overlay");
    if (m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Lightning)) {
        m_lighting_pass->execute_lightning_overlay(m_frame_lighting_ctx);
        glBindVertexArray(0);
    }
}

void RenderPipeline::execute_stage_final_blit(const Camera& camera) {
    const float deltaTime = m_frame_prepared.delta_time;
    // The resolved HDR image and history stay linear until this presentation draw.
    record_frame_stage("final_blit");
    begin_gpu_pass_timer(GpuTimerPass::FinalBlit);
    {
        RenderContext ctx;
        ctx.frozen_replay = m_far_world_paired;
        ctx.camera = &camera;
        ctx.delta_time = deltaTime;
        ctx.screen_width = m_screen_width;
        ctx.screen_height = m_screen_height;
        ctx.internal_width = m_internal_width; //
        ctx.internal_height = m_internal_height;
        ctx.offscreen_active = m_offscreen_target_active;
        ctx.offscreen_fbo = m_offscreen_target_fbo;
        ctx.offscreen_w = m_offscreen_target_w;
        ctx.offscreen_h = m_offscreen_target_h;
        ctx.registry = &m_render_registry;
        ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
        ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
        ctx.screen_quad_vao = m_screen_quad_vao;
        const auto destination =
            GlResources::import_target(m_render_registry, "presentation", ctx.dest_fbo().id);
        ctx.exposure = m_frame_lighting_ctx.exposure;
        ctx.lighting = m_frame_lighting_ctx.lighting;
        m_post_pass->execute(ctx, destination, m_post_lut_enabled, m_bloom_quality);
    }
    m_last_render_pass_stats.final_blits++;
    end_gpu_pass_timer(GpuTimerPass::FinalBlit);
}

void RenderPipeline::execute_stage_debug_view(const Camera& camera) {
    PassGl::ScopedDebugGroup group("debug_view");
    const GLuint draw_fbo = m_offscreen_target_active ? m_offscreen_target_fbo : 0u;
    const u32 dst_w = m_offscreen_target_active ? m_offscreen_target_w : m_screen_width;
    const u32 dst_h = m_offscreen_target_active ? m_offscreen_target_h : m_screen_height;
    // Render-only debug-view OVERRIDE: when enabled, redraw the bound target (screen or
    // offscreen) with a single-channel G-buffer view, REPLACING the composited image so a
    // human/frame-scan can tell "dark night" from a lighting/geometry bug. Gated on mode !=
    // None so the default path is byte-identical. Diagnostic; never touches sim/world_hash.
    record_frame_stage("debug_view");
    if (m_debug_view_pass && m_debug_view_pass->mode() != DebugViewPass::None) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        glViewport(0, 0, static_cast<GLsizei>(dst_w), static_cast<GLsizei>(dst_h));
        RenderContext debug_ctx = make_debug_view_context(camera);
        m_debug_view_pass->execute(debug_ctx);
    }
}

void RenderPipeline::update_aether_field(const std::vector<float>& cells,
                                         float world_origin_x,
                                         float world_origin_z,
                                         int extent,
                                         float cell_size_m) {
    // One-way sim->render bridge for the Aether emissive tap. Empty/
    // mismatched input -> inactive (lighting pass adds no glow, pixel-identical).
    if (extent <= 0 ||
        cells.size() != static_cast<std::size_t>(extent) * static_cast<std::size_t>(extent)) {
        m_aetherFieldActive = false;
        return;
    }
    if (m_aetherFieldTexture == 0 || m_aetherFieldExtent != extent ||
        m_aetherFieldTextureIsDual) { // fall back from an RG32F alloc
        if (m_aetherFieldTexture != 0) {
            glDeleteTextures(1, &m_aetherFieldTexture);
            m_aetherFieldTexture = 0;
        }
        glGenTextures(1, &m_aetherFieldTexture);
        glBindTexture(GL_TEXTURE_2D, m_aetherFieldTexture);
        label_gl_object(GL_TEXTURE, m_aetherFieldTexture, "render_pipeline.aetherfieldtexture");
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, extent, extent, 0, GL_RED, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_aetherFieldExtent = extent;
        m_aetherFieldTextureIsDual = false;
    }
    glBindTexture(GL_TEXTURE_2D, m_aetherFieldTexture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, extent, extent, GL_RED, GL_FLOAT, cells.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    m_aetherFieldWorldOrigin = glm::vec2(world_origin_x, world_origin_z);
    m_aetherFieldCellSize = cell_size_m;
    m_aetherFieldActive = true;
    m_aetherPolarityActive = false; // single-channel upload: no polarity tint
}

void RenderPipeline::update_aether_field_dual(const std::vector<float>& energy_cells,
                                              const std::vector<float>& polarity_cells,
                                              float world_origin_x,
                                              float world_origin_z,
                                              int extent,
                                              float cell_size_m) {
    //  ( -8): the RG32F dual tap — R = energy (same
    // semantics as the single-channel tap), G = Lumin/Umbra polarity in
    // [-1, 1], consumed by the lighting pass ONLY when the polarity flag is
    // active (default OFF -> the glow color is untouched -> pixel-identical).
    // One-way sim->render bridge, exactly like the single-channel path.
    const std::size_t n = static_cast<std::size_t>(extent) * static_cast<std::size_t>(extent);
    if (extent <= 0 || energy_cells.size() != n || polarity_cells.size() != n) {
        m_aetherFieldActive = false;
        m_aetherPolarityActive = false;
        return;
    }
    // The RG32F allocation replaces any single-channel texture (and vice
    // versa: the R32F path above reallocates on extent change only, so switch
    // formats explicitly here).
    if (m_aetherFieldTexture == 0 || m_aetherFieldExtent != extent || !m_aetherFieldTextureIsDual) {
        if (m_aetherFieldTexture != 0) {
            glDeleteTextures(1, &m_aetherFieldTexture);
            m_aetherFieldTexture = 0;
        }
        glGenTextures(1, &m_aetherFieldTexture);
        glBindTexture(GL_TEXTURE_2D, m_aetherFieldTexture);
        label_gl_object(GL_TEXTURE, m_aetherFieldTexture, "render_pipeline.aetherfieldtexture");
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32F, extent, extent, 0, GL_RG, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_aetherFieldExtent = extent;
        m_aetherFieldTextureIsDual = true;
    }
    std::vector<float> interleaved(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        interleaved[i * 2 + 0] = energy_cells[i];
        interleaved[i * 2 + 1] = polarity_cells[i];
    }
    glBindTexture(GL_TEXTURE_2D, m_aetherFieldTexture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, extent, extent, GL_RG, GL_FLOAT, interleaved.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    m_aetherFieldWorldOrigin = glm::vec2(world_origin_x, world_origin_z);
    m_aetherFieldCellSize = cell_size_m;
    m_aetherFieldActive = true;
    m_aetherPolarityActive = true;
}

void RenderPipeline::on_resize(u32 new_width, u32 new_height) {
    if (new_width == 0 || new_height == 0 ||
        (new_width == m_screen_width && new_height == m_screen_height))
        return;
    if (m_debug_view_pass && DebugViewPass::controls().enabled) {
        m_debug_view_pass->invalidate();
    }
    const auto width = HistoryRenderExtent(new_width, m_render_scale);
    const auto height = HistoryRenderExtent(new_height, m_render_scale);
    auto& gbuffer = m_gbuffer_pass->gbuffer();
    if (auto* capture = GBufferDiagnosticCapture::Current())
        capture->before_destroy(gbuffer);
    if (!Rhi::resize_gbuffer(gbuffer, m_render_registry, {width, height})) {
        LUMINUMBRA_CORE_ERROR("Could not resize G-buffer");
        return;
    }
    m_render_registry.clear_palette_history(HistoryReset::Resize);
    m_prev_view_proj = glm::mat4(0.0f);
    m_prev_view_proj_valid = false;
    m_screen_width = new_width;
    m_screen_height = new_height;
    m_internal_width = width;
    m_internal_height = height;
    // Reallocate the screen-sized targets, preserving formats (each init_*
    // rebuilds with the same internal formats it used at startup). The shadow
    // map is a fixed-resolution cascade array and the water caustics texture is
    // a fixed-resolution offscreen target, so neither resizes here; the water /
    // skybox / far-LOD passes read the resized G-buffer and lighting targets
    // through the shared pipeline state and pick up the new size automatically.
    // SCALED intermediates reallocate at internal res (== output at scale 1.0).
    // Release the OIT attachment before replacing shared depth. Only the targets go: the
    // (pre-warmed) glass programs do not depend on the extent and survive the resize.
    m_glass_oit_pass->destroy_targets();
    m_lighting_pass->destroy_lighting_fbo(m_render_registry);
    m_lighting_pass->init_lighting_fbo(m_render_registry, m_internal_width, m_internal_height);
    m_ssao_pass->destroy_ssao(m_render_registry);
    m_ssao_pass->init_ssao(m_render_registry, m_internal_width, m_internal_height);
    m_taau_pass->resize(m_render_registry, new_width, new_height);
    m_prev_motion_valid = false;
    init_halfres_cloud();
    ++m_resize_generation;
    LUMINUMBRA_CORE_INFO("RenderPipeline resized targets to {}x{} (resize generation {})",
                         new_width,
                         new_height,
                         m_resize_generation);
}

void RenderPipeline::set_render_scale(float scale) {
    resize_graphics_targets(scale, m_shadow_pass->shadow_map().resolution);
}

bool RenderPipeline::resize_graphics_targets(float scale, u32 shadow_resolution) {
    if (!std::isfinite(scale) ||
        (shadow_resolution != 1024 && shadow_resolution != 1536 && shadow_resolution != 2048))
        return false;
    // Before startup there is no storage. A shadow-only change owns its own
    // transaction; simultaneous scene/shadow changes publish one complete group.
    if (!m_started || std::clamp(scale, 0.5f, 1.0f) == m_render_scale) {
        if (!m_shadow_pass->set_resolution(m_render_registry, shadow_resolution))
            return false;
    }
    // config-driven internal render scale. Clamp to the SAME [0.5, 1.0]
    // band startup's LUMIN_RENDER_SCALE env knob uses. BEFORE startup (m_started == false)
    // this only seeds m_render_scale -- startup then sizes m_internal_* from it, and its env
    // check overrides for an A/B (env WINS by running AFTER this). AFTER startup this
    // reallocates the scaled intermediates exactly as on_resize does (the output-res
    // TAAU/backbuffer targets are untouched -- only the internal extent moved). At scale 1.0
    // this is a no-op (internal==output), byte-identical.
    return ApplySceneRenderScale(
        m_render_scale,
        scale,
        m_started,
        [this, shadow_resolution](float clamped) {
            // Check before rounding/narrowing, including platforms with 32-bit long.
            constexpr auto max_extent = static_cast<u32>(std::numeric_limits<GLsizei>::max());
            if (m_screen_width == 0 || m_screen_height == 0 || m_screen_width > max_extent ||
                m_screen_height > max_extent)
                return false;
            const auto width = HistoryRenderExtent(m_screen_width, clamped);
            const auto height = HistoryRenderExtent(m_screen_height, clamped);
            const u32 half_width = std::max(1u, width / 2u);
            const u32 half_height = std::max(1u, height / 2u);
            using Extent = RenderResourceRegistry::TargetExtent;
            // Twelve scene attachments, optional authored data and two shadow arrays.
            std::array extents{Extent{"gbuffer_position", width, height},
                               Extent{"gbuffer_normal", width, height},
                               Extent{"gbuffer_albedo", width, height},
                               Extent{"gbuffer_material", width, height},
                               Extent{"gbuffer_motion", width, height},
                               Extent{"gbuffer_depth", width, height},
                               Extent{"lighting_color", width, height},
                               Extent{"lighting_opaque_color", width, height},
                               Extent{"lighting_depth", width, height},
                               Extent{"ssao_raw", width, height},
                               Extent{"ssao_blur", width, height},
                               Extent{"ssao_half", half_width, half_height},
                               Extent{},
                               Extent{},
                               Extent{}};
            auto& gbuffer = m_gbuffer_pass->gbuffer();
            std::size_t extent_count = 12;
            if (gbuffer.authored_texture)
                extents[extent_count++] = {"gbuffer_authored", width, height};
            const bool shadow_changed = shadow_resolution != m_shadow_pass->shadow_map().resolution;
            if (shadow_changed) {
                extents[extent_count++] = {
                    "shadow_depth_cascades", shadow_resolution, shadow_resolution};
                extents[extent_count++] = {
                    "shadow_tint_cascades", shadow_resolution, shadow_resolution};
            }
            // OIT borrows lighting depth outside the registry. Detach it before
            // the transaction can retire depth, including failure/rollback
            // cleanup. The next glass frame lazily recreates its targets and reuses the
            // existing glass programs.
            m_glass_oit_pass->destroy_targets();
            if (!m_render_registry.replace_targets(std::span(extents).first(extent_count))) {
                LUMINUMBRA_CORE_ERROR(
                    "Render scale target allocation failed; keeping previous scale");
                return false;
            }
            // Publish cached handles before any pass can run. Noise/kernel and shaders
            // are independent of the extent and retain their exact previous contents.
            Rhi::refresh_gbuffer(gbuffer, m_render_registry);
            auto& lighting = m_lighting_pass->lighting_fbo();
            lighting.fbo_id = GlResources::target_name(m_render_registry, "lighting_fbo");
            lighting.color_texture = GlResources::texture_name(m_render_registry, "lighting_color");
            lighting.opaque_color_texture =
                GlResources::texture_name(m_render_registry, "lighting_opaque_color");
            lighting.depth_texture = GlResources::depth_name(m_render_registry, "lighting_depth");
            auto& ao = m_ssao_pass->ssao();
            ao.fbo = GlResources::target_name(m_render_registry, "ssao_fbo");
            ao.blurFBO = GlResources::target_name(m_render_registry, "ssao_blur_fbo");
            ao.halfFBO = GlResources::target_name(m_render_registry, "ssao_half_fbo");
            ao.ssaoColorBuffer = GlResources::texture_name(m_render_registry, "ssao_raw");
            ao.ssaoColorBufferBlur = GlResources::texture_name(m_render_registry, "ssao_blur");
            ao.halfTex = GlResources::texture_name(m_render_registry, "ssao_half");
            ao.halfW = half_width;
            ao.halfH = half_height;
            if (shadow_changed)
                m_shadow_pass->set_resolution(m_render_registry, shadow_resolution);
            m_internal_width = width;
            m_internal_height = height;
            return true;
        },
        [this] {
            // The output-res TAAU history buffers keep their size (output is unchanged), but their
            // CONTENT is now stale -- it was resolved at the previous internal scale, so its motion
            // vectors / reprojection no longer match. Invalidate it so the next resolve restarts
            // fresh instead of blending the previous scale's history after a runtime scale change.
            if (m_debug_view_pass && DebugViewPass::controls().enabled) {
                m_debug_view_pass->invalidate();
            }
            reset_view_history(HistoryReset::RenderScaleChange);
            ++m_resize_generation;
            LUMINUMBRA_CORE_INFO("RenderPipeline render_scale -> {} (internal {}x{})",
                                 m_render_scale,
                                 m_internal_width,
                                 m_internal_height);
        });
}

void RenderPipeline::select_body_view(entt::entity owner,
                                      std::shared_ptr<const BodyViewFrame> frame,
                                      BodyPass pass) {
    m_gbuffer_pass->select_body_view(owner, std::move(frame), pass);
}

LodView RenderPipeline::lod_view(const Camera& camera) const {
    const auto projection = camera.GetProjectionMatrix(static_cast<int>(m_screen_width),
                                                       static_cast<int>(m_screen_height));
    return LodView::FromProjection(static_cast<float>(m_screen_height),
                                   projection[1][1],
                                   m_lod_policy,
                                   m_gbuffer_pass->aiming_down_sights());
}

void RenderPipeline::set_texture_memory(std::uint64_t capacity, bool nvx, bool low_model) {
    m_texture_capacity = capacity;
    m_texture_available = nvx ? 1024ull * Rhi::Gl::available_video_memory_kib() : 0;
    m_texture_pool =
        TexturePoolFor(capacity, m_texture_available, m_texture_pool_mib, m_texture_pool.debug);
    // A known low-tier model can lack the capacity query. Preserve the
    // automatic pool fallback without inventing a dedicated memory size.
    if (!capacity && low_model)
        m_texture_pool.small_gpu = true;
}

TexturePoolMeter RenderPipeline::texture_pool_meter() const {
    TexturePoolMeter meter{m_texture_pool, m_gbuffer_pass->texture_residency()};
    meter.config.pinned = m_render_registry.tracked_texture_bytes() + m_treeAtlasPlan.bytes();
    if (m_treeAtlasPlan.first) {
        meter.resident.dropped = std::max(meter.resident.dropped, m_treeAtlasPlan.first);
        meter.resident.loading_stopped = true;
    }
    if (m_terrainTextureArray && m_terrain_first_mip) {
        meter.resident.dropped = std::max(meter.resident.dropped, m_terrain_first_mip);
        meter.resident.loading_stopped = true;
    }
    return meter;
}

bool RenderPipeline::apply_graphics(const luminumbra::core::ResolvedGraphics& resolved) {
    const auto config = GraphicsRuntimeValues(resolved);
    const auto previous = graphics_runtime_config();
    if (!resize_graphics_targets(config.render_scale, static_cast<u32>(config.shadow_resolution)))
        return false;
    // Preserve historical selections and any explicit non-default interval table.
    auto intervals = resolved.values.shadow_cascade_update_interval_frames;
    if (resolved.preset_revision == luminumbra::core::kGraphicsPresetRevision &&
        intervals == ShadowCascadeSchedule::kEveryFrame) {
        if (resolved.base_preset == luminumbra::core::GraphicsPreset::Low)
            intervals = {1, 2, 4, 4};
        else if (resolved.base_preset == luminumbra::core::GraphicsPreset::Medium)
            intervals = {1, 1, 2, 2};
    }
    m_shadow_pass->set_cascade_update_intervals(intervals);
    m_shadow_pass->set_tree_casters_enabled(TreeCastersForPreset(resolved.base_preset));
    m_sky_lut.discard_pending_readback();
    m_foliage_pass->set_enabled(config.grass_enabled);
    m_foliage_pass->set_density_scale(config.grass_density);
    // Unselected legacy settings use the neutral bias. Explicit presets
    // follow the same tier selection as the shadow and grass passes.
    const bool legacy = resolved.preset_revision == 2 &&
                        resolved.base_preset == luminumbra::core::GraphicsPreset::Ultra;
    const auto policy = legacy ? LodPolicy{} : LodPolicy::ForPreset(resolved.base_preset);
    const bool lodChanged = m_lod_policy.bias != policy.bias;
    m_lod_policy = policy;
    m_foliage_pass->set_fade_distances(config.grass_fade_start_m, config.grass_fade_end_m, policy);
    m_farlod->set_horizon(config.far_radius_m, config.far_outer_clip_m);
    set_volumetric_quality(config.volumetric_quality);
    m_bloom_quality = config.bloom_quality;
    m_gbuffer_pass->set_specular_antialiasing(
        {.variance = config.specular_aa_variance, .threshold = config.specular_aa_threshold});
    m_ui_blur = config.ui_blur;
    auto pool = TexturePoolFor(
        m_texture_capacity, m_texture_available, config.texture_pool_mib, config.mip_debug);
    pool.small_gpu = m_texture_pool.small_gpu;
    // Reserve space for the three model arrays and skins alongside terrain.
    // Only reload on crossing the threshold, never during per-frame sampling.
    const auto array_bytes = [](u32 side, u32 layers) {
        TextureDesc desc;
        desc.width = desc.height = side;
        desc.layers = layers;
        desc.internal_format = GL_RGBA8;
        return RenderResourceRegistry::texture_allocation_bytes(desc, 32);
    };
    const auto model_bytes =
        m_staticModelContentEnabled
            ? 3 * array_bytes(kStaticModelTextureResolution, kStaticModelTextureLayers)
            : 0;
    constexpr auto layers = static_cast<u32>(kTerrainLayers.size());
    const auto full = 3 * array_bytes(static_cast<u32>(kTerrainTextureResolution), layers) +
                      model_bytes + array_bytes(kSkinnedTextureResolution, 2) + 256 * 4 * 4;
    const unsigned first = full >= pool.budget * 9 / 10 ? 1u : 0u;
    if (m_started && (m_treeImpostorsEnabled || m_treeAtlasPlan.first)) {
        const auto terrain = static_cast<u32>(kTerrainTextureResolution);
        pool.pinned =
            full - 3 * array_bytes(terrain, layers) + 3 * array_bytes(terrain >> first, layers);
        try {
            refresh_tree_atlases(pool, config.shared_tree_impostors);
        } catch (const std::exception& e) {
            LUMINUMBRA_CORE_ERROR("Tree atlas resize failed: {}", e.what());
            return false;
        }
    }
    m_texture_pool_mib = config.texture_pool_mib;
    m_texture_pool = pool;
    m_sharedTreeImpostors = config.shared_tree_impostors;
    if (first != m_terrain_first_mip) {
        m_terrain_first_mip = first;
        if (m_started)
            init_terrain_textures();
    }
    if (m_near_terrain_refinement.set_enabled(resolved.values.terrain_near_refinement)) {
        m_taau_pass->invalidate_history();
        m_prev_motion_valid = false;
    }
    // Scale changes already reset history during target publication. Other presentation
    // changes also invalidate the accumulated image, even with unchanged target extents.
    if ((config != previous || lodChanged) && config.render_scale == previous.render_scale) {
        m_taau_pass->invalidate_history();
        m_prev_motion_valid = false;
    }
    return true;
}

GraphicsRuntimeConfig RenderPipeline::graphics_runtime_config() const {
    return {.render_scale = m_render_scale,
            .grass_density = m_foliage_pass->density_scale(),
            .grass_fade_start_m = m_foliage_pass->fade_start_m(),
            .grass_fade_end_m = m_foliage_pass->fade_end_m(),
            .far_radius_m = m_farlod->wanted_radius_m(),
            .far_outer_clip_m = m_farlod->outer_clip_m(),
            .shadow_resolution = static_cast<int>(m_shadow_pass->shadow_map().resolution),
            .volumetric_quality = m_volumetric_quality,
            .bloom_quality = m_bloom_quality,
            .specular_aa_variance = m_gbuffer_pass->specular_antialiasing().variance,
            .specular_aa_threshold = m_gbuffer_pass->specular_antialiasing().threshold,
            .texture_pool_mib = m_texture_pool_mib,
            .mip_debug = m_texture_pool.debug,
            .shared_tree_impostors = m_sharedTreeImpostors,
            .grass_enabled = m_foliage_pass->enabled(),
            .ui_blur = m_ui_blur};
}

void RenderPipeline::set_offscreen_target(u32 fbo, u32 fbo_w, u32 fbo_h) {
    //  redirect the final blit into a caller-owned FBO. A zero
    // FBO or degenerate size clears the redirect (back to the default-0 path).
    if (fbo == 0 || fbo_w == 0 || fbo_h == 0) {
        clear_offscreen_target();
        return;
    }
    m_offscreen_target_active = true;
    m_offscreen_target_fbo = fbo;
    m_offscreen_target_w = fbo_w;
    m_offscreen_target_h = fbo_h;
}

void RenderPipeline::clear_offscreen_target() {
    m_offscreen_target_active = false;
    m_offscreen_target_fbo = 0;
    m_offscreen_target_w = 0;
    m_offscreen_target_h = 0;
}

void RenderPipeline::clear_all_chunk_data() {
    m_mdi_stream.reset_occlusion();
    if (m_farlod) {
        m_farlod->resident_live_terrain().clear();
        m_farlod->submitted_live_terrain().clear();
    }
    m_foliage_pass->clear_ground_meshes();
    // Force clear all cached chunk render data to ensure fresh uploads.
    // Retire the world's pool slices while keeping pending GPU storage charged
    // to the same caps. delete_chunk_slot remains a no-op for terrain records.
    for (auto& [id, data] : m_chunk_render_data) {
        (void)id;
        delete_chunk_slot(data);
    }
    m_chunk_render_data.clear();
    m_terrain_upload_queue.clear();
    m_near_terrain_upload_queue.clear();
    m_near_terrain_refinement.clear();
    for (auto& data : m_free_chunk_render_slots) {
        delete_chunk_slot(data);
    }
    m_free_chunk_render_slots.clear();
    m_chunk_geometry_pool.clear();
    ++m_shadow_terrain_revision;

    for (auto& [id, data] : m_water_render_data) {
        (void)id;
        delete_water_slot(data, m_render_registry);
    }
    m_water_render_data.clear();
    m_water_upload_queue.clear();
    for (auto& data : m_free_water_render_slots) {
        delete_water_slot(data, m_render_registry);
    }
    m_free_water_render_slots.clear();
    LUMINUMBRA_CORE_INFO("Cleared chunk render data cache");
}

// --- INITIALIZATION ---

void RenderPipeline::init_shaders() {
    m_gbuffer_pass->init_geometry_shader(m_root_path);
    m_lighting_pass->init_shader(m_root_path);
    m_skybox_pass->init_shader(m_root_path);
    m_particle_pass->init_shader(m_root_path); //
    m_foliage_pass->init_shader(m_root_path);  //
    m_foliage_pass->init_compute(m_root_path); //  #4: GPU grass scatter (graceful CPU fallback)
    m_plant_procgen_pass->init_shader(m_root_path); //  procedural plant G-buffer shader
    m_ground_decal_pass->init_shader(m_root_path);  // pheromone decal shader
    m_decal_box_pass->init_shader(m_root_path);     // box decal shader
    m_debug_view_pass->init_shader(m_root_path);    // render-only G-buffer debug shader
    m_shadow_pass->init_shader(m_root_path);
    m_ssao_pass->init_shaders(m_root_path);
    m_water_pass->init_shader(m_root_path);
    m_aerial_pass->init_shader(m_root_path);
    m_waterfall_pass->init_shader(m_root_path);
    // Render-optimization (cloud-raymarch-optimization, ): the depth-masked
    // upsample that composites the reduced-res sky dome into the lighting FBO.
    // Reuses the SSAO fullscreen-quad vertex stage. Only used when cloud quality > 0.
    m_cloud_composite_shader = std::make_unique<Shader>(
        (m_root_path / "res/shaders/ssao.vert").string().c_str(),
        (m_root_path / "res/shaders/cloud_composite.frag").string().c_str());
    if (m_cloud_composite_shader->IsValid() &&
        !m_cloud_composite_shader->ValidateLayout(*FindPassExpectedLayout("cloud_composite")))
        m_cloud_composite_shader.reset();
    m_god_rays_pass->init_shader(m_root_path);
    m_taau_pass->init_shader(m_root_path);
}

void RenderPipeline::init_sky_lut() {
    // Build the transmittance + multi-scatter LUTs (sun-independent) and the
    // initial sky-view LUT for the current sun. Recorded as a startup one-shot
    // cost in render telemetry (budget ≤ 8.0 ms on release). Render-only.
    update_time_of_day(0.0f); // seed m_sun.direction for the initial sky-view
    const glm::vec3 toward_sun = -glm::normalize(m_sun.direction);
    double precompute_ms = 0.0;
    if (m_sky_lut.initialize(toward_sun, &precompute_ms)) {
        if (m_skybox_pass)
            m_skybox_pass->invalidate_dome();
        m_skyScatterAmbient = m_sky_lut.sky_ambient();
        LUMINUMBRA_CORE_INFO("Sky scattering LUTs precomputed in {:.3f} ms", precompute_ms);
    } else {
        LUMINUMBRA_CORE_ERROR("Sky scattering LUT precompute failed");
    }
    m_sky_full_precompute_ms = precompute_ms;
}

// the aerial pass contract — sky/atmosphere LUTs (Group D),
// gbuffer depth, lit-scene target, and the Group I aerial floats resolved AFTER the
// LUMIN_ATMOS override. Render-only; never feeds world_hash.
RenderContext RenderPipeline::make_aerial_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    ctx.sun = m_sun;
    ctx.sky_day_factor = m_skyDayFactor;
    ctx.weather_state = &m_weather_state;
    ctx.weather_type = m_weather_type;
    ctx.weather_intensity = m_weather_intensity;
    ctx.underwater_factor = m_underwater_factor;
    ctx.sky_lut_ready = m_sky_lut.ready();
    ctx.sky_view = GlResources::import_texture(
        m_render_registry, "sky_view_lut", m_sky_lut.sky_view_texture());
    ctx.transmittance = GlResources::import_texture(
        m_render_registry, "transmittance_lut", m_sky_lut.transmittance_texture());
    //  controllable atmosphere: the data-driven aerial params, with the optional
    // LUMIN_ATMOS="density,maxDistance,inscatterStrength,warmth" tuning override parsed
    // ONCE (not per frame). Resolved at the call site per the Group I contract.
    AtmosphereParams atmo = m_atmosphere;
    static const auto s_atmos_override = [] {
        std::optional<AtmosphereParams> ov;
        if (const auto env = Core::ReadEnvironment("LUMIN_ATMOS")) {
            AtmosphereParams p{};
            if (ParseCommaSeparatedPrefix(*env,
                                          p.aerial_density,
                                          p.aerial_max_distance,
                                          p.inscatter_strength,
                                          p.warmth) == 4) {
                ov = p;
            }
        }
        return ov;
    }();
    if (s_atmos_override) {
        atmo = *s_atmos_override;
    }
    ctx.aerial_density = atmo.aerial_density;
    ctx.aerial_max_distance = ctx.far_world_ladder
                                  ? static_cast<float>(World::kFarOuterRadiusMeters)
                                  : atmo.aerial_max_distance;
    ctx.inscatter_strength = atmo.inscatter_strength * m_runtime_lighting.scatter_scale;
    ctx.atmosphere_warmth = atmo.warmth;
    return ctx;
}

// the god-rays pass contract — the lit-scene target + its post-sky
// opaque snapshot, plus the Group J sun-screen projection COMPUTED here (identical math
// to the retired inline block) so execute_god_rays reads only ctx. Render-only.
RenderContext RenderPipeline::make_god_rays_context(const Camera& camera) {
    RenderContext ctx;
    ctx.frozen_replay = m_far_world_paired;
    ctx.camera = &camera;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    // Group J: sun visibility + on-screen UV (crepuscular-ray origin). Zero when the
    // sun is below the horizon or off-screen -> execute_god_rays becomes a no-op.
    const glm::vec3 toSun = -m_sun.direction;
    float sun_visible = glm::smoothstep(-0.02f, 0.12f, toSun.y); // above horizon
    glm::vec2 sun_uv(0.0f);
    if (sun_visible > 0.0f) {
        const glm::mat4 view = camera.GetViewMatrix();
        const glm::mat4 projection =
            ReversedZPerspective(glm::radians(camera.Zoom),
                                 (float)m_screen_width / (float)m_screen_height,
                                 camera.GetNearPlane(),
                                 camera.GetFarPlane());
        const glm::vec4 clip = projection * glm::mat4(glm::mat3(view)) * glm::vec4(toSun, 1.0f);
        if (clip.w > 0.0f) {
            const glm::vec2 ndc = glm::vec2(clip) / clip.w;
            sun_uv = ndc * 0.5f + 0.5f;
            const float onx = glm::smoothstep(-0.35f, 0.05f, sun_uv.x) *
                              (1.0f - glm::smoothstep(0.95f, 1.35f, sun_uv.x));
            const float ony = glm::smoothstep(-0.35f, 0.05f, sun_uv.y) *
                              (1.0f - glm::smoothstep(0.95f, 1.35f, sun_uv.y));
            sun_visible *= onx * ony;
        } else {
            sun_visible = 0.0f;
        }
    }
    ctx.sun_visible = sun_visible;
    ctx.sun_uv_x = sun_uv.x;
    ctx.sun_uv_y = sun_uv.y;
    return ctx;
}

// --- Render-optimization: reduced-res sky-dome (cloud-raymarch-optimization, ) ---

void RenderPipeline::set_cloud_quality(int quality) {
    if (quality < 0)
        quality = 0;
    if (quality > 2)
        quality = 2;
    if (quality == m_cloud_quality)
        return;
    m_cloud_quality = quality;
    if (m_started) {
        init_halfres_cloud();
    }
    LUMINUMBRA_CORE_INFO("Cloud render quality set to {} ({})",
                         m_cloud_quality,
                         m_cloud_quality == 0 ? "full"
                                              : (m_cloud_quality == 1 ? "half" : "quarter"));
}

void RenderPipeline::destroy_halfres_cloud() {
    if (m_skybox_pass)
        m_skybox_pass->invalidate_dome();
    GlResources::import_target(m_render_registry, "cloud_halfres", 0);
    GlResources::import_texture(m_render_registry, "cloud_halfres", 0);
    if (m_halfres_cloud.color_texture) {
        glDeleteTextures(1, &m_halfres_cloud.color_texture);
        m_halfres_cloud.color_texture = 0;
    }
    if (m_halfres_cloud.fbo) {
        glDeleteFramebuffers(1, &m_halfres_cloud.fbo);
        m_halfres_cloud.fbo = 0;
    }
    m_halfres_cloud.width = 0;
    m_halfres_cloud.height = 0;
    m_halfres_cloud.scale = 0;
}

void RenderPipeline::init_halfres_cloud() {
    // Quality 0 -> release the target; the legacy full-res dome draw runs instead.
    if (m_cloud_quality <= 0) {
        destroy_halfres_cloud();
        return;
    }
    const int scale = (m_cloud_quality >= 2) ? 4 : 2;
    u32 w = m_screen_width / static_cast<u32>(scale);
    u32 h = m_screen_height / static_cast<u32>(scale);
    if (w == 0)
        w = 1;
    if (h == 0)
        h = 1;
    // Already sized correctly -> nothing to do.
    if (m_halfres_cloud.fbo && m_halfres_cloud.width == w && m_halfres_cloud.height == h &&
        m_halfres_cloud.scale == scale) {
        return;
    }
    destroy_halfres_cloud();
    glGenFramebuffers(1, &m_halfres_cloud.fbo);
    glGenTextures(1, &m_halfres_cloud.color_texture);

    glBindTexture(GL_TEXTURE_2D, m_halfres_cloud.color_texture);
    label_gl_object(GL_TEXTURE, m_halfres_cloud.color_texture, "cloud_halfres.color");
    // RGBA16F to match the HDR lighting target the dome normally writes into; LINEAR
    // so the composite gets a free bilinear upsample.
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGBA16F,
                 static_cast<GLsizei>(w),
                 static_cast<GLsizei>(h),
                 0,
                 GL_RGBA,
                 GL_FLOAT,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, m_halfres_cloud.fbo);
    label_gl_object(GL_FRAMEBUFFER, m_halfres_cloud.fbo, "cloud_halfres.fbo");
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_halfres_cloud.color_texture, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    m_halfres_cloud.width = w;
    m_halfres_cloud.height = h;
    m_halfres_cloud.scale = scale;
    LUMINUMBRA_CORE_INFO("Half-res cloud target allocated {}x{} (1/{} per axis)", w, h, scale);
}

void RenderPipeline::init_screen_quad() {
    const float quadVertices[] = {
        -1.0f, 1.0f, 0.0f, 0.0f, 1.0f, -1.0f, -1.0f, 0.0f, 0.0f, 0.0f,
        1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f,  -1.0f, 0.0f, 1.0f, 0.0f,
    };
    glGenVertexArrays(1, &m_screen_quad_vao);
    GlResources::import_geometry(m_render_registry, "screen_quad", m_screen_quad_vao);
    glGenBuffers(1, &m_screen_quad_vbo);

    glBindVertexArray(m_screen_quad_vao);
    label_gl_object(GL_VERTEX_ARRAY, m_screen_quad_vao, "screen_quad.vao");
    glBindBuffer(GL_ARRAY_BUFFER, m_screen_quad_vbo);
    label_gl_object(GL_BUFFER, m_screen_quad_vbo, "screen_quad.vbo");
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(3 * sizeof(float)));
    glBindVertexArray(0);

    // the shared glass-pane unit quad — a vertical
    // XY-plane square (x -0.5..0.5, y 0..1, z 0), positioned/sized per pane by
    // GlassPaneItem.model. Position-only (shadow_tint.vert reads location 0).
    const float glassQuad[] = {
        -0.5f,
        0.0f,
        0.0f,
        0.5f,
        0.0f,
        0.0f,
        0.5f,
        1.0f,
        0.0f,
        -0.5f,
        0.0f,
        0.0f,
        0.5f,
        1.0f,
        0.0f,
        -0.5f,
        1.0f,
        0.0f,
    };
    glGenVertexArrays(1, &m_glass_quad_vao);
    glGenBuffers(1, &m_glass_quad_vbo);

    glBindVertexArray(m_glass_quad_vao);
    label_gl_object(GL_VERTEX_ARRAY, m_glass_quad_vao, "glass_quad.vao");
    glBindBuffer(GL_ARRAY_BUFFER, m_glass_quad_vbo);
    label_gl_object(GL_BUFFER, m_glass_quad_vbo, "glass_quad.vbo");
    glBufferData(GL_ARRAY_BUFFER, sizeof(glassQuad), glassQuad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)nullptr);
    glBindVertexArray(0);
}

// ---  TAAU resolve (render.taau, default OFF) ---

// Current color, motion and depth come from the prepared view. TaauPass
// owns publication of the paired output histories, including frozen replay.
RenderContext RenderPipeline::make_taau_context() {
    RenderContext ctx;
    ctx.view = m_frame_prepared.view;
    ctx.prev_view_proj = m_prev_view_proj;
    ctx.set_gbuffer_depth_contract(m_frame_far_selection.effective == FarWorldMode::Ladder,
                                   m_frame_prepared.projection,
                                   m_taau_jitter_ndc);
    ctx.temporal_resolve = true;
    ctx.transparency = m_transparency;
    ctx.frozen_replay = m_far_world_paired;
    ctx.screen_width = m_screen_width;
    ctx.screen_height = m_screen_height;
    ctx.internal_width = m_internal_width; //
    ctx.internal_height = m_internal_height;
    ctx.registry = &m_render_registry;
    ctx.fullscreen = GlResources::fullscreen_inputs(m_render_registry, m_screen_quad_vao);
    ctx.screen_quad_vao = m_screen_quad_vao;
    ctx.lit_scene_color =
        adopt_texture(GlResources::texture_name(m_render_registry, "lighting_color"));
    ctx.lit_scene = adopt_fbo(GlResources::target_name(m_render_registry, "lighting_fbo"));
    ctx.motion_vectors = GlResources::legacy_texture(
        m_render_registry, "gbuffer_motion", m_gbuffer_pass->gbuffer().motion_vector_texture);
    ctx.gbuffer_depth = GlResources::legacy_texture(
        m_render_registry, "gbuffer_depth", m_gbuffer_pass->gbuffer().depth_texture);
    return ctx;
}

// --- CLEANUP ---

void RenderPipeline::cleanup_gpu_resources() {
    m_post_pass->destroy(m_render_registry);
    // Release allocations while the captured context is current, including
    // startup failure. Repeated shutdown/destruction sees an empty owner.
    m_far_session.reset();
    m_far_ladder_binding = {};
    m_far_world->Shutdown();
    if (m_farlod) {
        m_farlod->shutdown();
    }
    m_legacy_far_resident_bytes = 0;
    m_legacy_far_vertex_arrays = 0;
    for (auto& [id, d] : m_chunk_render_data) {
        (void)id;
        delete_chunk_slot(d);
    }
    m_chunk_render_data.clear();
    m_terrain_upload_queue.clear();
    m_near_terrain_upload_queue.clear();
    m_near_terrain_refinement.clear();
    for (auto& d : m_free_chunk_render_slots) {
        delete_chunk_slot(d);
    }
    m_free_chunk_render_slots.clear();
    // Delete the shared terrain geometry pool and the per-frame MDI scratch
    // buffers without rewriting pending storage, so the resource registry is
    // empty after shutdown (RenderHealth empty_after_shutdown invariant).
    m_chunk_geometry_pool.destroy();
    m_mdi_stream.destroy_mdi_buffers();
    m_mdi_command_scratch.clear();
    m_mdi_command_scratch.shrink_to_fit();
    m_mdi_origin_scratch.clear();
    m_mdi_origin_scratch.shrink_to_fit();
    m_mdi_resident_scratch.clear();
    m_mdi_resident_scratch.shrink_to_fit();

    for (auto& [id, d] : m_water_render_data) {
        (void)id;
        delete_water_slot(d, m_render_registry);
    }
    m_water_render_data.clear();
    m_water_upload_queue.clear();
    for (auto& d : m_free_water_render_slots) {
        delete_water_slot(d, m_render_registry);
    }
    m_free_water_render_slots.clear();
    m_glass_oit_pass->destroy(); // detach borrowed depth before its owner releases it
    m_lighting_pass->destroy_lighting_fbo(m_render_registry);
    m_gbuffer_pass->destroy_gbuffer(m_render_registry);
    m_shadow_pass->destroy_shadow_map(m_render_registry);
    m_ssao_pass->destroy_ssao(m_render_registry);
    m_taau_pass->destroy(m_render_registry); // registry-owned output-res history and replay
    destroy_halfres_cloud();                 // render-optimization: reduced-res sky-dome target
    if (m_screen_quad_vao) {
        glDeleteVertexArrays(1, &m_screen_quad_vao);
        m_screen_quad_vao = 0;
    }
    if (m_screen_quad_vbo) {
        glDeleteBuffers(1, &m_screen_quad_vbo);
        m_screen_quad_vbo = 0;
    }
    if (m_glass_quad_vao) {
        glDeleteVertexArrays(1, &m_glass_quad_vao);
        m_glass_quad_vao = 0;
    }
    if (m_glass_quad_vbo) {
        glDeleteBuffers(1, &m_glass_quad_vbo);
        m_glass_quad_vbo = 0;
    }
    m_luminance_meter_pass->destroy();
    m_metered_exposure = 1.0f;
    m_history_camera.reset();
    // Release the remaining pass-owned volumes and geometry.
    m_froxel_pass->destroy();
    m_waterfall_pass->destroy_geometry();
    m_capture_waterfall_geometry = false;
    m_skybox_pass->destroy_geometry();
    if (m_particle_pass) {
        m_particle_pass->destroy_buffers();
    } //
    if (m_foliage_pass) {
        m_foliage_pass->destroy_buffers();
        m_foliage_pass->destroy_compute();
    } //  /  #4
    if (m_plant_procgen_pass) {
        m_plant_procgen_pass->destroy_buffers();
    } //
    if (m_ground_decal_pass) {
        m_ground_decal_pass->destroy_buffers();
    } //
    if (m_decal_box_pass) {
        m_decal_box_pass->destroy_buffers();
    }
    if (m_debug_view_pass) {
        m_debug_view_pass->destroy_buffers();
    } // render-only debug view
    m_sky_lut.destroy(); //  release scattering LUT textures
    m_gbuffer_pass->destroy_instanced_static_mesh();
    m_gbuffer_pass->destroy_skinned_mesh();
    m_ground_patch_texture.reset();
    if (m_terrainTextureArray) {
        glDeleteTextures(1, &m_terrainTextureArray);
        m_terrainTextureArray = 0;
    }
    if (m_terrainNormalArray) {
        glDeleteTextures(1, &m_terrainNormalArray);
        m_terrainNormalArray = 0;
    }
    if (m_terrainRoughnessArray) {
        glDeleteTextures(1, &m_terrainRoughnessArray);
        m_terrainRoughnessArray = 0;
    }
    for (auto* texture :
         {&m_staticModelTextureArray, &m_staticModelNormalArray, &m_staticModelSurfaceArray}) {
        if (*texture) {
            glDeleteTextures(1, texture);
            *texture = 0;
        }
    }
    m_staticModelTextures.clear();
    m_staticModelNextLayer = 0;
    m_treeImpostorImages.retire(m_render_registry);
    for (auto& images : m_treeVariantImages)
        images.retire(m_render_registry);
    m_treeVariantImages.clear();
    m_treeImpostorsEnabled = false;
    m_treeImpostorCoverage = {};
    m_treeImpostorGrid = 0;
    m_treeBakes.clear();
    m_treeAtlasPlan = {};
    m_treeAtlasAlternate = false;
    m_treeImpostorRange = 0;
    m_treeImpostorRadius = 0.0f;
    if (m_skinnedTextureArray) {
        glDeleteTextures(1, &m_skinnedTextureArray);
        m_skinnedTextureArray = 0;
    }
    if (m_materialLUT) {
        glDeleteTextures(1, &m_materialLUT);
        m_materialLUT = 0;
    }
    m_water_pass->destroy_water_fallback_textures(m_render_registry);
    destroy_gpu_pass_timers();
    m_gbuffer_pass->reset_shaders();
    m_lighting_pass->reset_shader();
    m_lighting_pass->destroy_environment_brdf(m_render_registry);
    m_render_registry.reset();
    m_prev_view_proj = glm::mat4(0.0f);
    m_prev_view_proj_valid = false;
    m_prev_motion_valid = false;
    m_skybox_pass->reset_shader();
    if (m_particle_pass) {
        m_particle_pass->reset_shader();
    } //
    if (m_foliage_pass) {
        m_foliage_pass->reset_shader();
    } //
    if (m_plant_procgen_pass) {
        m_plant_procgen_pass->reset_shader();
    } //
    if (m_ground_decal_pass) {
        m_ground_decal_pass->reset_shader();
    } //
    if (m_decal_box_pass) {
        m_decal_box_pass->reset_shader();
    }
    if (m_debug_view_pass) {
        m_debug_view_pass->reset_shader();
    } // render-only debug view
    m_aerial_pass->reset_shader();    //  aerial-perspective fullscreen shader
    m_god_rays_pass->reset_shader();  // god-rays fullscreen shader
    m_cloud_composite_shader.reset(); // half-res cloud composite program
    m_waterfall_pass->reset_shader(); // waterfall falling-sheet shader
    m_shadow_pass->reset_shader();
    m_ssao_pass->reset_shaders();
    m_water_pass->reset_shader();
    m_render_pass_metadata.Clear();
    m_terrain_texture_fallback_layers = 0;
    m_started = false;
}

// Bake the live waterfall dressing in the pass that owns its geometry and draw.
void RenderPipeline::cancel_waterfall_adoption() {
    m_waterfall_pass->destroy_geometry();
    m_capture_waterfall_geometry = false;
    m_waterfall_pass->waterfall_cache().clear();
    if (m_particle_pass)
        m_particle_pass->clear_emitters();
}

void RenderPipeline::prepare_waterfalls(const Systems::SHIELD_WorldSystem& world) {
    m_capture_waterfall_geometry = true;
    m_waterfall_pass->prepare(world, m_particle_pass.get(), m_root_path);
    // prepare populated this exact key; this is an O(1) cache lookup at setup.
    m_capture_waterfall_geometry = !m_waterfall_pass->waterfall_sites(world).empty();
}

// --- RESOURCE MANAGEMENT ---

void RenderPipeline::manage_chunk_gpu_resources(const std::vector<ChunkMeshSnapshot>& chunks,
                                                const Camera& camera,
                                                double preparation_ms,
                                                UploadPresentation presentation) {
    manage_mesh_gpu_resources<false>(chunks, camera, presentation, preparation_ms);
}

void RenderPipeline::manage_water_gpu_resources(const std::vector<ChunkMeshSnapshot>& chunks,
                                                const Camera& camera,
                                                UploadPresentation presentation) {
    manage_mesh_gpu_resources<true>(chunks, camera, presentation);
}

template<bool Water>
void RenderPipeline::manage_mesh_gpu_resources(const std::vector<ChunkMeshSnapshot>& chunks,
                                               const Camera& camera,
                                               UploadPresentation presentation,
                                               double preparation_ms) {
    const auto limits = upload_limits(presentation, Water);
    const auto start = std::chrono::steady_clock::now();
    // Include all resource preparation in the upload measurement.
    struct UploadMeasurement {
        UploadWorkStats& work;
        const std::size_t& pending;
        std::chrono::steady_clock::time_point begin;
        double preparation;
        double allowance_ms;
        ~UploadMeasurement() {
            work.elapsed_ms = preparation + std::chrono::duration<double, std::milli>(
                                                std::chrono::steady_clock::now() - begin)
                                                .count();
            work.overshoot_ms = std::max(0.0, work.elapsed_ms - allowance_ms);
            Client::Attribution::record_render_uploads(work, Water, pending);
        }
    } measurement{Water ? m_last_mesh_upload_stats.water_budget
                        : m_last_mesh_upload_stats.terrain_budget,
                  Water ? m_last_mesh_upload_stats.water_uploads_deferred
                        : m_last_mesh_upload_stats.terrain_uploads_deferred,
                  start,
                  preparation_ms,
                  limits.milliseconds};
    const auto elapsed = [&] {
        return preparation_ms +
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                   .count();
    };
    auto& stats = m_last_mesh_upload_stats;
    auto& queue = Water ? m_water_upload_queue : m_terrain_upload_queue;
    auto& records = [&]() -> auto& {
        if constexpr (Water)
            return m_water_render_data;
        else
            return m_chunk_render_data;
    }();
    constexpr u32 inactive_ttl = Water ? 30 : 15;
    auto& resource_frame = Water ? m_water_resource_frame : m_terrain_resource_frame;
    resource_frame = NextRenderFrameStamp(resource_frame, records);
    auto& candidates = m_upload_candidate_scratch;
    candidates.clear();
    // Metadata only: each visible chunk enters at most one of these queues.
    auto& refinement_candidates = m_refinement_candidate_scratch;
    refinement_candidates.clear();
    std::size_t invalid_payloads = 0;
    // Stamp activity during candidate discovery. Each lane visits a snapshot
    // once and shares its record lookup, including invalid water metadata.
    for (const auto& chunk : chunks) {
        const auto found = records.find(chunk.id);
        const bool active = Water || chunk.has_terrain_mesh();
        if (found != records.end()) {
            if (active) {
                found->second.last_seen_frame = resource_frame;
            } else if (found->second.frames_since_inactive >= inactive_ttl) {
                // A water-only owner can outlive its terrain. The retirement
                // below already owns this record, including any refinement.
                continue;
            }
        }
        if constexpr (Water) {
            if (!chunk.water_metadata_valid ||
                ((chunk.water_vertex_count == 0) != (chunk.water_index_count == 0))) {
                ++stats.water_upload_failures;
                ++invalid_payloads;
                continue;
            }
        }
        const glm::vec3 center(
            static_cast<float>(chunk.coords.x * CHUNK_SIZE_X) + CHUNK_SIZE_X * 0.5f,
            static_cast<float>(chunk.coords.y * CHUNK_SIZE_Y) + CHUNK_SIZE_Y * 0.5f,
            static_cast<float>(chunk.coords.z * CHUNK_SIZE_Z) + CHUNK_SIZE_Z * 0.5f);
        const auto delta = center - camera.Position;
        const float distance = glm::dot(delta, delta);
        bool refinement_requested = false;
        bool refinement_changed = false;
        if constexpr (!Water) {
            if (chunk.source_chunk) {
                const auto evidence = m_near_terrain_refinement.observe(
                    *chunk.source_chunk, chunk.mesh_version, chunk.near_terrain_snapshot, distance);
                refinement_requested = static_cast<bool>(evidence);
                const auto resident = found;
                refinement_changed =
                    resident != records.end() && !resident->second.refinement.matches(evidence);
            }
        }
        bool retire_refined = false;
        if constexpr (!Water) {
            retire_refined = found != records.end() && found->second.refinement.requested;
        }
        // A published empty water mesh is a real replacement, adopted through
        // the same bounded queue. An emptied refined terrain mesh also retires
        // its displaced surface. Absent chunks still use the inactivity grace.
        if (!(Water ? chunk.has_water_mesh() : chunk.has_terrain_mesh()) &&
            ((!Water && !retire_refined) || found == records.end() ||
             found->second.element_count == 0))
            continue;
        const bool is_new = found == records.end() || found->second.element_count == 0;
        bool is_stale = !is_new && found->second.mesh_version !=
                                       (Water ? chunk.water_mesh_version : chunk.mesh_version);
        if constexpr (Water) {
            is_stale =
                is_stale || (!is_new && m_frame_far_selection.effective == FarWorldMode::Ladder &&
                             !found->second.LadderUploadValid());
        }
        const bool refinement_only =
            !Water && !is_new && !is_stale && refinement_requested && !retire_refined;
        is_stale = is_stale || refinement_changed;
        if (!is_new && !is_stale)
            continue;
        ++(is_new
               ? (Water ? stats.water_new_upload_candidates : stats.terrain_new_upload_candidates)
               : (Water ? stats.water_stale_upload_candidates
                        : stats.terrain_stale_upload_candidates));
        std::size_t bytes = 0;
        if (!mesh_upload_bytes(Water ? chunk.water_vertex_count : chunk.terrain_vertex_count,
                               sizeof(VoxelVertex),
                               Water ? chunk.water_index_count : chunk.terrain_index_count,
                               bytes)) {
            ++(Water ? stats.water_upload_failures : stats.terrain_upload_failures);
            ++invalid_payloads;
            ++(is_new
                   ? (Water ? stats.water_new_uploads_deferred : stats.terrain_new_uploads_deferred)
                   : (Water ? stats.water_stale_uploads_deferred
                            : stats.terrain_stale_uploads_deferred));
            continue;
        }
        if constexpr (!Water) {
            bytes = NearTerrainRefinementCache::upload_cost(
                refinement_requested, chunk.terrain_vertex_count, chunk.terrain_index_count, bytes);
        }
        auto& destination = refinement_only ? refinement_candidates : candidates;
        destination.push_back(
            {chunk,
             is_new,
             is_stale,
             std::isfinite(distance) ? distance : std::numeric_limits<float>::max(),
             bytes,
             refinement_only});
    }

    auto& expired = m_expired_scratch;
    expired.clear();
    for (auto& [id, data] : records) {
        if (data.last_seen_frame == resource_frame)
            data.frames_since_inactive = 0;
        else {
            if constexpr (!Water) {
                m_near_terrain_refinement.forget(id);
            }
            if (++data.frames_since_inactive > inactive_ttl) {
                expired.push_back(id);
            }
        }
    }
    for (const auto id : expired) {
        if constexpr (Water)
            unload_water_resources(id);
        else
            unload_chunk_resources(id);
    }

    (Water ? stats.water_upload_candidates : stats.terrain_upload_candidates) =
        candidates.size() + refinement_candidates.size() + invalid_payloads;
    if (!candidates.empty() || !refinement_candidates.empty()) {
        float nearest = std::numeric_limits<float>::max();
        for (const auto* pending : {&candidates, &refinement_candidates}) {
            for (const auto& candidate : *pending) {
                nearest = std::min(nearest, candidate.distance_sq);
            }
        }
        (Water ? stats.water_nearest_candidate_distance_sq
               : stats.terrain_nearest_candidate_distance_sq) = nearest;
    }
    // New work is nearest first, then new before replacement, then chunk ID.
    // Existing pending work keeps its position regardless of new arrivals.
    // Order only arrivals: repeated drain frames retain the same FIFO work.
    refresh_uploads(
        queue,
        candidates,
        [](const auto& item) { return static_cast<std::uint64_t>(item.chunk.id); },
        [](const auto& item) {
            return (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(item.distance_sq))
                    << 1u) |
                   (item.is_new ? 0u : 1u);
        });
    if constexpr (!Water) {
        refresh_uploads(
            m_near_terrain_upload_queue,
            refinement_candidates,
            [](const auto& item) { return static_cast<std::uint64_t>(item.chunk.id); },
            [](const auto& item) { return static_cast<std::uint64_t>(item.chunk.id); });
    }
    float farthest_selected = 0;
    const auto adopt = [&](const auto& candidate) {
        ++(candidate.is_new
               ? (Water ? stats.water_new_uploads_selected : stats.terrain_new_uploads_selected)
               : (Water ? stats.water_stale_uploads_selected
                        : stats.terrain_stale_uploads_selected));
        farthest_selected = std::max(farthest_selected, candidate.distance_sq);
        ChunkMeshPayload payload;
        const bool copied = Water ? copy_water_mesh_payload(candidate.chunk, payload)
                                  : copy_terrain_mesh_payload(candidate.chunk, payload);
        if (!copied) {
            ++(Water ? stats.water_upload_failures : stats.terrain_upload_failures);
            return false;
        }
        ++(Water ? stats.water_payload_copies : stats.terrain_payload_copies);
        (Water ? stats.water_payload_bytes : stats.terrain_payload_bytes) += candidate.bytes;
        const auto failures = Water ? stats.water_upload_failures : stats.terrain_upload_failures;
        if constexpr (Water) {
            if (payload.has_mesh())
                upload_water_mesh(candidate.chunk, payload);
            else
                unload_water_resources(candidate.chunk.id);
        } else {
            const auto evidence = m_near_terrain_refinement.observe(*candidate.chunk.source_chunk,
                                                                    payload.mesh_version,
                                                                    payload.near_terrain_snapshot,
                                                                    candidate.distance_sq);
            const auto result = m_near_terrain_refinement.prepare(*candidate.chunk.source_chunk,
                                                                  payload.mesh_version,
                                                                  evidence,
                                                                  candidate.distance_sq,
                                                                  payload.vertices,
                                                                  payload.indices,
                                                                  elapsed(),
                                                                  presentation);
            if (candidate.refinement_only && result == NearTerrainUploadResult::Deferred) {
                return false;
            }
            // A deferred baseline remains eligible for a separate optional
            // replacement; only completed/refused requests stamp evidence.
            payload.refinement.set(result == NearTerrainUploadResult::Deferred ? nullptr
                                                                               : evidence);
            if (payload.has_mesh()) {
                upload_chunk_mesh(candidate.chunk, payload);
            } else {
                unload_chunk_resources(candidate.chunk.id);
            }
            if (result == NearTerrainUploadResult::Deferred &&
                failures == stats.terrain_upload_failures) {
                // One metadata entry per adopted baseline keeps settling aware
                // of its pending refinement before the next frame's discovery.
                auto refinement = candidate;
                refinement.is_new = false;
                refinement.is_stale = true;
                refinement.refinement_only = true;
                m_near_terrain_upload_queue.refresh(candidate.chunk.id, refinement);
            }
        }
        return failures == (Water ? stats.water_upload_failures : stats.terrain_upload_failures);
    };
    const auto cost = [](const auto& candidate) {
        return candidate.bytes;
    };
    const auto work = [&] {
        if constexpr (Water) {
            return drain_uploads(queue, limits, cost, adopt, elapsed);
        } else {
            return drain_terrain_uploads(
                queue, m_near_terrain_upload_queue, cost, adopt, elapsed, presentation);
        }
    }();
    (Water ? stats.water_budget : stats.terrain_budget) = work;
    (Water ? stats.water_uploads : stats.terrain_uploads) = work.adopted;
    (Water ? stats.water_uploads_deferred : stats.terrain_uploads_deferred) =
        queue.size() + (Water ? 0 : m_near_terrain_upload_queue.size()) + invalid_payloads;
    (Water ? stats.water_farthest_selected_distance_sq
           : stats.terrain_farthest_selected_distance_sq) = farthest_selected;
    float nearest_deferred = std::numeric_limits<float>::max();
    for (const auto* pending : {&candidates, &refinement_candidates}) {
        for (const auto& candidate : *pending) {
            if (!queue.contains(candidate.chunk.id) &&
                (Water || !m_near_terrain_upload_queue.contains(candidate.chunk.id))) {
                continue;
            }
            ++(candidate.is_new
                   ? (Water ? stats.water_new_uploads_deferred : stats.terrain_new_uploads_deferred)
                   : (Water ? stats.water_stale_uploads_deferred
                            : stats.terrain_stale_uploads_deferred));
            nearest_deferred = std::min(nearest_deferred, candidate.distance_sq);
            if (work.attempts && candidate.distance_sq < farthest_selected) {
                ++(Water ? stats.water_deferred_nearer_than_selected
                         : stats.terrain_deferred_nearer_than_selected);
            }
        }
    }
    if (queue.size() || (!Water && m_near_terrain_upload_queue.size()))
        (Water ? stats.water_nearest_deferred_distance_sq
               : stats.terrain_nearest_deferred_distance_sq) = nearest_deferred;
    // Release snapshot owners at the same boundary as the local candidate lists.
    candidates.clear();
    refinement_candidates.clear();
}

bool RenderPipeline::copy_terrain_mesh_payload(const ChunkMeshSnapshot& chunk,
                                               ChunkMeshPayload& payload) const {
    if (!chunk.source_chunk ||
        ((chunk.terrain_vertex_count == 0) != (chunk.terrain_index_count == 0))) {
        return false;
    }

    const u32 version_before = chunk.source_chunk->mesh_version.load(std::memory_order_acquire);
    if (version_before != chunk.mesh_version) {
        return false;
    }

    std::size_t bytes = 0;
    if (chunk.source_chunk->mesh_vertices.size() != chunk.terrain_vertex_count ||
        chunk.source_chunk->mesh_indices.size() != chunk.terrain_index_count ||
        !mesh_upload_bytes(
            chunk.terrain_vertex_count, sizeof(VoxelVertex), chunk.terrain_index_count, bytes))
        return false;

    payload.mesh_version = version_before;
    payload.diagnostic_lod = chunk.source_chunk->current_lod.load(std::memory_order_acquire);
    payload.vertices = chunk.source_chunk->mesh_vertices;
    payload.indices = chunk.source_chunk->mesh_indices;
    payload.near_terrain_snapshot = chunk.near_terrain_snapshot;
    if (payload.near_terrain_snapshot &&
        !payload.near_terrain_snapshot->matches(*chunk.source_chunk, version_before)) {
        payload.near_terrain_snapshot.reset();
    }

    const u32 version_after = chunk.source_chunk->mesh_version.load(std::memory_order_acquire);
    if (version_after != version_before || (payload.vertices.empty() != payload.indices.empty())) {
        payload.near_terrain_snapshot.reset();
        payload.vertices.clear();
        payload.indices.clear();
        return false;
    }

    return true;
}

bool RenderPipeline::copy_water_mesh_payload(const ChunkMeshSnapshot& chunk,
                                             ChunkMeshPayload& payload) const {
    if (!chunk.source_chunk) {
        return false;
    }

    const u32 version_before =
        chunk.source_chunk->water_mesh_version.load(std::memory_order_acquire);
    if (version_before != chunk.water_mesh_version) {
        return false;
    }

    std::size_t bytes = 0;
    if (chunk.source_chunk->water_mesh_vertices.size() != chunk.water_vertex_count ||
        chunk.source_chunk->water_mesh_indices.size() != chunk.water_index_count ||
        !mesh_upload_bytes(
            chunk.water_vertex_count, sizeof(VoxelVertex), chunk.water_index_count, bytes))
        return false;

    payload.mesh_version = version_before;
    payload.vertices = chunk.source_chunk->water_mesh_vertices;
    payload.indices = chunk.source_chunk->water_mesh_indices;

    const u32 version_after =
        chunk.source_chunk->water_mesh_version.load(std::memory_order_acquire);
    if (version_after != version_before || (payload.vertices.empty() != payload.indices.empty())) {
        payload.vertices.clear();
        payload.indices.clear();
        return false;
    }

    return true;
}

WaterMeshHorizonFrame RenderPipeline::measure_water_horizon(const glm::vec3& eye) const {
    WaterMeshHorizonFrame result;
    // Capture-only scan of resident chunk water. FarWorldWaterMesh is out of scope.
    // Each chunk uses two binary searches over upload-time sorted summaries.
    for (const auto& [id, data] : m_water_render_data) {
        (void)id;
        if (!data.water_mesh_summary.has_value()) {
            ++result.unaudited_chunks;
            continue;
        }
        const auto counts = CountAboveEye(std::span(&*data.water_mesh_summary, 1), eye.y);
        result.above_horizon_triangles += counts.above_horizon_triangles;
        result.tilted_above_horizon_triangles += counts.tilted_above_horizon_triangles;
        result.near_vertical_triangles += counts.near_vertical_triangles;
        result.triangles += counts.triangles;
        result.unaudited_chunks += counts.unaudited_chunks;
    }
    return result;
}

void RenderPipeline::upload_water_mesh(const ChunkMeshSnapshot& chunk,
                                       const ChunkMeshPayload& payload) {
    if (!payload.has_mesh())
        return;

    const bool ladder = m_frame_far_selection.effective == FarWorldMode::Ladder;
    if (payload.vertices.size() > std::numeric_limits<u32>::max() ||
        payload.indices.size() > std::numeric_limits<u32>::max()) {
        m_last_mesh_upload_stats.water_upload_failures++;
        return;
    }

    FarVolumeGpuSizes checked_sizes;
    if (!CheckFarVolumeGpuSizes(
            payload.vertices.size(), payload.indices.size(), checked_sizes, sizeof(VoxelVertex)) ||
        glGetError() != GL_NO_ERROR) {
        m_last_mesh_upload_stats.water_upload_failures++;
        return;
    }

    std::vector<std::int32_t> water_surface_cells;
    if (ladder && !BuildFarWorldWaterSurfaceCells(
                      payload.vertices, payload.indices, chunk.coords.y, water_surface_cells)) {
        m_last_mesh_upload_stats.water_upload_failures++;
        return;
    }

    auto it = m_water_render_data.find(chunk.id);
    const bool version_reused =
        it != m_water_render_data.end() && it->second.mesh_version != payload.mesh_version;
    // Stage in a separate slot. Both backends retain the old buffers and
    // certificate until every write and attribute setup succeeds.
    WaterRenderData data;
    bool slot_created = false;
    bool slot_from_pool = false;
    if (!m_free_water_render_slots.empty()) {
        data = m_free_water_render_slots.back();
        m_free_water_render_slots.pop_back();
        slot_from_pool = true;
    } else {
        glGenVertexArrays(1, &data.vao_id);
        glGenBuffers(1, &data.vbo_id);
        glGenBuffers(1, &data.ebo_id);
        slot_created = true;
    }

    const u32 vertex_count = static_cast<u32>(payload.vertices.size());
    const u32 index_count = static_cast<u32>(payload.indices.size());
    const bool needs_growth =
        data.vertex_capacity < vertex_count || data.index_capacity < index_count;

    // Match the far-volume backend: check the upload error and query the actual
    // store size. Reuse may retain a larger store, but both writes must succeed.
    const auto validate_upload = [needs_growth](GLenum target, std::uint64_t bytes) {
        const bool uploaded = glGetError() == GL_NO_ERROR;
        GLint64 actual = 0;
        glGetBufferParameteri64v(target, GL_BUFFER_SIZE, &actual);
        const bool queried = glGetError() == GL_NO_ERROR;
        return uploaded && queried && actual >= static_cast<GLint64>(bytes) &&
               (!needs_growth || actual == static_cast<GLint64>(bytes));
    };

    // Names are reserved but only become objects once bound, so label after the
    // binds. Pooled slots are relabeled because they now belong to this chunk.
    const bool relabel = slot_created || slot_from_pool;
    const std::string label_prefix =
        relabel ? "water.chunk." + std::to_string(chunk.id) : std::string();
    glBindVertexArray(data.vao_id);
    if (relabel) {
        label_gl_object(GL_VERTEX_ARRAY, data.vao_id, label_prefix + ".vao");
    }
    glBindBuffer(GL_ARRAY_BUFFER, data.vbo_id);
    if (relabel) {
        label_gl_object(GL_BUFFER, data.vbo_id, label_prefix + ".vbo");
    }
    if (needs_growth) {
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(checked_sizes.vertex_bytes),
                     payload.vertices.data(),
                     GL_STATIC_DRAW);
        data.vertex_capacity = vertex_count;
    } else {
        glBufferSubData(GL_ARRAY_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(checked_sizes.vertex_bytes),
                        payload.vertices.data());
    }

    const bool vertex_uploaded = validate_upload(GL_ARRAY_BUFFER, checked_sizes.vertex_bytes);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, data.ebo_id);
    if (relabel) {
        label_gl_object(GL_BUFFER, data.ebo_id, label_prefix + ".ebo");
    }
    if (needs_growth) {
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(checked_sizes.index_bytes),
                     payload.indices.data(),
                     GL_STATIC_DRAW);
        data.index_capacity = index_count;
    } else {
        glBufferSubData(GL_ELEMENT_ARRAY_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(checked_sizes.index_bytes),
                        payload.indices.data());
    }

    const bool index_uploaded = validate_upload(GL_ELEMENT_ARRAY_BUFFER, checked_sizes.index_bytes);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(
        0, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void*)offsetof(VoxelVertex, position));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void*)offsetof(VoxelVertex, normal));
    glBindVertexArray(0);

    const bool attributes_valid = glGetError() == GL_NO_ERROR;
    if (!vertex_uploaded || !index_uploaded || !attributes_valid || data.vao_id == 0 ||
        data.vbo_id == 0 || data.ebo_id == 0) {
        delete_water_slot(data, m_render_registry);
        m_last_mesh_upload_stats.water_upload_failures++;
        return;
    }
    if (needs_growth) {
        m_render_registry.record_buffer_allocation(data.vbo_id, checked_sizes.vertex_bytes);
        m_render_registry.record_buffer_allocation(data.ebo_id, checked_sizes.index_bytes);
    }
    data.ladder_upload_version = ladder ? std::optional<u32>(payload.mesh_version) : std::nullopt;
    data.water_surface_cells = std::move(water_surface_cells);
    data.water_mesh_summary.reset();
    if (m_water_mesh_audit) {
        const glm::vec3 origin =
            glm::vec3(chunk.coords) * glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        data.water_mesh_summary = SummarizeWaterMesh(payload.vertices, payload.indices, origin);
    }
    data.element_count = index_count;
    data.mesh_version = payload.mesh_version;
    data.frames_since_inactive = 0;
    if (it == m_water_render_data.end()) {
        m_water_render_data.emplace(chunk.id, std::move(data));
    } else {
        auto previous = std::move(it->second);
        it->second = std::move(data);
        previous.mesh_version = previous.element_count = previous.frames_since_inactive = 0;
        previous.ladder_upload_version.reset();
        previous.water_surface_cells.clear();
        previous.water_mesh_summary.reset();
        // At most kMaxFreeWaterRenderSlots spare GPU slots are retained.
        if (m_free_water_render_slots.size() < kMaxFreeWaterRenderSlots)
            m_free_water_render_slots.push_back(std::move(previous));
        else
            delete_water_slot(previous, m_render_registry);
    }

    if (slot_created) {
        m_last_mesh_upload_stats.water_slots_created++;
    } else if (needs_growth) {
        m_last_mesh_upload_stats.water_slots_grown++;
    } else if (slot_from_pool || version_reused) {
        m_last_mesh_upload_stats.water_slots_reused++;
    }
}

void RenderPipeline::upload_chunk_mesh(const ChunkMeshSnapshot& chunk,
                                       const ChunkMeshPayload& payload) {
    if (!payload.has_mesh()) {
        return;
    }

    if (payload.vertices.size() > std::numeric_limits<u32>::max() ||
        payload.indices.size() > std::numeric_limits<u32>::max()) {
        m_last_mesh_upload_stats.terrain_upload_failures++;
        return;
    }

    // terrain geometry now lives in the shared bucketed
    // persistent-mapped pool instead of a dedicated VBO/EBO/VAO per chunk.
    // ChunkRenderData stays the per-chunk LIFECYCLE record (TTL, mesh_version,
    // capacity for the distance-budgeted upload selection); it now carries a
    // pool handle (vao/vbo/ebo stay 0 for terrain). The free-slot list is no
    // longer GL-backed for terrain but is retained so the existing telemetry
    // (terrain_slots_reused) keeps meaning "record reused without a pool grow".
    auto it = m_chunk_render_data.find(chunk.id);
    bool record_created = false;
    bool record_from_pool = false;
    if (it == m_chunk_render_data.end()) {
        ChunkRenderData render_data;
        if (!m_free_chunk_render_slots.empty()) {
            render_data = m_free_chunk_render_slots.back();
            m_free_chunk_render_slots.pop_back();
            record_from_pool = true;
        } else {
            record_created = true;
        }
        // A recycled record never carries a stale pool handle: unload_chunk_resources
        // frees the pool slice and clears the handle before pushing to the free list.
        render_data.pool_handle = ChunkRenderData::kInvalidPoolHandle;
        it = m_chunk_render_data.emplace(chunk.id, render_data).first;
    }

    ChunkRenderData& render_data = it->second;
    const u32 vertex_count = static_cast<u32>(payload.vertices.size());
    const u32 index_count = static_cast<u32>(payload.indices.size());
    const bool had_allocation = render_data.pool_handle != ChunkRenderData::kInvalidPoolHandle;
    const u32 prior_vertex_capacity = render_data.vertex_capacity;
    const u32 prior_index_capacity = render_data.index_capacity;

    const std::string label_seed = std::to_string(chunk.id);
    const u32 new_handle = m_chunk_geometry_pool.update(render_data.pool_handle,
                                                        payload.vertices.data(),
                                                        vertex_count,
                                                        payload.indices.data(),
                                                        index_count,
                                                        label_seed.c_str());
    if (new_handle == ChunkRenderData::kInvalidPoolHandle) {
        // A failed replacement keeps the old allocation and foliage support.
        // Its version remains stale, so it will be retried through the queue.
        m_last_mesh_upload_stats.terrain_upload_failures++;
        if (record_created)
            m_last_mesh_upload_stats.terrain_slots_created++;
        return;
    }

    render_data.pool_handle = new_handle;
    m_foliage_pass->update_ground_mesh(chunk.id, chunk.coords, payload.vertices, payload.indices);
    const ChunkGeometryPool::Allocation& alloc = m_chunk_geometry_pool.allocation(new_handle);
    // Track the reserved slot capacity (not just the written count) so the
    // distance-budget "needs growth" checks match the pool's reservation.
    // The allocation ledger counts complete backing storage separately.
    render_data.vertex_capacity = alloc.vertex_slot;
    render_data.index_capacity = alloc.index_slot;
    render_data.element_count = index_count;
    render_data.mesh_version = payload.mesh_version;
    ++m_shadow_terrain_revision;
    render_data.refinement = payload.refinement;
    render_data.diagnostic_lod = payload.diagnostic_lod;
    render_data.frames_since_inactive = 0;

    if (m_farlod) {
        m_farlod->resident_live_terrain().add_origin(
            glm::vec3(chunk.coords) * glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z));
    }

    // Telemetry parity with the legacy slot accounting: a brand-new record is a
    // "slot created"; an existing chunk whose mesh outgrew its reserved slot
    // (so the pool reallocated, raising capacity) is a "slot grown"; a
    // replacement within the prior capacities is a "slot reused".
    const bool grew = had_allocation && (render_data.vertex_capacity > prior_vertex_capacity ||
                                         render_data.index_capacity > prior_index_capacity);
    if (record_created && !had_allocation) {
        m_last_mesh_upload_stats.terrain_slots_created++;
    } else if (grew) {
        m_last_mesh_upload_stats.terrain_slots_grown++;
    } else if (record_from_pool || had_allocation) {
        m_last_mesh_upload_stats.terrain_slots_reused++;
    }
}

void RenderPipeline::unload_water_resources(ChunkID chunk_id) {
    auto it = m_water_render_data.find(chunk_id);
    if (it != m_water_render_data.end()) {
        WaterRenderData data = std::move(it->second);
        data.element_count = 0;
        data.mesh_version = 0;
        data.ladder_upload_version.reset();
        data.water_surface_cells.clear();
        data.water_mesh_summary.reset();
        data.frames_since_inactive = 0;
        if (m_free_water_render_slots.size() < kMaxFreeWaterRenderSlots) {
            m_free_water_render_slots.push_back(std::move(data));
        } else {
            delete_water_slot(data, m_render_registry);
        }
        m_water_render_data.erase(it);
    }
}

void RenderPipeline::unload_chunk_resources(ChunkID chunk_id) {
    if (m_farlod) {
        m_farlod->resident_live_terrain().remove_chunk(chunk_id);
        m_farlod->submitted_live_terrain().remove_chunk(chunk_id);
    }
    m_near_terrain_refinement.forget(chunk_id);
    m_foliage_pass->remove_ground_mesh(chunk_id);
    auto it = m_chunk_render_data.find(chunk_id);
    if (it != m_chunk_render_data.end()) {
        ChunkRenderData data = it->second;
        // return the pool slice before recycling the record. The
        // recycled record must NOT carry a stale handle into the free list.
        if (data.pool_handle != ChunkRenderData::kInvalidPoolHandle) {
            m_chunk_geometry_pool.free(data.pool_handle);
            ++m_shadow_terrain_revision;
            data.pool_handle = ChunkRenderData::kInvalidPoolHandle;
        }
        data.element_count = 0;
        data.mesh_version = 0;
        data.vertex_capacity = 0;
        data.index_capacity = 0;
        data.frames_since_inactive = 0;
        if (m_free_chunk_render_slots.size() < kMaxFreeChunkRenderSlots) {
            m_free_chunk_render_slots.push_back(data);
        } else {
            delete_chunk_slot(data);
        }
        m_chunk_render_data.erase(it);
    }
}

// --- HELPERS ---
void RenderPipeline::init_terrain_textures() {
    const auto& assets = kTerrainLayers;
    const int res =
        static_cast<int>(static_cast<unsigned>(kTerrainTextureResolution) >> m_terrain_first_mip);
    const bool shrink = m_terrainTextureArray && m_terrain_first_mip;
    const int layer_count = static_cast<int>(assets.size());
    m_terrain_texture_fallback_layers = 0;
    m_material_texture_lut.terrain_layer_count = layer_count;

    // The authored plates carry the complete box-filtered chain. Upload
    // only the selected base, then generate its tail in the array as usual.
    const auto load_plate = [&](const std::filesystem::path& rel, LtexCpuImage& img) {
        return load_ltex_cpu_image(m_root_path / rel, img) &&
               img.width == static_cast<uint32_t>(kTerrainTextureResolution) &&
               img.height == static_cast<uint32_t>(kTerrainTextureResolution) &&
               img.channels == 4 && static_cast<unsigned>(img.mip_count) > m_terrain_first_mip;
    };
    constexpr int top_bytes = kTerrainTextureResolution * kTerrainTextureResolution * 4;
    const auto offset = m_terrain_first_mip ? top_bytes : 0;
    auto upload_layer = [&](const std::filesystem::path& rel, int layer, bool is_normal) -> bool {
        LtexCpuImage img;
        if (load_plate(rel, img)) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            layer,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            img.bytes.data() + offset);
            return true;
        }
        // Fallback: magenta checker (albedo) or flat up-normal (normal map).
        if (is_normal) {
            std::vector<unsigned char> flat(static_cast<size_t>(res) * static_cast<size_t>(res) *
                                            4u);
            for (size_t p = 0; p < static_cast<size_t>(res) * static_cast<size_t>(res); ++p) {
                flat[p * 4 + 0] = 128;
                flat[p * 4 + 1] = 128;
                flat[p * 4 + 2] = 255;
                flat[p * 4 + 3] = 255;
            }
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            layer,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            flat.data());
        } else {
            const std::vector<unsigned char> fallback =
                make_terrain_fallback_texture(res, res, layer);
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            layer,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            fallback.data());
            ++m_terrain_texture_fallback_layers;
        }
        LUMINUMBRA_CORE_ERROR("Terrain texture: failed to load.ltex layer '{}'", rel.string());
        return false;
    };

    // All three terrain channels need the same grazing-angle footprint.
    GLfloat terrain_anisotropy = 1.0f;
    const bool terrain_anisotropy_supported =
        GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE;
    if (terrain_anisotropy_supported) {
        GLfloat maximum_anisotropy = 1.0f;
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maximum_anisotropy);
        terrain_anisotropy = std::clamp(maximum_anisotropy, 1.0f, 8.0f);
    }

    // --- Albedo array (sRGB) ---
    if (!m_terrainTextureArray)
        glGenTextures(1, &m_terrainTextureArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainTextureArray);
    if (shrink)
        Rhi::Gl::clear_array_level(10, GL_SRGB8_ALPHA8);
    label_gl_object(GL_TEXTURE, m_terrainTextureArray, "terrain.texture_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_SRGB8_ALPHA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    for (int i = 0; i < layer_count; ++i) {
        upload_layer(assets[static_cast<std::size_t>(i)].albedo, i, /*is_normal=*/false);
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10); // 1024 -> 1 is 11 levels
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY); // build full mip chain from level 0
    m_terrain_layer_means =
        Rhi::Gl::bound_array_means(std::countr_zero(static_cast<unsigned>(res)), layer_count);
    m_ground_patch.Invalidate();

    // --- Normal-map array (linear RGBA8, tangent space) ---
    if (!m_terrainNormalArray)
        glGenTextures(1, &m_terrainNormalArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainNormalArray);
    if (shrink)
        Rhi::Gl::clear_array_level(10, GL_RGBA8);
    label_gl_object(GL_TEXTURE, m_terrainNormalArray, "terrain.normal_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_RGBA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    for (int i = 0; i < layer_count; ++i) {
        upload_layer(assets[static_cast<std::size_t>(i)].normal, i, /*is_normal=*/true);
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10);
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);

    // --- Roughness-map array (linear RGBA8; roughness in.r) — terrain PBR roughness-map ---
    // Per-material AmbientCG roughness plates give per-texel roughness instead of
    // the flat materials.json scalar. Layer
    // order matches albedo/normal. A missing layer falls back to flat 0.85
    // (the design roughness default) and clears m_terrainRoughnessValid so the
    // shader keeps the per-material scalar rather than a wrong constant.
    if (!m_terrainRoughnessArray)
        glGenTextures(1, &m_terrainRoughnessArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_terrainRoughnessArray);
    if (shrink)
        Rhi::Gl::clear_array_level(10, GL_RGBA8);
    label_gl_object(GL_TEXTURE, m_terrainRoughnessArray, "terrain.roughness_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_RGBA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    int roughness_fallbacks = 0;
    for (int i = 0; i < layer_count; ++i) {
        LtexCpuImage img;
        if (load_plate(assets[static_cast<size_t>(i)].roughness, img)) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            i,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            img.bytes.data() + offset);
        } else {
            std::vector<unsigned char> flat(
                static_cast<size_t>(res) * static_cast<size_t>(res) * 4u, 217u); // ~0.85
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            i,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            flat.data());
            ++roughness_fallbacks;
            LUMINUMBRA_CORE_ERROR("Terrain roughness: failed to load.ltex layer '{}'",
                                  assets[static_cast<size_t>(i)].roughness);
        }
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10);
    if (terrain_anisotropy_supported) {
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy);
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    m_terrainRoughnessValid = (roughness_fallbacks == 0) ? 1 : 0;

    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    TextureDesc desc;
    desc.width = desc.height = static_cast<u32>(res);
    desc.layers = static_cast<u32>(layer_count);
    desc.internal_format = GL_SRGB8_ALPHA8;
    m_render_registry.track_texture_allocation("terrain_albedo", m_terrainTextureArray, desc, 11);
    desc.internal_format = GL_RGBA8;
    m_render_registry.track_texture_allocation("terrain_normal", m_terrainNormalArray, desc, 11);
    m_render_registry.track_texture_allocation(
        "terrain_roughness", m_terrainRoughnessArray, desc, 11);

    LUMINUMBRA_CORE_INFO("Terrain texture arrays loaded ({} albedo + {} normal + {} roughness "
                         "layers, {}x{}; roughness_valid={}).",
                         layer_count,
                         layer_count,
                         layer_count,
                         res,
                         res,
                         m_terrainRoughnessValid);
}

void RenderPipeline::init_skinned_texture_array() {
    // UV-mapped skinned-mesh texture array. Two
    // layers (0 = albedo, 1 = tangent-space normal). The engine allocates the
    // array with a flat fallback so a skinned mesh is always drawable; the
    // actual texture set is supplied later by the caller via
    // load_skinned_texture_set, which reads paths from GAME data (the
    // scenario harness pulls them from the creature archetype JSON). No
    // creature/asset path is named in engine source.
    const int res = kSkinnedTextureResolution;
    constexpr int layer_count = 2;

    glGenTextures(1, &m_skinnedTextureArray);

    glBindTexture(GL_TEXTURE_2D_ARRAY, m_skinnedTextureArray);
    label_gl_object(GL_TEXTURE, m_skinnedTextureArray, "skinned.texture_array");
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 0,
                 GL_SRGB8_ALPHA8,
                 res,
                 res,
                 layer_count,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);

    // Flat fallback: layer 0 mid-grey albedo, layer 1 up-normal.
    for (int i = 0; i < layer_count; ++i) {
        const bool is_normal = (i == 1);
        std::vector<unsigned char> fill(static_cast<size_t>(res) * res * 4u);
        for (size_t p = 0; p < static_cast<size_t>(res) * res; ++p) {
            if (is_normal) {
                fill[p * 4 + 0] = 128;
                fill[p * 4 + 1] = 128;
                fill[p * 4 + 2] = 255;
                fill[p * 4 + 3] = 255;
            } else {
                fill[p * 4 + 0] = 120;
                fill[p * 4 + 1] = 150;
                fill[p * 4 + 2] = 90;
                fill[p * 4 + 3] = 255;
            }
        }
        glTexSubImage3D(
            GL_TEXTURE_2D_ARRAY, 0, 0, 0, i, res, res, 1, GL_RGBA, GL_UNSIGNED_BYTE, fill.data());
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 10);
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    // Layers are valid (flat fallback) even before a set is loaded.
    m_skinnedAlbedoLayer = 0;
    m_skinnedNormalLayer = 1;
    LUMINUMBRA_CORE_INFO("Skinned texture array allocated ({} layers, {}x{}, flat fallback).",
                         layer_count,
                         res,
                         res);
}

bool RenderPipeline::load_skinned_texture_set(const std::filesystem::path& albedo_path,
                                              const std::filesystem::path& normal_path,
                                              int& albedo_layer_out,
                                              int& normal_layer_out) {
    // Generic, data-driven loader. Uploads the supplied
    // albedo into layer 0 and normal into layer 1; a missing/mismatched file
    // leaves that layer's existing fallback in place. Callers (scenario harness)
    // pass paths read from game data, so no content name lives in engine source.
    if (m_skinnedTextureArray == 0) {
        init_skinned_texture_array();
    }
    const int res = kSkinnedTextureResolution;
    glBindTexture(GL_TEXTURE_2D_ARRAY, m_skinnedTextureArray);

    struct SetLayer {
        const std::filesystem::path& path;
        int layer;
    };
    const std::array<SetLayer, 2> set = {{{albedo_path, 0}, {normal_path, 1}}};
    bool albedo_ok = false;
    for (const auto& s : set) {
        if (s.path.empty())
            continue;
        LtexCpuImage img;
        if (load_ltex_cpu_image(s.path, img) && img.width == static_cast<uint32_t>(res) &&
            img.height == static_cast<uint32_t>(res) && img.channels == 4u) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            s.layer,
                            static_cast<GLsizei>(img.width),
                            static_cast<GLsizei>(img.height),
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            img.bytes.data());
            if (s.layer == 0)
                albedo_ok = true;
        } else {
            LUMINUMBRA_CORE_WARN("Skinned texture set: failed to load '{}', keeping flat fallback.",
                                 s.path.string());
        }
    }
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

    m_skinnedAlbedoLayer = 0;
    m_skinnedNormalLayer = 1;
    albedo_layer_out = m_skinnedAlbedoLayer;
    normal_layer_out = m_skinnedNormalLayer;
    LUMINUMBRA_CORE_INFO("Skinned texture set loaded (albedo {}, {}x{}).",
                         albedo_ok ? "textured" : "fallback",
                         res,
                         res);
    return albedo_ok;
}

void RenderPipeline::init_static_model_texture_array() {
    const int res = kStaticModelTextureResolution;
    const int layers = kStaticModelTextureLayers;
    // At grazing angles an isotropic mip averages across the gaps between
    // leaves even when they span several pixels along the row. Keep opacity,
    // normals and surface properties on the same bounded footprint.
    float anisotropy = 1.0f;
    if (GLAD_GL_VERSION_4_6 ||
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE) {
        anisotropy = Rhi::Gl::query_max_texture_anisotropy(8.0f);
    }
    for (int kind = 0; kind < 3; ++kind) {
        auto& texture = kind == 0
                            ? m_staticModelTextureArray
                            : (kind == 1 ? m_staticModelNormalArray : m_staticModelSurfaceArray);
        glGenTextures(1, &texture);

        glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
        label_gl_object(
            GL_TEXTURE,
            texture,
            kind == 0 ? "static_model.albedo_array"
                      : (kind == 1 ? "static_model.normal_array" : "static_model.surface_array"));
        glTexStorage3D(
            GL_TEXTURE_2D_ARRAY, 10, kind == 0 ? GL_SRGB8_ALPHA8 : GL_RGBA8, res, res, layers);
        std::vector<unsigned char> fill(static_cast<size_t>(res) * res * 4u);
        for (size_t p = 0; p < fill.size(); p += 4) {
            fill[p] = kind == 0 ? 120 : (kind == 1 ? 128 : 255);
            fill[p + 1] = kind == 0 ? 120 : (kind == 1 ? 128 : 217);
            fill[p + 2] = kind == 0 ? 120 : (kind == 1 ? 255 : 0);
            fill[p + 3] = 255;
        }
        for (int layer = 0; layer < layers; ++layer)
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            0,
                            0,
                            0,
                            layer,
                            res,
                            res,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            fill.data());
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
        Rhi::Gl::set_bound_texture_array_anisotropy(anisotropy);
        glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    m_staticModelNextLayer = 0;
    LUMINUMBRA_CORE_INFO(
        "Static-model albedo/normal/surface arrays allocated ({} layers each, {}x{}).",
        layers,
        res,
        res);
}

bool RenderPipeline::load_static_model_texture_set(const std::filesystem::path& albedo_path,
                                                   const std::filesystem::path& normal_path,
                                                   const std::filesystem::path& surface_path,
                                                   int& albedo_layer_out,
                                                   int& normal_layer_out) {
    if (m_staticModelTextureArray == 0)
        init_static_model_texture_array();
    if (m_staticModelNextLayer >= kStaticModelTextureLayers)
        return false;
    const int res = kStaticModelTextureResolution;
    std::array<LtexCpuImage, 3> images;
    const std::array<std::filesystem::path, 3> paths = {albedo_path, normal_path, surface_path};
    for (size_t kind = 0; kind < images.size(); ++kind) {
        auto& img = images[kind];
        if (!load_ltex_cpu_image(paths[kind], img) || img.width != static_cast<uint32_t>(res) ||
            img.height != static_cast<uint32_t>(res) || img.channels != 4u || img.mip_count != 10) {
            LUMINUMBRA_CORE_ERROR("Static-model texture set refused: '{}' requires a complete "
                                  "512x512 RGBA mip chain.",
                                  paths[kind].string());
            return false;
        }
    }
    const int layer = m_staticModelNextLayer;
    for (size_t kind = 0; kind < images.size(); ++kind) {
        const auto& img = images[kind];
        glBindTexture(GL_TEXTURE_2D_ARRAY,
                      kind == 0
                          ? m_staticModelTextureArray
                          : (kind == 1 ? m_staticModelNormalArray : m_staticModelSurfaceArray));
        size_t offset = 0;
        int size = res;
        for (int mip = 0; mip < img.mip_count; ++mip) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            mip,
                            0,
                            0,
                            layer,
                            size,
                            size,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            img.bytes.data() + offset);
            offset += static_cast<size_t>(size) * static_cast<size_t>(size) * 4u;
            size = std::max(1, size / 2);
        }
    }
    // Imported mips preserve linear-light color, normal direction and leaf coverage.
    // Regenerating the array mips here would discard that authored data.
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    ++m_staticModelNextLayer;
    albedo_layer_out = layer;
    normal_layer_out = layer;
    return true;
}

void RenderPipeline::register_static_model_textures() {
    // Data-driven: data/models/trees/tree_textures.json maps each part mesh to its
    // albedo/normal.ltex + an alpha-test flag (leaves). Render-only; absent file
    // is a graceful no-op (parts keep the flat fallback / terrain look).
    const std::filesystem::path manifest = m_root_path / "data/models/trees/tree_textures.json";
    Filesystem::ContentInput in(manifest);
    if (!in)
        return;
    try {
        nlohmann::json j;
        in >> j;
        for (const auto& m : j.value("models", nlohmann::json::array())) {
            const std::string mesh = m.value("mesh", std::string{});
            if (mesh.empty())
                continue;
            const std::filesystem::path albedo =
                m.contains("albedo") ? (m_root_path / m["albedo"].get<std::string>())
                                     : std::filesystem::path{};
            const std::filesystem::path normal =
                m.contains("normal") ? (m_root_path / m["normal"].get<std::string>())
                                     : std::filesystem::path{};
            const std::filesystem::path surface = m_root_path / m.at("surface").get<std::string>();
            int al = -1, nl = -1;
            const bool ok = load_static_model_texture_set(albedo, normal, surface, al, nl);
            if (!ok)
                continue;
            StaticModelTex tex;
            tex.albedoLayer = al;
            tex.normalLayer = nl;
            tex.surfaceLayer = al;
            tex.alphaTest = m.value("alpha_test", false);
            tex.doubleSided = m.value("double_sided", tex.alphaTest);
            tex.metallicFactor = std::clamp(m.value("metallic_factor", 1.0f), 0.0f, 1.0f);
            tex.physicalMaterial = m.value("physical_material",
                                           m.value("finish", tex.alphaTest ? "fibre" : "wood_dry"));
            tex.retentionMask = m.value("retention_mask", false);
            tex.seasonRamp = SeasonRamp::Parse(m);
            m_staticModelTextures[mesh] = tex;
        }
        LUMINUMBRA_CORE_INFO("Static-model textures registered ({} models).",
                             m_staticModelTextures.size());
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_WARN("tree_textures.json parse failed: {}", e.what());
    }
}

void RenderPipeline::load_material_texture_lut() {
    // Parse the texture_layer/normal_layer/tiling columns from materials.json
    // (documented design). Defaults (untextured/flat, tiling 4) are kept for any
    // material that omits the columns or for a missing file.
    m_material_texture_lut = MaterialTextureLut{};
    m_ground_patch.Invalidate();
    const std::filesystem::path path = m_root_path / "data/common/materials.json";
    Filesystem::ContentInput in(path);
    if (!in) {
        LUMINUMBRA_CORE_WARN(
            "Material texture LUT: materials.json not found at '{}', terrain stays untextured.",
            path.string());
        return;
    }
    try {
        nlohmann::json doc = nlohmann::json::parse(in);
        if (!doc.contains("materials") || !doc["materials"].is_array()) {
            LUMINUMBRA_CORE_WARN("Material texture LUT: materials.json missing 'materials' array.");
            return;
        }
        int textured = 0;
        for (const auto& mat : doc["materials"]) {
            if (!mat.contains("id"))
                continue;
            const int id = mat["id"].get<int>();
            if (id < 0 || id >= 256)
                continue;
            if (mat.contains("texture_layer")) {
                m_material_texture_lut.texture_layer[static_cast<size_t>(id)] =
                    mat["texture_layer"].get<int>();
                if (m_material_texture_lut.texture_layer[static_cast<size_t>(id)] >= 0)
                    ++textured;
            }
            if (mat.contains("normal_layer")) {
                m_material_texture_lut.normal_layer[static_cast<size_t>(id)] =
                    mat["normal_layer"].get<int>();
            }
            if (mat.contains("tiling")) {
                const float t = mat["tiling"].get<float>();
                if (t > 0.0f)
                    m_material_texture_lut.tiling[static_cast<size_t>(id)] = t;
            }
            if (mat.contains("emissive_intensity")) {
                m_material_texture_lut.emissive_intensity[static_cast<size_t>(id)] =
                    std::max(0.0f, mat["emissive_intensity"].get<float>());
            } else if (mat.contains("emission")) {
                // A material with authored emission but no explicit intensity
                // defaults to unit intensity so legacy emissive materials glow.
                m_material_texture_lut.emissive_intensity[static_cast<size_t>(id)] = 1.0f;
            }
            if (mat.contains("roughness")) {
                m_material_texture_lut.roughness[static_cast<size_t>(id)] =
                    glm::clamp(mat["roughness"].get<float>(), 0.0f, 1.0f);
                m_material_texture_lut.roughness_set[static_cast<size_t>(id)] = true;
            }
            // terrain PBR: metallic column (was hardcoded in init_material_lut). 0..1.
            if (mat.contains("metallic")) {
                m_material_texture_lut.metallic[static_cast<size_t>(id)] =
                    glm::clamp(mat["metallic"].get<float>(), 0.0f, 1.0f);
                m_material_texture_lut.metallic_set[static_cast<size_t>(id)] = true;
            }
            //  optional albedo multiplier (render-only LUT
            // calibration). Clamped to a sane (0, 1] range; absent -> 1.0.
            if (mat.contains("albedo_scale")) {
                m_material_texture_lut.albedo_scale[static_cast<size_t>(id)] =
                    glm::clamp(mat["albedo_scale"].get<float>(), 0.0f, 1.0f);
            }
            //  dusty- palette: optional per-material warm albedo tint
            // [r,g,b] (render-only). Absent -> [1,1,1] (no-op). The tint is a
            // MULTIPLIER baked into the 0..1 RGBA8 LUT, so it is clamped to
            // [0,1]: a channel can only be left at 1 or suppressed. "Warmth" is
            // therefore achieved by lowering G/B relative to R (not by boosting
            // R > 1, which the RGBA8 LUT cannot represent).
            if (mat.contains("albedo_tint") && mat["albedo_tint"].is_array() &&
                mat["albedo_tint"].size() == 3) {
                const auto& t = mat["albedo_tint"];
                m_material_texture_lut.albedo_tint[static_cast<size_t>(id)] =
                    glm::vec3(glm::clamp(t[0].get<float>(), 0.0f, 1.0f),
                              glm::clamp(t[1].get<float>(), 0.0f, 1.0f),
                              glm::clamp(t[2].get<float>(), 0.0f, 1.0f));
            }
        }
        LUMINUMBRA_CORE_INFO(
            "Material texture LUT parsed: {} textured material(s) from materials.json.", textured);
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_WARN(
            "Material texture LUT: failed to parse materials.json ({}); terrain stays untextured.",
            e.what());
        m_material_texture_lut = MaterialTextureLut{};
    }
}

void RenderPipeline::init_material_lut() {
    // Material properties LUT ( two rows;  adds row 2). Sampled by
    // material id (u = id/255) at the row centers:
    //   row 0 (v=1/6): [R metallic, G roughness, B AO, A magical-flag]
    //   row 1 (v=1/2): [R texture_layer/255, G normal_layer/255, B tiling/64,
    //                   A has_texture]
    //   row 2 (v=5/8): [R emissive_intensity/kEmissiveLutScale,
    //                   G albedo_scale (0..1, default 1; ), B/A reserved]
    //   row 3 (v=7/8): [RGB albedo_tint (default 1,1,1;  dusty-), A reserved]
    // The texture/emissive columns come from materials.json
    // (load_material_texture_lut). The emissive_intensity column drives the
    // emission->lighting->glow chain ( calibration); it is stored
    // normalized by kEmissiveLutScale so the 0..1 RGBA8 LUT covers intensities
    // up to that ceiling, and the lighting pass rescales it back.
    // ROWS widened 3->4 to carry the per-material albedo_tint. The shader
    // row v-coords are now the centers (row+0.5)/4 = 0.125/0.375/0.625/0.875.
    const int MATERIAL_COUNT = 256;
    const int ROWS = 4;

    // Default fill: NON-metallic (metallic 0). A 0.1 metallic default tinted the
    // Fresnel F0 toward albedo on every material without an explicit row — notably
    // the skinned avatar (which falls through to the default), producing a spurious
    // cyan/blue specular lobe. Dielectric default (metallic 0, F0 0.04) is correct;
    // real metals set their own row.
    std::vector<glm::vec4> materialData(static_cast<size_t>(MATERIAL_COUNT) * ROWS,
                                        glm::vec4(0.0f, 0.8f, 1.0f, 0.0f));
    auto row0 = [&](int id) -> glm::vec4& {
        return materialData[static_cast<size_t>(id)];
    };
    auto row1 = [&](int id) -> glm::vec4& {
        return materialData[static_cast<size_t>(MATERIAL_COUNT + id)];
    };
    auto row2 = [&](int id) -> glm::vec4& {
        return materialData[static_cast<size_t>(2 * MATERIAL_COUNT + id)];
    };
    auto row3 = [&](int id) -> glm::vec4& {
        return materialData[static_cast<size_t>(3 * MATERIAL_COUNT + id)];
    };

    // Row 0 (metallic / roughness / AO / magical).: the G (roughness)
    // channel is now DRIVEN by the materials.json roughness column (default 0.85)
    // via the parsed LUT; metallic/AO/magical keep their authored values. The
    // roughness feeds the G-buffer and the lighting specular response.
    row0(0) = glm::vec4(0.0f, 0.8f, 1.0f, 0.0f);   // Air/Default (dielectric)
    row0(1) = glm::vec4(0.05f, 0.85f, 1.0f, 0.0f); // Stone
    row0(2) = glm::vec4(0.0f, 0.9f, 1.0f, 0.0f);   // Soil
    row0(3) = glm::vec4(0.0f, 0.8f, 1.0f, 0.0f);   // Grass
    row0(4) = glm::vec4(0.0f, 0.75f, 1.0f, 0.0f);  // Sand
    row0(5) = glm::vec4(0.02f, 0.95f, 1.0f, 0.0f); // Deepslate
    row0(6) = glm::vec4(0.1f, 0.05f, 1.0f, 1.0f);  // Luminous Crystal (magical in alpha)
    row0(7) = glm::vec4(0.0f, 0.1f, 1.0f, 0.0f);   // Water
    // far-water sheet (id 200,
    // FarLodSystem::kFarWaterMaterialId). Without an explicit row this id
    // inherited the unknown-material defaults below (metallic 0.1, roughness
    // 0.85), so an up-facing sheet at noon picked up a broad white specular lobe
    // (F0 = mix(0.04, albedo, 0.1)) that, on top of the already-clipping diffuse,
    // washed the sheet toward warm-white. The deep-water albedo fix in
    // g_buffer.frag relies on a FULLY matte surface: metallic 0 (no metal F0
    // toward albedo), roughness 1.0, AO 1.0. Any glossier setting (0.10 and
    // 0.55 were both tried) turns the sheet into a sun-colored mirror at
    // grazing incidence - the stations that matter view the sea near-grazing,
    // Fresnel rises toward 1 there, and the white sun specular swamps the dark
    // blue diffuse. The sheet is a flat SKY-REFLECTION-TINT approximation by
    // design (see the g_buffer.frag case-200 comment), so it carries its look
    // entirely in the albedo. Set BEFORE the data-driven roughness override so
    // the override's "unknown -> 0.85" branch does not stomp the explicit
    // roughness (id 200 is render-only and never appears in materials.json).
    row0(200) = glm::vec4(0.0f, 1.0f, 1.0f, 0.0f); // Far-water sheet (matte sky-tint water)
    // Override the roughness channel from the data-driven column. Materials that
    // do not declare roughness keep the 0.85 default (matching the authored
    // values above for the common terrain ids).
    for (int id = 0; id < MATERIAL_COUNT; ++id) {
        if (id == 200) {
            // explicit far-water row authored above;
            // it is not a materials.json material, so skip the data-driven /
            // unknown-default roughness override that would force it to 0.85.
            continue;
        }
        if (m_material_texture_lut.roughness_set[static_cast<size_t>(id)]) {
            row0(id).g = m_material_texture_lut.roughness[static_cast<size_t>(id)];
        } else if (id != 0) {
            // Unknown materials default to 0.85 (documented design roughness default).
            row0(id).g = 0.85f;
        }
        // terrain PBR: metallic (row0.r) is now data-driven too. Materials that
        // declare metallic in materials.json override the authored fallback
        // above; the JSON values match the prior hardcoded ones, so this is a
        // zero-visible-change activation of the authoring path. The id==200
        // far-water matte row is skipped above (continue), so its metallic 0
        // stays intact (a glossier far sheet becomes a sun mirror at grazing
        // incidence — see the far-water comment above).
        if (m_material_texture_lut.metallic_set[static_cast<size_t>(id)]) {
            row0(id).r = m_material_texture_lut.metallic[static_cast<size_t>(id)];
        }
    }

    // Rows 1 + 2 (texture + emissive columns) — baked from the parsed LUT.
    for (int id = 0; id < MATERIAL_COUNT; ++id) {
        const int tl = m_material_texture_lut.texture_layer[static_cast<size_t>(id)];
        const int nl = m_material_texture_lut.normal_layer[static_cast<size_t>(id)];
        const float tiling = m_material_texture_lut.tiling[static_cast<size_t>(id)];
        row1(id) = TerrainTextureRow(tl, nl, tiling);
        const float ei = m_material_texture_lut.emissive_intensity[static_cast<size_t>(id)];
        //  row2.G carries the per-material albedo multiplier
        // (default 1.0). The G-buffer samples it and scales the baked textured
        // albedo (sand-flat noon-brightness calibration). Stored directly (0..1).
        const float albedo_scale = m_material_texture_lut.albedo_scale[static_cast<size_t>(id)];
        row2(id) = glm::vec4(glm::clamp(ei / kEmissiveLutScale, 0.0f, 1.0f),
                             glm::clamp(albedo_scale, 0.0f, 1.0f),
                             0.0f,
                             0.0f);
        //  dusty- palette: row3.rgb = per-material warm albedo tint
        // (default 1,1,1 = byte-identical no-op). Clamped to the LUT's 0..1 RGBA8
        // range; tints are warm-desaturating multipliers <= 1 so no clamp loss.
        const glm::vec3 tint = m_material_texture_lut.albedo_tint[static_cast<size_t>(id)];
        row3(id) = glm::vec4(glm::clamp(tint, glm::vec3(0.0f), glm::vec3(1.0f)), 0.0f);
    }

    glGenTextures(1, &m_materialLUT);

    glBindTexture(GL_TEXTURE_2D, m_materialLUT);
    label_gl_object(GL_TEXTURE, m_materialLUT, "terrain.material_lut");
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGBA8,
                 MATERIAL_COUNT,
                 ROWS,
                 0,
                 GL_RGBA,
                 GL_FLOAT,
                 materialData.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    LUMINUMBRA_CORE_INFO(
        "Material LUT initialized ({} materials x {} rows).", MATERIAL_COUNT, ROWS);
}

// --- TEXTURE-ARRAY RESIDENCY MANAGER ---

namespace {

constexpr uint32_t kLtexMagic = 0x5845544C; // 'LTEX' little-endian
constexpr uint16_t kLtexVersion = 1;

template<typename T>
bool ReadPod(std::istream& in, T& value) {
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
    return static_cast<bool>(in);
}

} // namespace

bool RenderPipeline::load_ltex_cpu_image(const std::filesystem::path& path, LtexCpuImage& out) {
    Filesystem::ContentInput in(path, std::ios::binary);
    if (!in) {
        LUMINUMBRA_CORE_ERROR("Texture residency: could not open.ltex '{}'", path.string());
        return false;
    }

    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t mip_count = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t channels = 0;
    if (!ReadPod(in, magic) || !ReadPod(in, version) || !ReadPod(in, mip_count) ||
        !ReadPod(in, width) || !ReadPod(in, height) || !ReadPod(in, channels)) {
        LUMINUMBRA_CORE_ERROR("Texture residency: truncated.ltex header '{}'", path.string());
        return false;
    }
    if (magic != kLtexMagic) {
        LUMINUMBRA_CORE_ERROR("Texture residency: bad.ltex magic in '{}'", path.string());
        return false;
    }
    if (version != kLtexVersion) {
        LUMINUMBRA_CORE_ERROR(
            "Texture residency: unsupported.ltex version {} in '{}'", version, path.string());
        return false;
    }
    uint16_t max_mips = 1;
    for (uint32_t dimension = std::max(width, height); dimension > 1; dimension /= 2)
        ++max_mips;
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || channels == 0 ||
        channels > 4 || mip_count == 0 || mip_count > max_mips) {
        LUMINUMBRA_CORE_ERROR("Texture residency: invalid.ltex dimensions in '{}'", path.string());
        return false;
    }

    // Compute the total mip-chain byte count (dimensions halve, floored, min 1).
    size_t total_bytes = 0;
    {
        uint32_t w = width;
        uint32_t h = height;
        for (uint16_t level = 0; level < mip_count; ++level) {
            total_bytes += static_cast<size_t>(w) * h * channels;
            w = std::max(1u, w / 2u);
            h = std::max(1u, h / 2u);
        }
    }

    std::error_code size_error;
    const auto file_bytes = Filesystem::capture_content_paths().active()
                                ? in.verified_size()
                                : std::filesystem::file_size(path, size_error);
    constexpr size_t kHeaderBytes = 17;
    if (size_error || total_bytes > 256u * 1024u * 1024u ||
        file_bytes != kHeaderBytes + total_bytes) {
        LUMINUMBRA_CORE_ERROR("Texture residency: invalid.ltex byte count in '{}'", path.string());
        return false;
    }

    out.width = width;
    out.height = height;
    out.channels = channels;
    out.mip_count = mip_count;
    out.bytes.resize(total_bytes);
    in.read(reinterpret_cast<char*>(out.bytes.data()), static_cast<std::streamsize>(total_bytes));
    if (!in) {
        LUMINUMBRA_CORE_ERROR("Texture residency: truncated.ltex mip data '{}'", path.string());
        return false;
    }
    return true;
}

void RenderPipeline::update_time_of_day(float deltaTime,
                                        SkyAtmosphereLut::Publication sky_publication) {
    // while HELD (photo-mode time-of-day scrub), the day clock does NOT
    // auto-advance — the externally-set m_timeOfDay (via set_time_of_day) persists and the
    // sun/season below recompute from it. Render-only; never touches the sim clock.
    // when the sim tick drove TOD this frame (set_time_of_day_tick), the
    // wall-clock advance is also skipped — the tick is the time authority. Paths that
    // never feed the tick (scenarios, tests, menus) keep the legacy wall-clock advance
    // at the shared day length.
    if (!m_timeOfDayHold && !m_todTickDriven) {
        const auto day_ticks =
            m_dayLengthOverride ? m_dayLengthTicks : m_renderClock.calendar().dayLengthTicks;
        m_dayDurationSeconds = static_cast<double>(day_ticks) /
                               luminumbra::core::SimulationClock::kCanonicalTickRateHz;
        if (const auto& seconds = Client::presentation_clock().capture_seconds())
            m_elapsedDayPhase = std::fmod(*seconds / m_dayDurationSeconds, 1.0);
        else
            m_elapsedDayPhase =
                std::fmod(m_elapsedDayPhase + deltaTime / m_dayDurationSeconds, 1.0);
        m_timeOfDay = Rendering::SolarTimeFromNoonElapsed(m_elapsedDayPhase, m_renderClock);
    }
    m_todTickDriven = false;

    // SEASON phase / wave / declination as a PURE FUNCTION of the
    // tick count -- integer epoch math then a single DeterministicMath trig evaluation, no
    // wall-clock, no float accumulator. Extracted to Rendering::ComputeSeason (TimeOfDayModel.h)
    // so the frame runs the SAME code the unit gate tests.  (the default every
    // non-season scenario sees) is season-NEUTRAL and reproduces the pre-season sun arc /
    // palette EXACTLY. Render-derived, one-way, never folded into world_hash.
    namespace DM = Luminumbra::DeterministicMath;
    const Rendering::SeasonState season =
        m_worldClock ? Rendering::ComputeSeason(*m_worldClock)
                     : Rendering::ComputeSeason(m_seasonTick, kTicksPerSeasonCycle);
    m_seasonPhase = season.phase;
    const float season_wave = season.wave;
    m_seasonSunDeclination = season.sunDeclination;

    //  Tier 1: sun + moon are now two evaluated instances of the
    // celestial-body seam (CelestialBodyModel.h), which calls the  primitives
    // VERBATIM — bit-identical by construction (the SunMoonSeamBitExact gate pins it).
    // TRIG (byte-fragile): the sun direction uses UNQUALIFIED sin/cos inside the
    // primitive; the moon uses std::sin/std::cos — the asymmetry is intentional.
    // The LUMIN_MOON env read (parsed once) stays here as a client-config concern.
    static const float s_moon_env = [] {
        if (const auto value = Core::ReadEnvironment("LUMIN_MOON")) {
            float illumination = -1.0f;
            if (Core::ParseNumber(*value, illumination))
                return illumination;
            // The static initializer bounds this diagnostic to once per process.
            LUMINUMBRA_CORE_WARN("Invalid LUMIN_MOON; using configured illumination");
        }
        return -1.0f;
    }();
    const float moon_forced = s_moon_env >= 0.0f ? s_moon_env : m_moonIllumOverride;
    const Rendering::CelestialFrame celestial =
        Rendering::EvaluateCelestialBodies(m_timeOfDay,
                                           m_seasonSunDeclination,
                                           m_celestialTick,
                                           moon_forced,
                                           get_lunar_period_ticks());
    const Rendering::SunGeometry& sun_geo = celestial.sun_geometry;
    const float season_tilt_z = sun_geo.tiltZ;
    m_sun.direction = sun_geo.direction;

    float sun_up_factor = sun_geo.upFactor;
    // Sun elevation above the horizon (radians). Exposed for the season sweep so it can assert
    // per-season sun-path bands.
    m_sunElevationRad = sun_geo.elevationRad;
    // A 0->1 DAY-FACTOR (not the sun magnitude any more —  moved the direct-sun
    // magnitude onto the physical transmittance coupling below, m_sun.color). This still
    // drives the daytime-ness blends: skybox/foliage/particle sun intensity, the water sky
    // reflection, the waterfall lit-fraction, and the ambient day/night + hue-tint mixes.
    m_sun.intensity = sun_geo.sunIntensity;

    // the sky dome's day/twilight/night blend is keyed off the sun's
    // RAW elevation (a WIDER band than m_sun.intensity) so civil twilight stays lit and WARM:
    // ~0.5-0.6 at the horizon, full day while the sun is up, collapsing to 0 only once the sun
    // is well below the horizon. This is what makes dawn/dusk glow instead of jumping to night.
    m_skyDayFactor = sun_geo.skyDomeDayFactor;

    //  refresh the sun-dependent sky-view LUT (no-op unless the sun moved past
    // the small threshold), sharing the SAME atmosphere the skybox + aerial pass use so
    // the sky and ambient redden coherently at low sun. (The daytime ambient still tints
    // its HUE from the normalized scattering below; the SUN magnitude is now the physical
    // transmittance coupling —  — not a normalized-to-~1 hue multiplier.)
    double refresh_ms = 0.0;
    const glm::vec3 toward_sun = -m_sun.direction;
    // Replay/capture consumers always retain same-frame publication, even if a
    // caller mistakenly requests deferred publication for an offscreen frame.
    const auto publication = SkyAtmosphereLut::select_publication(
        {.interactive = sky_publication == SkyAtmosphereLut::Publication::Deferred,
         .replay = m_far_world_paired || DebugViewPass::controls().frozen ||
                   DebugViewPass::replay_mode(DebugViewPass::geometry_view()),
         .capture = m_capture_diagnostics.enabled || m_offscreen_target_active ||
                    Client::presentation_clock().capture_seconds().has_value(),
         .benchmark = m_benchmark_gpu_queries != nullptr,
         .headless = false,
         .test_harness = false});
    auto* probe = PerfLeverProbe::current;
    const bool pending = probe && m_sky_lut.readback_pending();
    const auto previous_tag = probe ? m_sky_lut.completed_synchronous_tag() : 0;
    bool refreshed = false;
    {
        const PerfLeverProbe::Interval timing(PerfLeverProbe::Pass::SkyView);
        refreshed =
            m_sky_lut.ready() && m_sky_lut.refresh_sky_view(toward_sun, &refresh_ms, publication);
    }
    if (probe) {
        const auto tag = m_sky_lut.completed_synchronous_tag();
        probe->sky_submitted = !pending && m_sky_lut.readback_pending();
        probe->sky_adopted = pending && refreshed && !m_sky_lut.readback_pending() &&
                             m_sky_lut.deferred_mapping_retained();
        probe->sky_synchronous = refreshed && tag != 0 && tag != previous_tag;
    }
    if (refreshed) {
        if (m_skybox_pass)
            m_skybox_pass->invalidate_dome();
        m_skyScatterAmbient = m_sky_lut.sky_ambient();
    }
    if (publication == SkyAtmosphereLut::Publication::Deferred && m_sky_lut.ready() &&
        m_sky_lut.gpu_skyview_enabled() && (refreshed || m_sky_lut.readback_pending())) {
        // All sky, aerial and direct-light consumers use the published input
        // while the next GPU result is pending. The requested sun above still
        // comes from the current clock on every frame.
        m_sun.direction = -m_sky_lut.sky_view_sun_dir();
    }
    m_sky_view_refresh_ms =
        refresh_ms; // 0.0 on no-refresh frames; copied into stats after the per-frame reset

    //  rendering: the direct-sun MAGNITUDE is the LUT transmittance
    // toward the sun × a top-of-atmosphere solar constant (calibrated 1/t_ref so the
    // overhead sun == the prior calibrated noon magnitude), replacing the authored
    // smoothstep intensity ramp + horizonColor hue mix. As the sun lowers the longer
    // optical path both DIMS and REDDENS the sun from one physical model (blue eaten
    // first -> the golden hour). See SunLightModel.h. Noon + all high sun (sun_up ≥ 0.25)
    // stays byte-identical to the prior code (division form, clamp was a no-op there);
    // only the low-sun arc changes. Render-only; never world_hash.
    glm::vec3 t_now(1.0f);
    glm::vec3 t_ref(1.0f);
    if (m_sky_lut.ready()) {
        const float sun_cos = glm::clamp(sun_up_factor, -1.0f, 1.0f);
        t_now = m_sky_lut.sun_transmittance(sun_cos);
        t_ref = m_sky_lut.sun_transmittance(1.0f); // overhead-sun reference
    }
    m_sun.color = SunBaseHue() * SunIrradiance(t_now, t_ref, sun_up_factor);

    // SEASON PALETTE tint. A small luminance-preserving hue shift
    // selects the biome material/foliage palette feel per season. The direction
    // REINFORCES the seasonal sun path rather than fighting it: WINTER (low arc,
    // season_wave < 0) leans WARM/golden -- matching the long-optical-path low
    // sun -- while SUMMER (high arc, season_wave > 0) leans COOL/blue, matching
    // the high overhead sun. Applied to the SUN color (and, below, the ambient)
    // so the whole lit scene + foliage picks up the seasonal cast. Amplitude is
    // small and luminance-normalized so it modulates HUE without moving the
    // calibrated noon luminance the LodGround/RenderHealth baselines depend on.
    // Render-only. (season_wave: +1 summer -> R down/B up; -1 winter -> R up/B
    // down.)
    // SEASON PALETTE tint (Rendering::SeasonPaletteTint) -- a small
    // luminance-preserving hue shift (WINTER warm, SUMMER cool) applied to the sun color (and the
    // ambient below). Luminance-normalized so it rotates HUE only; the calibrated noon luminance
    // the LodGround/RenderHealth baselines depend on does not move. Render-only.
    m_seasonPaletteTint = Rendering::SeasonPaletteTint(season_wave);
    m_sun.color *= m_seasonPaletteTint;

    //  Tier 1: the moon instance of the celestial frame (VERBATIM
    // ComputeMoonGeometry + ComputeMoonIllumination underneath). m_moonLightDir is
    // its TOWARD-LIGHT vector (same convention as u_sun.direction), overhead at
    // midnight so get_light_space_matrices can re-key the shadow cascade onto the
    // moon at night; m_moonDirection places the disc; illumination carries the
    // deterministic lunar phase (the "two night modes"), env/override resolved above.
    m_moonDirection = celestial.moon.travel_direction;
    m_moonLightDir = celestial.moon.light_direction;
    m_moonUpFactor = celestial.moon.up_factor;
    m_moonIllumination = celestial.moon.illumination;
    (void)season_tilt_z; // consumed inside the seam's moon evaluation now

    const auto skyIrradiance =
        m_sky_lut.ready() ? std::optional{m_skyScatterAmbient} : std::nullopt;
    const auto tint = biome_tint();
    m_sun.color *= tint;
    m_skyAmbientColor = ComputeSkyAmbient(skyIrradiance,
                                          NightAmbientColor(m_moonIllumination, m_moonUpFactor),
                                          m_seasonPaletteTint,
                                          m_sun.intensity,
                                          sun_up_factor) *
                        tint;

    // Deterministic time-of-day exposure fallback. GPU metering and manual
    // photo EV override it when enabled. The shared day anchor keeps toggling
    // photo mode at the default lens continuous. Render-only.
    m_scene_exposure = Rendering::AutoExposureForElevation(sun_up_factor);

    // advance the wind-advected cloud scroll on the same tick-
    // derived deltaTime so the dome clouds + their cast shadow drift with the wind.
    advance_cloud_phase(deltaTime);
}

void RenderPipeline::set_season_tick(std::uint64_t tick) {
    m_worldClock.reset();
    //  season: store the authoritative sim tick; update_time_of_day
    // recomputes the season phase/declination/tint from it as a pure function.
    // One-way : this never feeds back into the sim and never touches
    // world_hash.
    m_seasonTick = tick;
    m_celestialTick = tick;
}

u32 RenderPipeline::water_caustics_texture() const {
    return m_water_pass ? m_water_pass->caustics_texture() : 0u;
}

Rhi::TextureSlice RenderPipeline::water_caustics_slice() const {
    return {m_render_registry,
            m_water_pass ? m_water_pass->caustics_handle() : Rhi::TextureHandle{}};
}

void RenderPipeline::set_time_of_day(float normalized_time) {
    m_timeOfDay = std::clamp(normalized_time, 0.0f, 1.0f);
    m_elapsedDayPhase = Rendering::NoonElapsedFromSolarTime(m_timeOfDay, m_renderClock);
}

void RenderPipeline::set_render_calendar(world::WorldCalendar calendar) {
    // Validate at this boundary too; rendering never silently repairs a calendar.
    const world::WorldClock checked(0, calendar);
    m_worldClock.reset();
    if (m_renderClock.calendar() != checked.calendar()) {
        m_renderClock = checked;
        m_elapsedDayPhase = Rendering::NoonElapsedFromSolarTime(m_timeOfDay, m_renderClock);
    }
}

void RenderPipeline::set_world_clock(const world::WorldClock& clock) {
    m_worldClock = clock;
    m_renderClock = clock;
    m_seasonTick = clock.tick();
    m_celestialTick = clock.tick();
    if (!m_timeOfDayHold) {
        if (m_dayLengthOverride) {
            const double phase = static_cast<double>(clock.tick() % m_dayLengthTicks) /
                                 static_cast<double>(m_dayLengthTicks);
            m_elapsedDayPhase = Rendering::WrapDayPhase(phase + 0.5);
            m_timeOfDay = Rendering::SolarTimeFromNoonElapsed(m_elapsedDayPhase, m_renderClock);
        } else {
            m_elapsedDayPhase = Rendering::WrapDayPhase(clock.day_phase(clock.tick()) + 0.5);
            m_timeOfDay = Rendering::TimeOfDayFromWorldClock(clock);
        }
    } else {
        m_elapsedDayPhase = Rendering::NoonElapsedFromSolarTime(m_timeOfDay, m_renderClock);
    }
    m_todTickDriven = true;
}

void RenderPipeline::set_time_of_day_tick(std::uint64_t sim_tick) {
    m_worldClock.reset();
    m_celestialTick = sim_tick;
    // Photo hold wins; later direct scenario pins retain frame-order precedence.
    if (!m_timeOfDayHold) {
        const auto day_ticks =
            m_dayLengthOverride ? m_dayLengthTicks : m_renderClock.calendar().dayLengthTicks;
        m_elapsedDayPhase =
            static_cast<double>(sim_tick % day_ticks) / static_cast<double>(day_ticks);
        m_timeOfDay = Rendering::SolarTimeFromNoonElapsed(m_elapsedDayPhase, m_renderClock);
    }
    m_todTickDriven = true;
}

void RenderPipeline::set_weather(WeatherType type, float intensity) {
    m_weather_type = type;
    m_weather_intensity = std::clamp(intensity, 0.0f, 1.0f);
    // A direct debug set_weather call overrides any prior sim-driven state.
    m_weather_state.driven = false;
}

void RenderPipeline::set_weather_state(const WeatherRenderState& state) {
    // SIM-DRIVEN path. Store the replicated state for the overlay +
    // wetness response. The overlay's zero-work gate keys on m_weather_type /
    // m_weather_intensity, so derive a representative type + intensity from the
    // sim state: precipitation drives Rain/Snow, an active storm escalates to
    // Storm, fog/overcast without precip is Fog; no precip + no fog == None (the
    // overlay short-circuits, exactly like a clear sky). One-way: nothing here
    // writes back into the sim.
    m_weather_state = state;
    m_weather_state.driven = true;
    m_weather_state.rain_intensity = std::clamp(state.rain_intensity, 0.0f, 1.0f);
    m_weather_state.snow_intensity = std::clamp(state.snow_intensity, 0.0f, 1.0f);
    m_weather_state.fog_density = std::clamp(state.fog_density, 0.0f, 1.0f);
    m_weather_state.storm_intensity = std::clamp(state.storm_intensity, 0.0f, 1.0f);
    m_weather_state.wetness = std::clamp(state.wetness, 0.0f, 1.0f);
    m_weather_state.wind_strength = std::clamp(state.wind_strength, 0.0f, 1.0f);

    const auto classification = ClassifyWeatherState(m_weather_state);
    m_weather_type = classification.type;
    m_weather_intensity = classification.intensity;
}

std::size_t RenderPipeline::live_precipitation_particle_count() const {
    return m_particle_pass ? m_particle_pass->live_precipitation_particle_count() : 0;
}

void RenderPipeline::set_cloud_state(const CloudRenderState& state) {
    // render-only. Store the coverage parameters; the wind scroll
    // offset is advanced internally (advance_cloud_phase) from the pushed wind
    // direction/strength so the field DRIFTS deterministically with the wind. The
    // caller's scroll_offset/sun_travel_dir are ignored — we own those — so a
    // caller need only set enabled/shadow_enabled/coverage/biome/plane/strength.
    // One-way: nothing here is read back into the sim or world_hash.
    const glm::vec2 preserved_offset = m_cloud_state.scroll_offset;
    m_cloud_state = state;
    m_cloud_state.scroll_offset = preserved_offset; // keep the accumulated drift
    m_cloud_state.coverage_amount = std::clamp(m_cloud_state.coverage_amount, 0.0f, 1.0f);
    m_cloud_state.biome_variation = std::clamp(m_cloud_state.biome_variation, -1.0f, 1.0f);
    m_cloud_state.shadow_strength = std::clamp(m_cloud_state.shadow_strength, 0.0f, 1.0f);
    if (m_cloud_state.plane_height < 1.0f) {
        m_cloud_state.plane_height = 900.0f;
    }
    // The sun travel direction the cast-shadow projection uses always mirrors the
    // current sun so the shadow stays consistent with the lit scene.
    m_cloud_state.sun_travel_dir = m_sun.direction;
}

void RenderPipeline::advance_cloud_phase(float deltaTime) {
    // Integrate live wind so changes in direction or strength keep the cloud
    // field continuous. Captures instead resolve a pure clock-derived offset,
    // independent of earlier renders. Shaders sample worldXZ + scroll_offset,
    // so subtract wind to move the dome and its cast shadow downwind.
    // Render-only: never hashed, never read back into the sim.
    if (!m_cloud_state.enabled) {
        return;
    }
    // Wind comes from the replicated weather render state (one-way bridge). A
    // gentle base drift so clouds still move when no wind has been pushed yet.
    glm::vec2 wind_xz(m_weather_state.wind_direction.x, m_weather_state.wind_direction.z);
    const float wind_len = glm::length(wind_xz);
    if (wind_len > 1e-4f) {
        wind_xz /= wind_len;
    } else {
        wind_xz = glm::vec2(1.0f, 0.0f);
    }
    // Metres-per-second the cloud sheet drifts at full wind strength. The cells
    // are ~1200 m, so ~60 m/s visibly shifts a cloud edge across a terrain ROI in
    // the few-second gate window while staying a believable high-altitude drift.
    constexpr float kCloudDriftMetersPerSec = 60.0f;
    const float speed = kCloudDriftMetersPerSec * std::max(0.12f, m_weather_state.wind_strength);
    if (const auto& seconds = Client::presentation_clock().capture_seconds()) {
        m_cloud_phase = static_cast<float>(*seconds);
        m_cloud_state.scroll_offset = -wind_xz * (m_cloud_phase * speed);
    } else {
        m_cloud_phase += deltaTime;
        m_cloud_state.scroll_offset -= wind_xz * speed * deltaTime;
    }
    m_cloud_state.sun_travel_dir = m_sun.direction;
}

void RenderPipeline::set_lightning_state(const LightningRenderState& state) {
    // render-only. Store the per-frame pulse + bolt polyline for the
    // LightingPass to inject. Clamp the pulse so the additive flash stays bounded;
    // truncate the bolt polyline to the GLSL uniform-array cap. One-way :
    // nothing here is read back into the sim or world_hash.
    m_lightning_state = state;
    m_lightning_state.pulse_intensity = std::max(0.0f, state.pulse_intensity);
    if (static_cast<int>(m_lightning_state.bolt_points_ndc.size()) > kMaxBoltSegmentPoints) {
        m_lightning_state.bolt_points_ndc.resize(kMaxBoltSegmentPoints);
    }
}

std::vector<glm::mat4> RenderPipeline::get_light_space_matrices(const Camera& camera) {
    ShadowMap& shadow_map = m_shadow_pass->shadow_map();
    if (!has_valid_shadow_cascade_splits(shadow_map)) {
        LUMINUMBRA_CORE_ERROR("Shadow cascade splits were not initialized; restoring defaults.");
        set_default_shadow_cascade_splits(shadow_map);
    }

    std::vector<glm::mat4> matrices;
    matrices.reserve(ShadowMap::CASCADE_COUNT);
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; i++) {
        float split_near = (i == 0) ? camera.GetNearPlane()
                                    : shadow_map.cascade_splits[static_cast<std::size_t>(i)];
        float split_far = shadow_map.cascade_splits[static_cast<std::size_t>(i + 1)];
        glm::mat4 proj = ReversedZPerspective(glm::radians(camera.Zoom),
                                              (float)m_screen_width / (float)m_screen_height,
                                              split_near,
                                              split_far);
        glm::mat4 view = camera.GetViewMatrix();
        // Eight fixed frustum corners; preserve the original accumulation order.
        const auto corners = PassGl::cascade_frustum_corners_world(proj, view);
        glm::vec3 center = glm::vec3(0.0f);
        for (const auto& v : corners)
            center += glm::vec3(v);
        center /= static_cast<float>(corners.size());
        // moon-shadows: the single shadow cascade follows whichever luminary is
        // ABOVE the horizon. By day the sun direction is used (unchanged). Once the
        // sun drops below the horizon its direction is degenerate (points up, would
        // build a useless below-ground shadow map), so we re-key the cascade onto
        // the MOON direction (overhead at midnight) — this is what lets moonlit
        // surfaces cast/receive real shadows at night. Switch on the sun's
        // elevation; m_moonLightDir is the anti-sun toward-light dir.
        const float sun_up = glm::dot(m_sun.direction, glm::vec3(0.0f, -1.0f, 0.0f));
        const glm::vec3 light_dir = (sun_up < 0.0f) ? m_moonLightDir : m_sun.direction;
        glm::mat4 light_view = glm::lookAt(center - light_dir, center, glm::vec3(0.0f, 1.0f, 0.0f));
        float minX = std::numeric_limits<float>::max(), maxX = std::numeric_limits<float>::lowest();
        float minY = std::numeric_limits<float>::max(), maxY = std::numeric_limits<float>::lowest();
        float minZ = std::numeric_limits<float>::max(), maxZ = std::numeric_limits<float>::lowest();
        for (const auto& v : corners) {
            const glm::vec4 trf = light_view * v;
            minX = std::min(minX, trf.x);
            maxX = std::max(maxX, trf.x);
            minY = std::min(minY, trf.y);
            maxY = std::max(maxY, trf.y);
            minZ = std::min(minZ, trf.z);
            maxZ = std::max(maxZ, trf.z);
        }
        constexpr float z_mult = 10.0f;
        minZ = (minZ < 0) ? minZ * z_mult : minZ / z_mult;
        maxZ = (maxZ < 0) ? maxZ / z_mult : maxZ * z_mult;
        // ShadowPass keeps the conventional [-1,1] orthographic clip convention.
        glm::mat4 light_proj = PassGl::shadow_projection_from_bounds(glm::vec3(minX, minY, minZ),
                                                                     glm::vec3(maxX, maxY, maxZ));
        matrices.push_back(light_proj * light_view);
    }
    return matrices;
}

} // namespace Luminumbra::Rendering
