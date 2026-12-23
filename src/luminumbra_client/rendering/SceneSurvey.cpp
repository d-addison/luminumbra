#include "SceneSurvey.h"

#include "Camera.h"
#include "CaptureManifestLive.h"
#include "CaptureVerdict.h"
#include "FrameScan.h"
#include "PixelIo.h"
#include "RenderPipeline.h"
#include "UploadBudget.h"
#include "WaterfallDetect.h"
#include "WaterfallWater.h"
#include "core/CaptureSizePolicy.h"
#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include "rhi/ReadPixels.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

using Systems::SHIELD_WorldSystem;

struct SurveyTarget {
    std::string label;
    glm::vec3 poi{0.0f}; // the feature to frame
    float back = 40.0f;  // horizontal stand-off (m); the camera is placed this far on the SUN side
    float up = 20.0f;    // height above the poi (m)
    float tod = 0.04f;
    bool eye_level = false; // grass: stand AT the poi at eye height and look across (sun behind)
    std::optional<std::size_t> waterfall_site;
    glm::vec3 downstream{0.0f};
};

// Central-difference terrain-gradient magnitude at (x,z): the "slope" (rise/run).
// Pure worldgen (valid before the region streams). >0.45 ~ a cliff/rock face.
float terrain_slope(SHIELD_WorldSystem& w, float x, float z, float step) {
    const float hx0 = w.GetTerrainHeightAt(x - step, z);
    const float hx1 = w.GetTerrainHeightAt(x + step, z);
    const float hz0 = w.GetTerrainHeightAt(x, z - step);
    const float hz1 = w.GetTerrainHeightAt(x, z + step);
    const float dx = (hx1 - hx0) / (2.0f * step);
    const float dz = (hz1 - hz0) / (2.0f * step);
    return std::sqrt(dx * dx + dz * dz);
}

// Generated water depth (m) at a waterfall crest; the survey prefers deep crests.
float WaterfallCrestDepth(SHIELD_WorldSystem& w, const WaterfallSite& site) {
    return std::max(0.0f,
                    w.WaterLevelAt(site.crest.x, site.crest.z) -
                        w.GetTerrainHeightAt(site.crest.x, site.crest.z));
}

// Record the framing INTENT for a POI (camera placed `back` m on the sun side, `up` m above,
// looking at it). The actual sun-aware camera is computed in the capture loop once the sun
// direction for this tod is known, so every face the camera sees is sun-lit.
SurveyTarget
frame_target(const std::string& label, glm::vec3 poi, float back, float up, float tod) {
    SurveyTarget t;
    t.label = label;
    t.poi = poi;
    t.back = back;
    t.up = up;
    t.tod = tod;
    return t;
}

} // namespace

bool AdvanceSurveyWater(world::GameSession& session, const glm::vec3& poi) {
    session.SetLocalPlayerSimulationPosition(poi, true);
    if (!session.SetHostSimulationAnchors(std::array{poi}))
        return false;
    for (int tick = 0; tick < kSurveyWaterTicks; ++tick) {
        if (session.TickSimulation(session.GetSimulationClock().fixed_dt()) != 1u ||
            session.GetRegionSchedulerFault())
            return false;
    }
    return true;
}

bool RunSceneSurvey(GLFWwindow* window,
                    world::GameSession& session,
                    RenderPipeline& pipeline,
                    Camera& camera,
                    const std::filesystem::path& out_dir,
                    const std::filesystem::path& materials_json,
                    const luminumbra::core::ResolvedGraphics& graphics,
                    bool wireframe,
                    CaptureVerdict* capture_verdict) {
    if (!WriteCaptureText(out_dir / "survey.json",
                          "{\"status\":\"failed\",\"capture_complete\":false,"
                          "\"reason\":\"survey_capture_incomplete\"}\n")) {
        LUMINUMBRA_CORE_ERROR("SceneSurvey: cannot initialize failure evidence");
        return false;
    }
    SHIELD_WorldSystem* w = session.GetWorldSystem();
    Systems::PhysicsSystem* phys = session.GetPhysicsSystem();
    if (w == nullptr || phys == nullptr) {
        LUMINUMBRA_CORE_ERROR("SceneSurvey: no world/physics");
        return false;
    }
    const glm::vec3 spawn(session.GetMetadata().spawnPoint);
    // Mid-angle sun (NOT near-zenith): a high sun grazes vertical rock/waterfall faces (they read
    // dark) AND has an ill-defined azimuth (so the sun-behind-camera framing degenerates). ~40deg
    // up gives a clear sun azimuth + actually lights the faces the camera is framed to see.
    constexpr float kDayTod = 0.14f;

    std::vector<SurveyTarget> targets;

    // --- WIDE DIAGNOSTIC SCAN: what does this world actually HAVE near spawn? -
    // Scan a ~5km box (step 64m), and SIMULTANEOUSLY pick the best of each scene
    // type: highest+steepest cell (rock/mountain), the most-vegetated biome cell
    // (grass), and the deepest standing water (lake). Log a biome + elevation +
    // water summary so a barren (e.g. all-sand) spawn is OBVIOUS in the report.
    const bool has_biomes = w->biomes_enabled();
    std::array<int, 256> biome_hist{};
    float elev_min = 1e9f, elev_max = -1e9f;
    int water_cells = 0;
    float best_rock = -1.0f;
    glm::vec3 best_rock_pos = spawn; // score = slope * elevation
    float best_grass_h = 0.0f;
    glm::vec3 best_grass_pos = spawn;
    bool grass_found = false;
    int best_grass_biome = -1;
    float best_lake_depth = 0.0f;
    glm::vec3 best_lake_pos(0.0f);
    bool lake_found = false;

    constexpr int kHalf = 40;      // 40 cells each way
    constexpr float kStep = 64.0f; // -> ~5.1 km box
    for (int dz = -kHalf; dz <= kHalf; ++dz) {
        for (int dx = -kHalf; dx <= kHalf; ++dx) {
            const float x = spawn.x + static_cast<float>(dx) * kStep;
            const float z = spawn.z + static_cast<float>(dz) * kStep;
            const float h = w->GetTerrainHeightAt(x, z);
            elev_min = std::min(elev_min, h);
            elev_max = std::max(elev_max, h);
            const float wl = w->WaterLevelAt(x, z);
            if (wl > h + 0.3f) {
                ++water_cells;
                const float depth = wl - h;
                if (depth > best_lake_depth) {
                    best_lake_depth = depth;
                    best_lake_pos = glm::vec3(x, wl, z);
                    lake_found = true;
                }
                continue; // underwater cell is not rock/grass
            }
            const float slope = terrain_slope(*w, x, z, 8.0f);
            // ROCK: steep AND high (mountain faces carry Stone; dunes are steep but low).
            const float rock_score = slope * std::max(0.0f, h);
            if (rock_score > best_rock) {
                best_rock = rock_score;
                best_rock_pos = glm::vec3(x, h, z);
            }
            // GRASS: flattish, above water, in a VEGETATED biome (highest veg density wins).
            if (h > 1.0f && slope < 0.18f) {
                float veg = 0.0f;
                int bid = -1;
                if (has_biomes) {
                    bid = static_cast<int>(w->BiomeIdAt(x, z));
                    if (bid >= 0 && bid < 256) {
                        ++biome_hist[static_cast<std::size_t>(bid)];
                    }
                    veg = w->biome_table().vegetation_for(static_cast<Luminumbra::u8>(bid)).density;
                }
                // Prefer the most-vegetated flat cell; fall back to any flat cell.
                const float score = veg * 10.0f + 1.0f;
                if (score > best_grass_h) {
                    best_grass_h = score;
                    best_grass_pos = glm::vec3(x, h, z);
                    grass_found = true;
                    best_grass_biome = bid;
                }
            }
        }
    }
    {
        std::string top_biomes;
        for (int i = 0; i < 256; ++i)
            if (biome_hist[static_cast<std::size_t>(i)] > 0)
                top_biomes += " " + std::to_string(i) + ":" +
                              std::to_string(biome_hist[static_cast<std::size_t>(i)]);
        LUMINUMBRA_CORE_INFO("SceneSurvey world scan: elev [{:.0f}..{:.0f}], water_cells={}, "
                             "biomes_enabled={}, biome_hist={}",
                             elev_min,
                             elev_max,
                             water_cells,
                             has_biomes,
                             top_biomes);
    }

    // --- WATERFALLS (framed from downstream, looking UP at the crest, daytime) -
    {
        const auto& sites = pipeline.waterfall_sites();
        const auto selected = SelectSurveyWaterfalls(
            sites, [&](const WaterfallSite& site) { return WaterfallCrestDepth(*w, site); });
        for (std::size_t rank = 0; rank < selected.count; ++rank) {
            const auto site_index = selected.indices[rank];
            const auto& site = sites[site_index];
            const glm::vec3 look = (site.crest + site.foot) * 0.5f;
            auto t = frame_target("waterfall_" + std::to_string(rank),
                                  look,
                                  16.0f + site.drop_height * 1.1f,
                                  site.drop_height * 0.45f + 4.0f,
                                  kDayTod);
            t.waterfall_site = site_index;
            t.downstream = SurveyWaterfallDownstream(site);
            targets.push_back(t);
            LUMINUMBRA_CORE_INFO(
                "SceneSurvey waterfall {}: drop {:.1f}m at ({:.0f},{:.0f}) lake_outlet={}",
                rank,
                site.drop_height,
                site.crest.x,
                site.crest.z,
                site.lake_outlet);
        }
        if (selected.count == 0) {
            LUMINUMBRA_CORE_INFO("SceneSurvey: NO baked waterfall sites in this world");
        }
    }

    // --- ROCK / CLIFF (steepest high cell) -----------------------------------
    targets.push_back(frame_target("cliff_rock", best_rock_pos, 55.0f, 30.0f, kDayTod));
    LUMINUMBRA_CORE_INFO("SceneSurvey rock: score {:.1f} at ({:.0f},{:.0f}) h={:.0f}",
                         best_rock,
                         best_rock_pos.x,
                         best_rock_pos.z,
                         best_rock_pos.y);

    // --- GRASS FIELD (most-vegetated flat cell; eye-level, look across) -------
    {
        SurveyTarget t;
        t.label = "grass_field";
        t.poi = best_grass_pos;
        t.up = 2.2f;
        t.tod = kDayTod;
        t.eye_level = true;
        targets.push_back(t);
        LUMINUMBRA_CORE_INFO("SceneSurvey grass: biome {} at ({:.0f},{:.0f}) found={}",
                             best_grass_biome,
                             best_grass_pos.x,
                             best_grass_pos.z,
                             grass_found);
    }

    // --- LAKE / WATER (deepest standing water) -------------------------------
    if (lake_found) {
        targets.push_back(frame_target("water_body", best_lake_pos, 42.0f, 14.0f, kDayTod));
        LUMINUMBRA_CORE_INFO("SceneSurvey lake: depth {:.1f}m at ({:.0f},{:.0f})",
                             best_lake_depth,
                             best_lake_pos.x,
                             best_lake_pos.z);
    } else {
        LUMINUMBRA_CORE_INFO("SceneSurvey: NO standing water found near spawn");
    }

    // --- Capture each target -------------------------------------------------
    int fbw = 0, fbh = 0;
    glfwGetFramebufferSize(window, &fbw, &fbh);
    std::size_t pixel_bytes = 0;
    if (!CapturePixelBytes(fbw, fbh, 3, pixel_bytes))
        return false;
    nlohmann::json index = nlohmann::json::array();

    for (const SurveyTarget& t : targets) {
        // Set tod first so this capture's sun direction is current. Terrain and grass
        // use the sun side; waterfalls use the downstream side to expose the falling face.
        // u_sunDirection points the way light travels; toward-sun = -that.
        pipeline.set_time_of_day(t.tod);
        glm::vec3 toward_sun = -pipeline.sun_direction();
        glm::vec3 ts_xz(toward_sun.x, 0.0f, toward_sun.z);
        const float ts_len = glm::length(ts_xz);
        ts_xz = (ts_len > 1e-3f) ? ts_xz / ts_len : glm::vec3(1.0f, 0.0f, 0.0f);

        glm::vec3 cam;
        glm::vec3 look;
        if (t.eye_level) {
            // Stand AT the field at eye height; look ACROSS it in the sun-travel direction
            // (sun behind), gently down so the carpet fills the lower frame.
            cam = t.poi + glm::vec3(0.0f, t.up, 0.0f);
            look = cam - ts_xz * 30.0f - glm::vec3(0.0f, 5.0f, 0.0f);
        } else {
            if (t.waterfall_site) {
                cam = t.poi + t.downstream * t.back + glm::vec3(0.0f, t.up, 0.0f);
            } else {
                cam = t.poi + ts_xz * t.back + glm::vec3(0.0f, t.up, 0.0f);
            }
            const float ground = w->GetTerrainHeightAt(cam.x, cam.z);
            cam.y = std::max(cam.y, ground + 2.5f);
            look = t.poi;
        }
        glm::vec3 dir = look - cam;
        const float dlen = glm::length(dir);
        dir = (dlen > 1e-3f) ? dir / dlen : glm::vec3(1.0f, 0.0f, 0.0f);
        camera.Position = cam;
        camera.Yaw = glm::degrees(std::atan2(dir.z, dir.x));
        camera.Pitch = glm::degrees(std::asin(glm::clamp(dir.y, -1.0f, 1.0f)));
        camera.updateCameraVectors();

        const Luminumbra::Vec3 anchor(cam);
        // Stream the new region in (the chunks here are not loaded yet).
        w->update(session.GetRegistry(), anchor, phys);
        if (!w->EnsureSurfaceReadyNear(anchor, phys, 12, 4)) {
            LUMINUMBRA_CORE_ERROR("SceneSurvey '{}': surface preparation refused", t.label);
            return false;
        }
        w->wait_for_streaming_jobs();
        const auto& feature =
            t.waterfall_site ? pipeline.waterfall_sites()[*t.waterfall_site].crest : t.poi;
        if (!AdvanceSurveyWater(session, feature)) {
            LUMINUMBRA_CORE_ERROR("SceneSurvey '{}': water simulation did not advance", t.label);
            return false;
        }
        w->wait_for_streaming_jobs();
        // Presentation retries must not change the amount of water evolution.
        for (int i = 0; i < 130; ++i) {
            w->update(session.GetRegistry(), anchor, phys, false);
            pipeline.render_frame(session.GetRegistry(), *w, camera, 1.0f / 60.0f, wireframe);
        }
        if (!settle_uploads(
                [&] {
                    const auto& pending = pipeline.get_last_mesh_upload_stats();
                    return std::pair{pending.terrain_uploads_deferred +
                                         pending.water_uploads_deferred +
                                         pending.asset_uploads_deferred,
                                     pending.terrain_budget.adopted + pending.water_budget.adopted +
                                         pending.asset_budget.adopted};
                },
                [&] {
                    // Adoption retries preserve the selected sun and cloud phase.
                    pipeline.render_frame(session.GetRegistry(),
                                          *w,
                                          camera,
                                          0.0f,
                                          wireframe,
                                          UploadPresentation::Settled);
                })) {
            LUMINUMBRA_CORE_ERROR("SceneSurvey '{}': render uploads did not settle", t.label);
            return false;
        }
        // Recheck each target after rendering: never scan or read an uncalibrated verdict frame.
        if (capture_verdict) {
            using namespace Luminumbra::Client::ScenarioHarness;
            glfwGetFramebufferSize(window, &fbw, &fbh);
            const auto size = JudgeCaptureSize({kCapturePinnedWidth, kCapturePinnedHeight},
                                               {fbw, fbh},
                                               {static_cast<int>(pipeline.internal_width()),
                                                static_cast<int>(pipeline.internal_height())},
                                               {static_cast<int>(pipeline.screen_width()),
                                                static_cast<int>(pipeline.screen_height())});
            if (!size.accepted) {
                LUMINUMBRA_CORE_ERROR("Capture refused: {}", size.detail);
                capture_verdict->mark_unmeasured(size.detail);
                return false;
            }
        }

        const auto depth = [&](const glm::vec3& point) -> nlohmann::json {
            if (const auto cell = LiveWaterCellAt(*w, point))
                return cell->depth_mm;
            return nullptr;
        };
        nlohmann::json water = {{"session_ticks", kSurveyWaterTicks}, {"depth_mm", depth(feature)}};
        LUMINUMBRA_CORE_INFO("SceneSurvey '{}' after {} ticks: local depth_mm={} (null = no grid)",
                             t.label,
                             kSurveyWaterTicks,
                             water.at("depth_mm").dump());
        if (t.waterfall_site) {
            const auto site_index = *t.waterfall_site;
            const auto& site = pipeline.waterfall_sites()[site_index];
            const auto diagnostic = pipeline.waterfall_sheet_diagnostic(site_index);
            const float bed_y = w->GetTerrainHeightAt(site.crest.x, site.crest.z);
            const bool crest_grid = w->debug_water_grid_at(site.crest.x, site.crest.z);
            const auto flags =
                ClassifyWaterfallSheet(diagnostic.top_y,
                                       bed_y,
                                       diagnostic.live_factor,
                                       diagnostic.sheet_draws,
                                       crest_grid,
                                       w->live_water_surface_at(site.crest.x, site.crest.z));
            // Draw counts require no GPU readback. Pixel coverage would require
            // an attribution capture/query, so it is deliberately unavailable here.
            const nlohmann::json waterfall = {
                {"poi", t.label},
                {"site_index", site_index},
                {"crest", {site.crest.x, site.crest.y, site.crest.z}},
                {"foot", {site.foot.x, site.foot.y, site.foot.z}},
                {"sheet_draws", diagnostic.sheet_draws},
                {"frame_sheet_draws", diagnostic.frame_sheet_draws},
                {"live_factor", diagnostic.live_factor},
                {"crest_grid", crest_grid},
                {"top_y", diagnostic.top_y},
                {"foot_y", diagnostic.foot_y},
                {"bed_y", bed_y},
                {"flags", static_cast<std::uint32_t>(flags)},
                {"generated_depth_m", WaterfallCrestDepth(*w, site)},
                {"finite_hydrology", session.FiniteHydrologyEnabled()},
                {"session_ticked", true},
                {"upstream_mm", depth(site.crest - 8.0f * t.downstream)},
                {"foot_mm", depth(site.foot)},
                {"downstream_mm", depth(site.foot + 8.0f * t.downstream)}};
            water.update(waterfall);
            LUMINUMBRA_CORE_INFO("SceneSurveyWaterfall {}", water.dump());
        }

        // The image and scan share a capture stem and one joint completion verdict.
        const bool captured = WithCaptureManifest(
            out_dir / (t.label + ".ppm"),
            ObserveCaptureManifest(session, pipeline, fbw, fbh, graphics, wireframe, false),
            [&] {
                const FrameScanReport rep = ScanFrame(pipeline, fbw, fbh, materials_json);
                if (!rep.ok)
                    return false;

                std::vector<unsigned char> px(pixel_bytes);
                const Rhi::Extent output{static_cast<u32>(fbw), static_cast<u32>(fbh)};
                if (!Rhi::read_pixels(Rhi::WindowBackBuffer{output},
                                      {0, 0, output},
                                      Rhi::PixelFormat::RGB8,
                                      px) ||
                    !WritePixelBufferPpm(out_dir / (t.label + ".ppm"), fbw, fbh, px) ||
                    !WriteFrameScanReport(rep, out_dir / (t.label + ".json")))
                    return false;
                if (capture_verdict) {
                    const auto health = AnalyzeFrameHealth(fbw, fbh, px);
                    if (!health.ok) {
                        capture_verdict->mark_unmeasured("frame health readback invalid");
                        return false;
                    }
                    const auto& clouds = pipeline.get_cloud_state();
                    CaptureVerdictFrame metrics{
                        .simulation_tick = session.GetSimulationTickCount(),
                        .sun_elevation_degrees = glm::degrees(pipeline.get_sun_elevation_rad()),
                        .moon_illumination = pipeline.get_moon_illumination(),
                        .cloud_coverage = clouds.enabled ? clouds.coverage_amount : 0.0,
                        .mean_display_luma = health.mean_luminance * 255.0,
                        .frame_health = health.verdict,
                        .defects = health.defects};
                    metrics.set_rendered_weather(pipeline.get_weather_state(),
                                                 pipeline.get_weather_type(),
                                                 pipeline.get_weather_intensity(),
                                                 pipeline.live_precipitation_particle_count());
                    if (!capture_verdict->append(metrics)) {
                        return false;
                    }
                }
                return true;
            });
        if (!captured)
            return false;

        LUMINUMBRA_CORE_INFO(
            "SceneSurvey captured '{}' cam=({:.0f},{:.0f},{:.0f}) yaw={:.0f} pitch={:.0f}",
            t.label,
            cam.x,
            cam.y,
            cam.z,
            camera.Yaw,
            camera.Pitch);
        index.push_back({{"label", t.label},
                         {"cam", {cam.x, cam.y, cam.z}},
                         {"poi", {t.poi.x, t.poi.y, t.poi.z}},
                         {"yaw", camera.Yaw},
                         {"pitch", camera.Pitch},
                         {"tod", t.tod},
                         {"water", water},
                         {"ppm", t.label + ".ppm"},
                         {"scan", t.label + ".json"}});
    }

    if (!WriteCaptureText(out_dir / "survey.json", index.dump(2) + "\n")) {
        // Retain failure evidence if a late flush/close truncated the index.
        if (!WriteCaptureText(out_dir / "survey.json",
                              "{\"status\":\"failed\",\"capture_complete\":false}\n"))
            LUMINUMBRA_CORE_ERROR("SceneSurvey: failed to retain index failure evidence");
        return false;
    }
    LUMINUMBRA_CORE_INFO(
        "SceneSurvey: wrote {} POI captures -> {}", targets.size(), out_dir.string());
    return true;
}

} // namespace Luminumbra::Rendering
