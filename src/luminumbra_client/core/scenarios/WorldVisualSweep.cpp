#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include <glad/glad.h>

#include "core/Log.h"
#include "core/RuntimeScenarioHarness.h"
#include "core/scenarios/ScenarioCommon.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h" //  species base_color -> creature tint
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/InstinctComponents.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/ecs/EntitySnapshot.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/CreatureProcgen.h" //  genome -> body-proportion build
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/WorldStreamingState.h"
#include "rendering/Camera.h"
#include "rendering/LightningBolt.h"
#include "rendering/SkyBandMetrics.h"
#include "rendering/SkyDeckMetrics.h"
#include "rendering/TemporalSweep.h"
#include "rendering/WaterVisibility.h"
#include "rendering/passes/FoliagePass.h"
#include "rendering/passes/ParticlePass.h"
// lockstep transport seam (engine-generic; ILockstepTransport +
// LoopbackTransport + LockstepSession). Named SendFrame/TryReceiveFrame to dodge
// the <windows.h> SendMessage macro (see LockstepSession.h note).
#include "luminumbra_common/net/LockstepSession.h"
//  (AU1): atmosphere audio telemetry. The harness sweeps the replicated
// weather/wind state through the REAL EnvironmentalAudioSystem atmosphere model +
// the AudioPropagationSystem ambience bed and emits the AtmosphereAudio artifact.
// Client-side dressing only -- no world_hash, no visual-gate dependency.
#include "audio/AudioPropagationSystem.h"
#include "audio/EnvironmentalAudioSystem.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <system_error>

namespace Luminumbra::Client::ScenarioHarness {

// --- world_visual_sweep ---------------------------------
namespace {

using SweepTimeOfDay = Luminumbra::Rendering::WorldSweepTime;
using SweepAngle = Luminumbra::Rendering::WorldSweepAngle;

struct SweepCell {
    std::string file; // relative path under artifact_dir
    std::string tod;
    std::string angle;
    std::string weather;
    std::string season;
    std::string feature; // intended feature for this cell
    bool storm = false;
    bool pitched_up = false;   // up-pitched -> clouds should be visible
    bool pitched_down = false; // down-pitched daytime -> foliage should render
    bool water_aimed = false;
    bool daytime = false; // dawn/noon/dusk (not night)
    // Measured signals (filled at capture time).
    bool produced = false;
    bool non_black = false;
    double mean_luminance = 0.0;
    std::uint64_t foliage_draws = 0;
    std::uint64_t foliage_instances = 0;
    std::uint64_t particle_draws = 0;
    std::uint64_t particles_drawn = 0;
    std::uint64_t water_draws = 0;
    std::uint64_t water_indices_drawn = 0;
    bool lightning_active = false;
    double cloud_coverage = 0.0;
    Luminumbra::Rendering::SkyDeckMetrics deck;
    Luminumbra::Rendering::HorizonRowStepMetrics horizon_step;
    Luminumbra::Rendering::AuroraColumnMetrics aurora_step;
    bool bright_band_eligible = false;
    std::uint64_t water_like_pixels = 0;
    double water_like_ratio = 0.0;
    std::uint64_t visible_water_pixels = 0;
    bool water_mask_valid = false;
    std::string water_mask_file;
    std::string attribution_directory;
    bool attribution_complete = false;
    double cloud_phase = 0.0;
};

// Whole-frame mean luminance + a water-like pixel count (teal/blue, the same
// loose predicate AnalyzeScreenshotPixels uses) for the manifest.
void MeasureSweepFrame(const std::vector<unsigned char>& pixels,
                       int width,
                       int height,
                       double& out_mean_luminance,
                       bool& out_non_black,
                       std::uint64_t& out_water_pixels,
                       double& out_water_ratio) {
    out_mean_luminance = 0.0;
    out_non_black = false;
    out_water_pixels = 0;
    out_water_ratio = 0.0;
    if (width <= 0 || height <= 0 ||
        static_cast<std::size_t>(width) > pixels.size() / static_cast<std::size_t>(height) / 3u) {
        return;
    }
    const std::size_t total = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    double sum_lum = 0.0;
    std::uint64_t non_black_px = 0;
    std::uint64_t water_px = 0;
    for (std::size_t i = 0; i < total; ++i) {
        const unsigned char r = pixels[i * 3u + 0u];
        const unsigned char g = pixels[i * 3u + 1u];
        const unsigned char b = pixels[i * 3u + 2u];
        const double lum = PixelLuminance(r, g, b);
        sum_lum += lum;
        if (r > 6 || g > 6 || b > 6) {
            ++non_black_px;
        }
        // Loose water-like: blue/teal dominant, not sky-bright-white.
        if (b > 40 && b >= r && g >= r && (g + b) > (2 * static_cast<int>(r) + 20)) {
            ++water_px;
        }
    }
    out_mean_luminance = sum_lum / static_cast<double>(total);
    // Non-black if at least 2% of pixels carry signal (guards a stuck black frame).
    out_non_black = (static_cast<double>(non_black_px) / static_cast<double>(total)) > 0.02;
    out_water_pixels = water_px;
    out_water_ratio = static_cast<double>(water_px) / static_cast<double>(total);
}

bool WriteSweepWaterMask(const std::filesystem::path& path,
                         const Luminumbra::Rendering::WaterVisibilityMask& mask) {
    if (!mask.valid()) {
        return false;
    }
    // At most kMaxPixels RGB triples, checked by mask.valid().
    std::vector<unsigned char> rgb(mask.pixels.size() * 3u);
    for (std::size_t i = 0; i < mask.pixels.size(); ++i) {
        std::fill_n(rgb.begin() + static_cast<std::ptrdiff_t>(i * 3u), 3, mask.pixels[i]);
    }
    return WritePixelBufferPpm(path, mask.width, mask.height, rgb);
}

// Builds the per-chunk foliage scatter over the visible live ring (mirrors the
// foliage_visual_smoke build path) so the down-pitched daytime cells SHOW
// ground foliage. Returns the chunk-scatter set the FoliagePass rebuilds from.
std::vector<Luminumbra::Rendering::FoliagePass::ChunkScatter>
BuildSweepFoliageScatter(Luminumbra::Systems::SHIELD_WorldSystem* world_system) {
    std::vector<Luminumbra::Rendering::FoliagePass::ChunkScatter> chunk_scatter;
    if (world_system == nullptr) {
        return chunk_scatter;
    }
    const auto& renderable = world_system->get_renderable_chunks();
    chunk_scatter.reserve(renderable.size());
    for (const Luminumbra::Chunk* chunk : renderable) {
        if (chunk == nullptr) {
            continue;
        }
        const Luminumbra::IVec3 c = chunk->get_coords();
        const float origin_x = static_cast<float>(c.x * Luminumbra::CHUNK_SIZE_X);
        const float origin_z = static_cast<float>(c.z * Luminumbra::CHUNK_SIZE_Z);
        const float center_x = origin_x + Luminumbra::CHUNK_SIZE_X * 0.5f;
        const float center_z = origin_z + Luminumbra::CHUNK_SIZE_Z * 0.5f;
        const float surf_h = world_system->GetTerrainHeightAt(center_x, center_z);
        const float chunk_y0 = static_cast<float>(c.y * Luminumbra::CHUNK_SIZE_Y);
        if (surf_h < chunk_y0 || surf_h >= chunk_y0 + Luminumbra::CHUNK_SIZE_Y) {
            continue;
        }
        const Luminumbra::u8 biome_id = world_system->BiomeIdAt(center_x, center_z);
        const float density = world_system->biomes_enabled()
                                  ? world_system->biome_table().vegetation_for(biome_id).density
                                  : 0.3f;
        Luminumbra::Rendering::FoliagePass::ChunkScatter cs;
        cs.chunk_xz = glm::ivec2(c.x, c.z);
        cs.origin = glm::vec3(origin_x, 0.0f, origin_z);
        cs.extent_m = static_cast<float>(Luminumbra::CHUNK_SIZE_X);
        cs.biome_id = biome_id;
        cs.density = density;
        chunk_scatter.push_back(cs);
    }
    return chunk_scatter;
}

} // namespace

bool RunWorldVisualSweep(const WorldVisualSweepDeps& deps) {
    using namespace Luminumbra::Rendering;

    if (deps.game_session == nullptr || deps.pipeline == nullptr || deps.camera == nullptr ||
        !deps.render_and_read || deps.readiness_timeout_seconds <= 0) {
        LUMINUMBRA_CORE_ERROR("world_visual_sweep: missing dependencies.");
        return false;
    }

    auto* game_session = deps.game_session;
    auto* pipeline = deps.pipeline;
    auto* camera = deps.camera;
    auto* world_system = game_session->GetWorldSystem();
    if (world_system == nullptr) {
        LUMINUMBRA_CORE_ERROR("world_visual_sweep: no world system.");
        return false;
    }

    const std::filesystem::path sweep_dir = deps.artifact_dir / "sweep";
    std::error_code ec;
    std::filesystem::create_directories(sweep_dir, ec);

    // The scenario is already an explicit capture opt-in. Preserve a caller's
    // coverage mode; never enable the camera-region guard bypass for attribution.
    struct CoverageScope {
        RenderPipeline* pipeline;
        bool enabled;
        bool bypass;
        ~CoverageScope() {
            pipeline->set_terrain_coverage_diagnostics_enabled(enabled, bypass);
        }
    };
    const auto previous_coverage = pipeline->terrain_coverage_diagnostics();
    const bool previous_bypass =
        previous_coverage.contains("far") && previous_coverage["far"].is_object() &&
        previous_coverage["far"].value("camera_region_guard_bypassed", false);
    const CoverageScope coverage_scope{
        pipeline, previous_coverage.value("enabled", false), previous_bypass};
    pipeline->set_terrain_coverage_diagnostics_enabled(true);

    // Fixed audit land pose for issue #873. Do not reselect it as terrain or
    // vegetation scoring evolves: yaw000/yaw240 must compare the same sightlines.
    const Luminumbra::Vec3 anchor(168.0f, 10.0505952835083f, -40.0f);

    // Resolve a local open patch and sample the sight lines from a dedicated
    // water eye. GPU evidence below validates actual resident geometry as well.
    const auto water_target = FindWaterVisibilityTarget(
        glm::vec3(anchor), Luminumbra::SEA_LEVEL, [world_system](float x, float z) {
            return world_system->GetTerrainHeightAt(x, z);
        });
    if (!water_target.found) {
        LUMINUMBRA_CORE_ERROR("world_visual_sweep: no unobstructed local water target.");
        return false;
    }
    struct WaterCaptureScope {
        RenderPipeline* pipeline;
        ~WaterCaptureScope() {
            pipeline->set_water_visibility_capture_enabled(false);
        }
    } water_capture_scope{pipeline};

    // --- foliage scatter (drives the down-daytime cells) -------------------
    bool foliage_ready = false;
    FoliagePass* foliage = pipeline->foliage();
    if (foliage != nullptr) {
        foliage->set_enabled(true);
        foliage_ready = foliage->load_scatter_set(
            deps.root_dir / "data/common/foliage/scatter_set.json",
            world_system->biomes_enabled() ? &world_system->biome_table() : nullptr,
            world_system->get_seed(),
            glm::vec2(game_session->GetMetadata().spawnPoint.x,
                      game_session->GetMetadata().spawnPoint.z));
        //  (defect 1): tighten the fade so foliage is a
        // NEAR-FIELD ground cover only. The old (60,120) ring let distant cards sit
        // out near the horizon, where a card's tip can poke ABOVE the terrain
        // silhouette and render as a green firefly against the sky/storm dome. A
        // (28,58) ring keeps the scatter dense underfoot (defect 2) while removing
        // the far floaters entirely -- combined with the denser candidate budget,
        // the near ground reads as real grass cover.
        foliage->set_fade_distances(28.0f, 58.0f);
        foliage->set_wind(glm::vec2(3.0f, 1.5f));
    }
    FoliageScatterContext foliage_ctx{world_system};
    std::vector<FoliagePass::ChunkScatter> chunk_scatter;

    // --- rain emitter -----------------------------------------------------
    ParticlePass* particles = pipeline->particles();

    // --- matrix dimensions -------------------------------------------------
    constexpr std::array<SweepTimeOfDay, 4> tods = {{
        {"dawn", 0.17f},
        {"noon", 0.0f},
        {"dusk", 0.25f},
        {"night", 0.5f},
    }};
    constexpr std::array<SweepAngle, 6> angles = {{
        {"yaw000", 0.0f, 0.0f, false, "horizon_vista"},
        {"yaw120", 120.0f, 0.0f, false, "horizon_vista"},
        {"yaw240", 240.0f, 0.0f, false, "horizon_vista"},
        {"down35", 45.0f, -35.0f, false, "ground_foliage"},
        {"up25", 200.0f, 25.0f, false, "sky_clouds"},
        {"water", 0.0f, 0.0f, true, "water_shore"},
    }};
    constexpr std::array<const char*, 2> weathers = {{"clear", "storm"}};

    // Keep the legacy source pins intact and enforce adapter parity at compile time.
    static_assert(tods == kWorldSweepTimes);
    static_assert(angles == kWorldSweepAngles);
    static_assert(std::string_view(weathers[0]) == kWorldSweepWeather[0] &&
                  std::string_view(weathers[1]) == kWorldSweepWeather[1]);

    struct SeasonPin {
        const char* label;
        std::uint64_t tick;
    };
    std::vector<SeasonPin> seasons = {{"summer", SeasonSweepTick(0)}};
    if (deps.include_winter) {
        seasons.push_back({"winter", SeasonSweepTick(1)});
    }

    std::vector<SweepCell> cells;

    // Apply the camera framing for an angle at the anchor.
    const auto apply_angle = [&](const SweepAngle& a) {
        pipeline->set_water_visibility_capture_enabled(a.aim_at_water);
        if (a.aim_at_water && water_target.found) {
            camera->Position = water_target.eye;
            camera->Zoom = 70.0f;
            AimCameraAt(camera, water_target.focus);
        } else {
            camera->Position = anchor;
            camera->Yaw = a.yaw_degrees;
            camera->Pitch = a.pitch_degrees;
            camera->Zoom = 75.0f;
            camera->updateCameraVectors();
        }
    };

    // Settle + capture one cell.
    std::vector<unsigned char> pixels;
    int fb_w = 0, fb_h = 0;
    const auto render_settled = [&](int settle_frames,
                                    const std::filesystem::path& attribution_dir) -> bool {
        bool ok = true;
        for (int i = 0; i < settle_frames; ++i) {
            // Rebuild foliage instances around the live camera each settle frame
            // so the scatter is fresh for the framing.
            //  (defect 1): foliage is GROUND cover -- it
            // must never appear in an UP-pitched (sky) shot. When the camera looks
            // up, rebuild from an EMPTY scatter set so the live instance set is
            // cleared (no stale cards from the previous down/horizon cell linger to
            // render as green specks against the sky/storm dome). The down + horizon
            // cells still get the full dense scatter.
            if (foliage != nullptr && foliage_ready) {
                static const std::vector<Luminumbra::Rendering::FoliagePass::ChunkScatter>
                    kEmptyScatter;
                const bool looking_up = WorldSweepClearsFoliage(camera->Pitch);
                const auto& scatter_for_cell = looking_up ? kEmptyScatter : chunk_scatter;
                foliage->rebuild_instances(
                    scatter_for_cell,
                    &FoliageSurfaceQuery,
                    &foliage_ctx,
                    camera->Position,
                    Luminumbra::Rendering::FoliagePass::Preparation::Complete);
            }
            ok = deps.render_and_read(pixels,
                                      fb_w,
                                      fb_h,
                                      false,
                                      i + 1 == settle_frames ? attribution_dir
                                                             : std::filesystem::path{});
            if (!ok) {
                break;
            }
        }
        return ok;
    };

    // One-time WARMUP: stream the land anchor's ring to readiness + warm the
    // sky LUT so per-cell settle can stay small. The dedicated water eye and
    // checked patch stay inside this ring; every cell reuses its geometry.
    pipeline->set_time_of_day(0.0f);
    camera->Position = anchor;
    AimCameraAt(camera, water_target.focus);
    const auto readiness_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(deps.readiness_timeout_seconds);
    int warmup_frames = 0;
    bool streaming_ready = false;
    std::size_t water_indices_drawn = 0;
    while (!streaming_ready && std::chrono::steady_clock::now() < readiness_deadline) {
        if (!deps.render_and_read(pixels, fb_w, fb_h, true, std::filesystem::path())) {
            LUMINUMBRA_CORE_ERROR("world_visual_sweep: warmup render failed.");
            return false;
        }
        ++warmup_frames;
        // 625 columns cover the 176 m legacy far-terrain inner clip in every
        // direction. This diagnostic runs only in the deadline-bounded warmup.
        const auto coverage = world_system->get_camera_local_coverage_stats(anchor, 12);
        const auto near_coverage = world_system->get_camera_local_coverage_stats(anchor, 3);
        const bool terrain_ready =
            warmup_frames >= 28 && coverage.near_field_renderable &&
            coverage.ready_surface_chunks == coverage.expected_surface_chunks &&
            coverage.pending_lod_chunks == 0 && near_coverage.expected_surface_chunks > 0 &&
            near_coverage.lod_counts[0] == near_coverage.expected_surface_chunks;
        if (terrain_ready) {
            // The warmup faces the local water target. Require submitted water,
            // rather than counting unrelated water still resident near spawn.
            const auto& stats = pipeline->get_last_render_pass_stats();
            water_indices_drawn = stats.water_indices_drawn;
            streaming_ready = stats.water_draws > 0 && water_indices_drawn > 0;
        }
    }
    if (!streaming_ready) {
        LUMINUMBRA_CORE_ERROR("world_visual_sweep: anchor residency timed out (water indices={}).",
                              water_indices_drawn);
        return false;
    }
    // Validate the selected terrain patch against the actual depth-tested draw,
    // with a fixed three-frame budget. Refuse instead of falling back to sky hue.
    camera->Position = water_target.eye;
    camera->Zoom = 70.0f;
    AimCameraAt(camera, water_target.focus);
    pipeline->set_water_visibility_capture_enabled(true);
    const bool target_rendered = render_settled(3, {});
    const bool target_mask_written = WriteSweepWaterMask(
        sweep_dir / "water-target-validation.water-mask.ppm", pipeline->water_visibility_mask());
    if (!target_rendered || !target_mask_written ||
        pipeline->water_visibility_mask().visible_pixels_in_target() == 0) {
        LUMINUMBRA_CORE_ERROR(
            "world_visual_sweep: verified water target has no visible water or capture failed "
            "(eye={},{},{} focus={},{},{} mask_written={}).",
            water_target.eye.x,
            water_target.eye.y,
            water_target.eye.z,
            water_target.focus.x,
            water_target.focus.y,
            water_target.focus.z,
            target_mask_written);
        return false;
    }
    // Residency may have changed completely since spawn. Build scatter from the
    // settled anchor's chunks, then reuse it throughout the fixed-anchor matrix.
    chunk_scatter = BuildSweepFoliageScatter(world_system);

    // Drive the renderer state for a weather condition, returning whether
    // lightning is active + cloud coverage so the manifest can record them.
    const auto apply_weather = [&](bool storm, double phase, bool& lightning, double& cloud_cov) {
        lightning = false;
        cloud_cov = 0.0;
        WeatherRenderState wstate;
        CloudRenderState cstate;
        LightningRenderState lstate; // default inactive
        // Each cell starts with an empty particle pool, so its frame statistics
        // describe this cell's rain rather than surviving drops from earlier views.
        if (particles != nullptr) {
            particles->clear_emitters();
        }
        if (storm) {
            wstate.driven = true;
            wstate.rain_intensity = 1.0f;
            wstate.storm_intensity = 0.9f;
            wstate.wetness = 1.0f;
            wstate.fog_density = 0.16f;
            wstate.wind_direction = glm::vec3(1.0f, 0.0f, 0.3f);
            wstate.wind_strength = 0.7f;
            cstate.enabled = true;
            cstate.shadow_enabled = true;
            cstate.coverage_amount = 0.85f;
            cstate.plane_height = 900.0f;
            cstate.shadow_strength = 0.6f;
            cstate.scroll_offset = glm::vec2(static_cast<float>(phase) * 22.0f, 0.0f);
            cloud_cov = cstate.coverage_amount;

            // Rain particles at the camera, with the same fill time in every cell.
            if (particles != nullptr) {
                particles->add_emitter(deps.root_dir / "data/common/particles/precip_rain.json",
                                       glm::vec3(camera->Position));
                particles->set_wind(glm::vec3(4.0f, 0.0f, 1.0f));
            }
            // Keep one strike fixed in the world across every yaw and pitch.
            // Only its true projection may enter or leave the viewport.
            lstate.active = true;
            lstate.pulse_intensity = 0.42f;
            lstate.bolt_width_ndc = 0.010f;
            lstate.bolt_glow_ndc = 0.034f;
            const glm::vec3 strike_xz = glm::vec3(anchor) + glm::vec3(150.0f, 0.0f, 0.0f);
            const float ground_y = world_system->GetTerrainHeightAt(strike_xz.x, strike_xz.z);
            const auto bolt =
                BuildLightningBolt(strike_xz.x, ground_y, strike_xz.z, 0.9f, 0x5A5A1357ull);
            const int proj_w = std::max(1, fb_w);
            const int proj_h = std::max(1, fb_h);
            const glm::mat4 viewproj =
                camera->GetProjectionMatrix(proj_w, proj_h) * camera->GetViewMatrix();
            const auto projected = ProjectLightningBolt(bolt, viewproj, lstate.pulse_intensity);
            const auto margin =
                LiveBoltViewMargin(lstate.bolt_width_ndc,
                                   lstate.bolt_glow_ndc,
                                   static_cast<float>(proj_w) / static_cast<float>(proj_h));
            auto composed =
                ComposeLiveStrikes(std::span(&projected, 1), kMaxBoltSegmentPoints, margin);
            lstate.bolt_points_ndc = std::move(composed.points);
            lstate.flashes = composed.flashes;
            lstate.ground_ndc = projected.strike_ndc;
            const bool ground_on_screen = !IsLiveBoltPenUp(projected.strike_ndc) &&
                                          std::abs(projected.strike_ndc.x) <= 1.0f &&
                                          std::abs(projected.strike_ndc.y) <= 1.0f;
            lstate.ground_flash = ground_on_screen ? 0.30f : 0.0f;
            lightning = true;
        } else {
            // Clear: overlay off, rain off, but a FAIR-WEATHER cloud deck that
            // still casts soft drifting shadows on the terrain (user: "make sure
            // clouds cast shadows" — clouds cast shadows in clear weather too, not
            // only storms). Lighter coverage + softer strength than the storm deck.
            cstate.enabled = true;
            cstate.shadow_enabled = true;
            cstate.coverage_amount = 0.50f;
            cstate.plane_height = 1100.0f;
            cstate.shadow_strength = 0.75f; // pronounced cast shadows (bolder look)
            cstate.scroll_offset = glm::vec2(static_cast<float>(phase) * 14.0f, 0.0f);
            cloud_cov = cstate.coverage_amount;
            // Clear cells also reset the rain wind.
            if (particles != nullptr) {
                particles->set_wind(glm::vec3(0.0f));
            }
        }
        pipeline->set_weather_state(wstate);
        pipeline->set_cloud_state(cstate);
        pipeline->set_lightning_state(lstate);
    };

    // --- run the matrix ----------------------------------------------------
    double phase_clock = 0.0;
    for (const SeasonPin& season : seasons) {
        pipeline->set_season_tick(season.tick);
        for (const SweepTimeOfDay& tod : tods) {
            const bool daytime = (tod.time_of_day != 0.5f);
            for (std::size_t wi = 0; wi < weathers.size(); ++wi) {
                const bool storm = (std::string(weathers[wi]) == "storm");
                for (const SweepAngle& a : angles) {
                    pipeline->set_time_of_day(tod.time_of_day);
                    apply_angle(a);
                    phase_clock += 0.25;
                    bool lightning = false;
                    double cloud_cov = 0.0;
                    apply_weather(storm, phase_clock, lightning, cloud_cov);

                    // Settle so the lazy sky-view LUT catches up at the new sun pin
                    // and (storm) the rain particles accumulate, then capture. The
                    // world geometry is already streamed by the warmup, so this stays
                    // small. Storm cells settle a touch longer for the particle fill.
                    const int settle = WorldSweepStillSettleFrames(storm);
                    // Reuse the audited land framing, time and weather phase;
                    // attribution is part of the last settled frame, never a rerender.
                    const bool dusk_attribution =
                        tod.time_of_day == 0.25f &&
                        (a.yaw_degrees == 0.0f || a.yaw_degrees == 240.0f) && !a.aim_at_water;
                    const std::string attribution_directory =
                        dusk_attribution ? std::string("sweep/") + season.label + "__" + tod.label +
                                               "__" + a.label + "__" + weathers[wi] + ".attribution"
                                         : std::string{};
                    const bool ok =
                        render_settled(settle,
                                       dusk_attribution ? deps.artifact_dir / attribution_directory
                                                        : std::filesystem::path{});

                    SweepCell cell;
                    cell.attribution_directory = attribution_directory;
                    cell.attribution_complete = dusk_attribution && ok;
                    cell.cloud_phase = phase_clock;
                    cell.tod = tod.label;
                    cell.angle = a.label;
                    cell.weather = weathers[wi];
                    cell.season = season.label;
                    cell.feature = a.feature;
                    cell.storm = storm;
                    cell.pitched_up = (std::string(a.label) == "up25");
                    cell.pitched_down = (std::string(a.label) == "down35");
                    cell.water_aimed = a.aim_at_water;
                    cell.daytime = daytime;
                    cell.lightning_active = lightning;
                    cell.cloud_coverage = cloud_cov;

                    std::ostringstream fname;
                    fname << "sweep/" << season.label << "__" << tod.label << "__" << a.label
                          << "__" << weathers[wi] << ".ppm";
                    cell.file = fname.str();

                    if (ok && fb_w > 0 && fb_h > 0) {
                        const RenderPipeline::RenderPassFrameStats& stats =
                            pipeline->get_last_render_pass_stats();
                        cell.foliage_draws = stats.foliage_draws;
                        cell.foliage_instances = stats.foliage_instances_drawn;
                        cell.particle_draws = stats.particle_draws;
                        cell.particles_drawn = stats.particles_drawn;
                        cell.water_draws = stats.water_draws;
                        cell.water_indices_drawn = stats.water_indices_drawn;
                        MeasureSweepFrame(pixels,
                                          fb_w,
                                          fb_h,
                                          cell.mean_luminance,
                                          cell.non_black,
                                          cell.water_like_pixels,
                                          cell.water_like_ratio);
                        cell.deck = MeasureSkyDeck(
                            pixels, fb_w, fb_h, cell.storm, cell.angle, cell.cloud_coverage);
                        const bool level = cell.angle == "yaw120" || cell.angle == "yaw240";
                        cell.bright_band_eligible = cell.cloud_coverage >= kSkyDeckMinCloudCoverage;
                        if (level &&
                            (cell.tod == "night" || cell.storm || cell.bright_band_eligible)) {
                            cell.horizon_step =
                                MeasureHorizonRowStep(pixels, fb_w, fb_h, fb_h * 0.5);
                        }
                        if (cell.tod == "night" && !cell.storm &&
                            cell.cloud_coverage < kSkyBandClearCloudCoverageMax &&
                            (level || cell.angle == "up25")) {
                            cell.aurora_step = MeasureAuroraColumnSteps(pixels, fb_w, fb_h);
                        }
                        const auto write_water_mask = [&] {
                            const auto& mask = pipeline->water_visibility_mask();
                            cell.visible_water_pixels = mask.visible_pixels_in_target();
                            cell.water_mask_file = cell.file + ".water-mask.ppm";
                            cell.water_mask_valid =
                                WriteSweepWaterMask(deps.artifact_dir / cell.water_mask_file, mask);
                        };
                        const auto capture_path = deps.artifact_dir / cell.file;
                        cell.produced = pipeline->with_diagnostic_capture(
                            capture_path,
                            [&] {
                                auto input = pipeline->diagnostic_capture_manifest();
                                input.simulation_tick = deps.game_session->GetSimulationTickCount();
                                input.world_seed = deps.game_session->GetMetadata().seed;
                                input.asset_hash = {deps.game_session->PresetContentHash(),
                                                    "session_preset_content_identity_unavailable"};
                                input.asset_hash_scope =
                                    "terrain_preset_and_resolved_dependency_content_identity";
                                return input;
                            },
                            [&] {
                                if (cell.water_aimed) {
                                    write_water_mask();
                                }
                                return WritePixelBufferPpm(capture_path, fb_w, fb_h, pixels);
                            });
                    }
                    pipeline->end_diagnostic_capture();
                    cells.push_back(std::move(cell));
                }
            }
        }
    }

    // --- presence assertions + manifest ------------------------------------
    // The gate guards PRODUCTION + PRESENCE; real visual quality is judged by the
    // orchestrator from the montages. Required, per the matrix design:
    //   * every expected cell PPM produced + non-black,
    //   * foliage_draws > 0 in the down-pitched DAYTIME cells,
    //   * particle_draws > 0 AND lightning active in the STORM cells,
    //   * cloud coverage > 0 in the up-pitched STORM cells,
    //   * depth-tested water pixels in the target region of every water-aimed cell,
    //   * sky-deck metrics judged for produced storm cells at selected angles and coverage.
    std::vector<std::string> failures;
    std::size_t produced = 0, non_black = 0;
    for (const SweepCell& c : cells) {
        if (c.produced) {
            ++produced;
        } else {
            failures.push_back("missing:" + c.file);
        }
        if (!c.attribution_directory.empty() && !c.attribution_complete) {
            failures.push_back("missing_attribution:" + c.file);
        }
        if (c.non_black) {
            ++non_black;
        } else if (c.produced) {
            failures.push_back("black:" + c.file);
        }
        if (c.pitched_down && c.daytime && !c.storm && c.foliage_draws == 0) {
            failures.push_back("no_foliage:" + c.file);
        }
        if (c.storm && c.particle_draws == 0) {
            failures.push_back("no_rain:" + c.file);
        }
        if (c.storm && !c.lightning_active) {
            failures.push_back("no_lightning:" + c.file);
        }
        if (c.pitched_up && c.storm && c.cloud_coverage <= 0.0) {
            failures.push_back("no_clouds:" + c.file);
        }
        if (c.water_aimed && c.visible_water_pixels == 0) {
            failures.push_back("no_water:" + c.file);
        }
        if (c.water_aimed && !c.water_mask_valid) {
            failures.push_back("missing_water_mask:" + c.file);
        }
        if (c.water_aimed && (c.water_draws == 0 || c.water_indices_drawn == 0)) {
            failures.push_back("no_water_geometry:" + c.file);
        }
        if (c.deck.streaks()) {
            failures.push_back("sky_deck_streaks:" + c.file);
        }
        if (c.deck.flat()) {
            failures.push_back("sky_deck_flat:" + c.file);
        }
        if (c.produced && c.horizon_step.hard_step()) {
            failures.push_back("horizon_row_step:" + c.file);
        }
        if (c.produced && c.bright_band_eligible && c.horizon_step.bright_band()) {
            failures.push_back("horizon_bright_band:" + c.file);
        }
        if (c.produced && c.aurora_step.panel_steps()) {
            failures.push_back("aurora_panel_steps:" + c.file);
        }
        if (c.produced && SkyDeckMissed(c.deck, c.storm, c.angle, c.cloud_coverage)) {
            failures.push_back("sky_deck_unjudged:" + c.file);
        }
    }

    nlohmann::json manifest;
    manifest["schema"] = "luminumbra.world_visual_sweep.v1";
    manifest["generated_by"] = "world_visual_sweep";
    manifest["world_preset"] = "archipelago";
    manifest["anchor"] = Vec3ToJson(anchor);
    manifest["horizon_fov_degrees"] = 75.0f;
    manifest["horizon_pitch_degrees"] = 0.0f;
    manifest["water_target_found"] = water_target.found;
    manifest["water_eye"] = Vec3ToJson(water_target.eye);
    manifest["water_focus"] = Vec3ToJson(water_target.focus);
    manifest["water_target_region"] = "central_half_each_axis";
    manifest["warmup_water_indices_drawn"] = water_indices_drawn;
    manifest["foliage_scatter_loaded"] = foliage_ready;
    manifest["matrix"] = {
        {"seasons", static_cast<int>(seasons.size())},
        {"times_of_day", static_cast<int>(tods.size())},
        {"angles", static_cast<int>(angles.size())},
        {"weather", static_cast<int>(weathers.size())},
    };
    manifest["expected_cell_count"] = static_cast<int>(cells.size());
    manifest["produced_cell_count"] = static_cast<int>(produced);
    manifest["non_black_cell_count"] = static_cast<int>(non_black);
    nlohmann::json cells_json = nlohmann::json::array();
    for (const SweepCell& c : cells) {
        cells_json.push_back({
            {"file", c.file},
            {"attribution_directory", c.attribution_directory},
            {"attribution_complete", c.attribution_complete},
            {"cloud_phase", c.cloud_phase},
            {"season", c.season},
            {"tod", c.tod},
            {"angle", c.angle},
            {"weather", c.weather},
            {"feature", c.feature},
            {"produced", c.produced},
            {"non_black", c.non_black},
            {"mean_luminance", c.mean_luminance},
            {"foliage_draws", c.foliage_draws},
            {"foliage_instances", c.foliage_instances},
            {"particle_draws", c.particle_draws},
            {"particles_drawn", c.particles_drawn},
            {"water_draws", c.water_draws},
            {"water_indices_drawn", c.water_indices_drawn},
            {"lightning_active", c.lightning_active},
            {"cloud_coverage", c.cloud_coverage},
            {"horizon_row_step_excess",
             c.horizon_step.judged ? nlohmann::json(c.horizon_step.worst_step_excess)
                                   : nlohmann::json(nullptr)},
            {"horizon_bright_band_excess",
             c.horizon_step.judged && c.bright_band_eligible
                 ? nlohmann::json(c.horizon_step.bright_band_excess)
                 : nlohmann::json(nullptr)},
            {"aurora_column_step_excess",
             c.aurora_step.judged ? nlohmann::json(c.aurora_step.worst_step_excess)
                                  : nlohmann::json(nullptr)},
            {"aurora_worst_column_fraction",
             c.aurora_step.judged ? nlohmann::json(c.aurora_step.worst_column_fraction)
                                  : nlohmann::json(nullptr)},
            {"deck_judged", c.deck.judged},
            {"deck_low_aniso",
             c.deck.judged && c.deck.horizon ? nlohmann::json(c.deck.low_aniso)
                                             : nlohmann::json(nullptr)},
            {"deck_high_cv",
             c.deck.judged ? nlohmann::json(c.deck.high_cv) : nlohmann::json(nullptr)},
            {"water_like_pixels", c.water_like_pixels},
            {"water_like_ratio", c.water_like_ratio},
            {"visible_water_pixels", c.visible_water_pixels},
            {"water_mask_valid", c.water_mask_valid},
            {"water_mask_file", c.water_mask_file},
            {"pitched_down", c.pitched_down},
            {"pitched_up", c.pitched_up},
            {"water_aimed", c.water_aimed},
            {"daytime", c.daytime},
            {"storm", c.storm},
        });
    }
    manifest["cells"] = cells_json;
    manifest["failures"] = failures;
    const bool passed = failures.empty() && produced == cells.size();
    manifest["passed"] = passed;

    const bool manifest_written = WriteCaptureText(
        deps.artifact_dir / "world-visual-sweep-manifest.json", manifest.dump(2) + "\n");

    LUMINUMBRA_CORE_INFO(
        "world_visual_sweep: {} cells, {} produced, {} non-black, {} failures (passed={})",
        cells.size(),
        produced,
        non_black,
        failures.size(),
        passed);
    return passed && manifest_written;
}

} // namespace Luminumbra::Client::ScenarioHarness
