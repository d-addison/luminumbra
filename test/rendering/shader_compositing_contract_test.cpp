#include <gtest/gtest.h>

#include "luminumbra_client/app/GroundCoverHull.h"
#include "luminumbra_client/core/scenarios/ScenarioCommon.h"
#include "luminumbra_client/rendering/SurfaceWeatherFrame.h"
#include "luminumbra_client/rendering/TerrainAnchor.h"
#include "luminumbra_client/rendering/WeatherOverlayModel.h"
#include "luminumbra_client/rendering/WeatherRenderBridge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

std::string ReadShader(const std::filesystem::path& relative_path) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / relative_path);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

void ExpectContains(const std::string& source, const std::string& fragment) {
    EXPECT_NE(source.find(fragment), std::string::npos) << "missing shader contract: " << fragment;
}

std::size_t CountOccurrences(const std::string& source, const std::string& fragment) {
    std::size_t count = 0;
    for (auto pos = source.find(fragment); pos != std::string::npos;
         pos = source.find(fragment, pos + fragment.size())) {
        ++count;
    }
    return count;
}

// Returns the shipping variant: drops each `#ifdef LUMIN_DIAG_IDS` and
// `#ifdef LUMIN_DIAG_CONTRIBUTIONS` branch and keeps its `#else` branch, so opt-in
// diagnostic duplicates are not counted. Nested conditionals stay with their block.
std::string WithoutDiagnosticVariant(const std::string& source) {
    std::istringstream lines(source);
    std::string line;
    std::string shipping;
    bool diagnostic = false;
    std::size_t depth = 0;
    while (std::getline(lines, line)) {
        if (depth == 0 &&
            (line == "#ifdef LUMIN_DIAG_IDS" || line == "#ifdef LUMIN_DIAG_CONTRIBUTIONS")) {
            depth = 1;
            diagnostic = true;
            continue;
        }
        if (depth > 0 && line.rfind("#if", 0) == 0) {
            ++depth;
        } else if (depth == 1 && line == "#else") {
            diagnostic = false;
            continue;
        } else if (depth > 0 && line.rfind("#endif", 0) == 0) {
            --depth;
            if (depth == 0) {
                diagnostic = false;
                continue;
            }
        }
        if (!diagnostic) {
            shipping += line;
            shipping += '\n';
        }
    }
    return shipping;
}

// Shadow orchestration must delegate only live terrain/glass to ShadowPass.
// Reject owner references and types, class-qualified access and submission/draw calls,
// independent of whitespace. Replay flags and replay-preservation helpers are allowed.
// The retired legacy renderer's compatibility owner is FarLodSystem.
bool HasFarSubmissionAccess(const std::string& source) {
    static const std::regex forbidden(
        R"(\b(m_far_world|m_farlod)\b|)"
        R"(\b(FarWorldRenderer|FarLodSystem)\b|)"
        R"(\b(far_world_renderer|legacy_far_compatibility|submit_ladder|SubmitSelectedFarWorld|DrawFarVolumeGpu|DrawOwnedFarDrawRecords|DrawOwnedPooledTileRecord)\s*\()");
    return std::regex_search(source, forbidden);
}

// Returns the brace-delimited body that follows the first occurrence of `signature`, or an empty
// string when the signature is absent. The sources this is used on must not contain braces inside
// comments or string literals.
std::string ExtractBlock(const std::string& source, const std::string& signature) {
    const std::size_t signature_pos = source.find(signature);
    if (signature_pos == std::string::npos)
        return {};
    const std::size_t open = source.find('{', signature_pos);
    if (open == std::string::npos)
        return {};
    int depth = 0;
    for (std::size_t i = open; i < source.size(); ++i) {
        if (source[i] == '{') {
            ++depth;
        } else if (source[i] == '}' && --depth == 0) {
            return source.substr(open, i - open + 1);
        }
    }
    return {};
}

TEST(RenderClockContract, FramePathsReuseTheValidatedCalendar) {
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto header = ReadShader("src/luminumbra_client/rendering/RenderPipeline.h");
    ExpectContains(header, "world::WorldClock m_renderClock;");
    const auto update = ExtractBlock(pipeline, "void RenderPipeline::update_time_of_day(");
    ASSERT_FALSE(update.empty());
    ExpectContains(update, "get_lunar_period_ticks()");
    const auto period = ExtractBlock(header, "std::uint64_t get_lunar_period_ticks() const");
    ExpectContains(period, "return m_renderClock.lunar_period_ticks();");
    EXPECT_EQ(period.find("world::WorldClock"), std::string::npos);
    ExpectContains(update, "SolarTimeFromNoonElapsed(m_elapsedDayPhase, m_renderClock)");
    EXPECT_EQ(update.find("world::WorldClock"), std::string::npos);
    for (const char* signature : {"void RenderPipeline::set_time_of_day(",
                                  "void RenderPipeline::set_time_of_day_tick(",
                                  "void RenderPipeline::set_world_clock("}) {
        const auto body = ExtractBlock(pipeline, signature);
        ASSERT_FALSE(body.empty());
        EXPECT_EQ(body.find("world::WorldClock"), std::string::npos);
        EXPECT_EQ(body.find(", m_renderClock.calendar())"), std::string::npos)
            << "calendar conversion would select a validating overload";
    }
    const auto model = ReadShader("src/luminumbra_client/rendering/TimeOfDayModel.h");
    for (const char* signature :
         {"inline double SolarPhaseFromElapsed(double phase, const world::WorldClock& clock)",
          "inline double ElapsedPhaseFromSolar(double solarPhase, const world::WorldClock& clock)",
          "inline float SolarTimeFromNoonElapsed(double phase, const world::WorldClock& clock)",
          "inline double NoonElapsedFromSolarTime(double phase, const world::WorldClock& clock)"}) {
        const auto body = ExtractBlock(model, signature);
        ASSERT_FALSE(body.empty());
        EXPECT_EQ(body.find("world::WorldClock"), std::string::npos);
        EXPECT_EQ(body.find(", calendar)"), std::string::npos);
    }
    const auto adoption = ExtractBlock(pipeline, "void RenderPipeline::set_render_calendar(");
    ExpectContains(adoption, "const world::WorldClock checked(0, calendar);");
    ExpectContains(adoption, "m_renderClock = checked;");
    ExpectContains(ExtractBlock(pipeline, "void RenderPipeline::set_world_clock("),
                   "m_renderClock = clock;");
}

TEST(ShaderCompositingContract, WaterSamplesTheResolvedSceneAtFarDepth) {
    const std::string source = ReadShader("res/shaders/water.frag");
    ASSERT_FALSE(source.empty());

    ExpectContains(source, "bool has_opaque_depth(float depth)");
    ExpectContains(source, "background_has_opaque_depth = has_opaque_depth");
    ExpectContains(source, "refracted_color = texture(u_opaque_scene_color, refraction_uv).rgb");
    ExpectContains(source, "background_has_opaque_depth ? u_sky_color : resolved_background_color");
    ExpectContains(source, "if (!has_opaque_depth(mid_depth))");
    EXPECT_EQ(source.find("refraction_depth"), std::string::npos);
}

TEST(GroundCoverContract, CoarseRocksKeepClosedHullsAndBushesKeepLeavesAtEveryDistance) {
    const auto source = ReadShader("src/luminumbra_client/app/ProcgenPalettes.cpp");
    const auto rocks = ExtractBlock(source, "void BuildProcgenRockPalette(");
    const auto bushes = ExtractBlock(source, "void BuildProcgenBushPalette(");
    ASSERT_FALSE(rocks.empty());
    ASSERT_FALSE(bushes.empty());
    ExpectContains(bushes, "rp.register_procgen_mesh(base, mesh(0));");
    for (int lod = 1; lod <= 3; ++lod) {
        const auto call = "rp.register_procgen_mesh(base + \".lod" + std::to_string(lod) + "\", ";
        ExpectContains(
            rocks, call + "BuildGroundCoverMesh(lo, hi, " + (lod == 3 ? "true" : "false") + "));");
        ExpectContains(bushes, call + "mesh(" + std::to_string(lod) + "));");
    }
    ExpectContains(bushes, "rp.register_procgen_mesh(base, mesh(0));");
    ExpectContains(bushes, "rp.share_leaf_texture(base);");
    EXPECT_EQ(rocks.find("Billboard"), std::string::npos);
    EXPECT_EQ(bushes.find("BuildGroundCover"), std::string::npos);
    const auto upload = ExtractBlock(source, "BuildGroundCoverMesh(");
    ExpectContains(upload, "BuildGroundCoverHull(lo, hi, farthest)");
    ExpectContains(upload, "f < hull.faceCount");
    ExpectContains(upload, "face.positions[0], face.normal");
    ExpectContains(upload, "face.positions[1], face.normal");
    ExpectContains(upload, "face.positions[2], face.normal");
    ExpectContains(upload, "MeshLoader::CreateFromArrays(vertices, indices)");
}

TEST(TerrainAnchorContract, EditedAirRetiresDressingAndRefillRestoresItWithoutDirtyBitDependence) {
    using Luminumbra::Rendering::EditedTerrainRemovesAnchor;
    Luminumbra::Chunk chunk({-2, -1, 3});
    constexpr std::size_t volume = 17u * 17u * 17u;
    chunk.sdf_data.assign(volume, 2.0f);
    const glm::vec3 position(-31.75f, -15.5f, 48.75f);
    EXPECT_FALSE(EditedTerrainRemovesAnchor(nullptr, position));
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, position));
    chunk.mark_voxel_data_dirty();
    EXPECT_TRUE(EditedTerrainRemovesAnchor(&chunk, position));
    chunk.clear_voxel_data_dirty();
    EXPECT_TRUE(EditedTerrainRemovesAnchor(&chunk, position));
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), -2.0f);
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, position));
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), 0.5f);
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, position));
}

TEST(TerrainAnchorContract, TrilinearSupportUsesThePaddedXyzLatticeAtChunkEdges) {
    using Luminumbra::Rendering::EditedTerrainRemovesAnchor;
    Luminumbra::Chunk chunk({0, 0, 0});
    chunk.sdf_data.assign(17u * 17u * 17u, -1.0f);
    chunk.mark_voxel_data_dirty();
    // Only corner (16,16,16) is air: an exact edge-adjacent probe must use
    // its padded neighbour and the fractional weights, not the nearest voxel.
    chunk.sdf_data[16u + 16u * 17u + 16u * 17u * 17u] = 3.0f;
    EXPECT_TRUE(EditedTerrainRemovesAnchor(&chunk, {15.9f, 15.9f, 15.9f}));
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, {15.1f, 15.1f, 15.1f}));
}

TEST(TerrainAnchorContract, MissingPartialNonfiniteAndOutsideSupportRemainUnknown) {
    using Luminumbra::Rendering::EditedTerrainRemovesAnchor;
    Luminumbra::Chunk chunk({0, 0, 0});
    chunk.mark_voxel_data_dirty();
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, {0, 0, 0}));
    chunk.sdf_data.assign(17u * 17u * 17u - 1u, 2.0f);
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, {0, 0, 0}));
    chunk.sdf_data.push_back(2.0f);
    EXPECT_TRUE(EditedTerrainRemovesAnchor(&chunk, {0, 0, 0}));
    for (const auto& position : {glm::vec3(-0.01f, 0, 0),
                                 glm::vec3(16, 0, 0),
                                 glm::vec3(0, 16, 0),
                                 glm::vec3(0, 0, 16),
                                 glm::vec3(std::numeric_limits<float>::infinity(), 0, 0),
                                 glm::vec3(0, std::numeric_limits<float>::quiet_NaN(), 0)}) {
        EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, position));
    }
    for (const float invalid :
         {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
        chunk.sdf_data[0] = invalid;
        EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, {0.5f, 0.5f, 0.5f}));
    }
    chunk.sdf_data[0] = 2.0f;
    chunk.sdf_data.push_back(2.0f);
    EXPECT_FALSE(EditedTerrainRemovesAnchor(&chunk, {0, 0, 0}));
}

TEST(TerrainAnchorContract, AnchorChunkCoordsFloorNegativesAndRefuseUnpackable) {
    using Luminumbra::Rendering::AnchorChunkCoords;
    glm::ivec3 coords{7, 7, 7};
    ASSERT_TRUE(AnchorChunkCoords({-0.5f, 15.9f, 16.0f}, coords));
    EXPECT_EQ(coords, glm::ivec3(-1, 0, 1));
    coords = glm::ivec3(7);
    EXPECT_FALSE(AnchorChunkCoords({std::numeric_limits<float>::quiet_NaN(), 0, 0}, coords));
    EXPECT_FALSE(AnchorChunkCoords({0, std::numeric_limits<float>::infinity(), 0}, coords));
    const float beyond = static_cast<float>(Luminumbra::Chunk::kPackedMaxXz + 1) * 16.0f;
    EXPECT_FALSE(AnchorChunkCoords({beyond, 0, 0}, coords));
}

TEST(TerrainAnchorContract, StaticPropsResolveEachAnchorChunkOncePerFrame) {
    const auto draw = ReadShader("src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    // The per-prop path reads the per-frame slot; the streamed-chunk lookup sits
    // behind the slot's resolved flag and references are released after the loop.
    EXPECT_EQ(draw.find("TerrainRemovesAnchor(*ctx.world_system"), std::string::npos);
    ExpectContains(draw, "if (!slot.resolved) {");
    ExpectContains(draw, "ctx.world_system->find_streamed_chunk(slot.coords)");
    ExpectContains(draw, "m_anchorChunks[index].chunk.reset();");
}

void ExpectClosedGroundCoverHull(const Luminumbra::Client::App::GroundCoverHull& hull,
                                 const glm::vec3& lo,
                                 const glm::vec3& hi) {
    ASSERT_GT(hull.faceCount, 0u);
    ASSERT_LE(hull.faceCount, hull.faces.size());
    std::vector<glm::vec3> positions;
    std::map<std::pair<std::size_t, std::size_t>, std::pair<int, int>> edges;
    for (std::size_t f = 0; f < hull.faceCount; ++f) {
        std::array<std::size_t, 3> welded{};
        for (std::size_t v = 0; v < welded.size(); ++v) {
            const auto& position = hull.faces[f].positions[v];
            auto found = std::find(positions.begin(), positions.end(), position);
            welded[v] = static_cast<std::size_t>(found - positions.begin());
            if (found == positions.end()) {
                positions.push_back(position);
            }
        }
        for (std::size_t v = 0; v < welded.size(); ++v) {
            const auto a = welded[v];
            const auto b = welded[(v + 1) % welded.size()];
            ASSERT_NE(a, b);
            auto& edge = edges[std::minmax(a, b)];
            ++edge.first;
            edge.second += a < b ? 1 : -1;
        }
    }
    for (const auto& [edge, uses] : edges) {
        SCOPED_TRACE(::testing::Message() << "edge " << edge.first << "-" << edge.second);
        EXPECT_EQ(uses.first, 2);
        EXPECT_EQ(uses.second, 0);
    }
    glm::vec3 center(0.0f);
    glm::vec3 actualLo = positions.front(), actualHi = positions.front();
    for (const auto& position : positions) {
        center += position;
        actualLo = glm::min(actualLo, position);
        actualHi = glm::max(actualHi, position);
    }
    center /= static_cast<float>(positions.size());
    EXPECT_EQ(actualLo, lo);
    EXPECT_EQ(actualHi, hi);
    for (std::size_t f = 0; f < hull.faceCount; ++f) {
        const auto& face = hull.faces[f];
        const glm::vec3 cross = glm::cross(face.positions[1] - face.positions[0],
                                           face.positions[2] - face.positions[0]);
        ASSERT_GT(glm::length(cross), 0.0f);
        EXPECT_GT(glm::dot(cross, face.positions[0] - center), 0.0f);
        EXPECT_NEAR(glm::length(face.normal), 1.0f, 1e-5f);
        EXPECT_GT(glm::dot(glm::normalize(cross), face.normal), 0.99999f);
        EXPECT_TRUE(std::isfinite(face.normal.x));
        EXPECT_TRUE(std::isfinite(face.normal.y));
        EXPECT_TRUE(std::isfinite(face.normal.z));
    }
}

TEST(GroundCoverContract, CoarseHullGeometryIsClosedOutwardAndReducesTheFarthestBudget) {
    using Luminumbra::Client::App::BuildGroundCoverHull;
    // Rock-like tall bounds and bush-like wide bounds, including translated and small props.
    const std::array<std::pair<glm::vec3, glm::vec3>, 4> bounds = {
        {{{-1, -2, -1}, {1, 2, 1}},
         {{-2, -0.2f, -3}, {2, 0.8f, 3}},
         {{3, 1, -5}, {5, 2, -2}},
         {{-0.01f, -0.01f, -0.01f}, {0.01f, 0.01f, 0.01f}}}};
    for (const auto& [lo, hi] : bounds) {
        SCOPED_TRACE(::testing::Message() << "bounds " << lo.x << "," << lo.y << "," << lo.z);
        const auto lod2 = BuildGroundCoverHull(lo, hi, false);
        const auto lod3 = BuildGroundCoverHull(lo, hi, true);
        EXPECT_EQ(lod2.faceCount, 8u);
        EXPECT_LE(lod3.faceCount, 4u);
        EXPECT_LT(lod3.faceCount, lod2.faceCount);
        ExpectClosedGroundCoverHull(lod2, lo, hi);
        ExpectClosedGroundCoverHull(lod3, lo, hi);
    }
}

TEST(GroundCoverContract, DegenerateCoarseHullFacesKeepFiniteFallbackNormals) {
    using Luminumbra::Client::App::BuildGroundCoverHull;
    for (bool farthest : {false, true}) {
        const auto hull = BuildGroundCoverHull(glm::vec3(0), glm::vec3(0), farthest);
        for (std::size_t f = 0; f < hull.faceCount; ++f) {
            EXPECT_EQ(hull.faces[f].normal, glm::vec3(0, 1, 0));
        }
    }
}

TEST(GroundCoverContract, GrassHasSeparatedCurvedBladesAndClutterHasCutoutCorners) {
    const auto source = ReadShader("res/shaders/foliage.frag");
    const auto blade = ExtractBlock(source, "float bladeDistance(");
    ExpectContains(blade, "float t = clamp(p.y / height, 0.0, 1.0);");
    ExpectContains(blade, "float center = root + lean * t * t;");
    ExpectContains(blade, "float halfWidth = 0.11 * (1.0 - t * t);");
    ExpectContains(blade, "return max(abs(p.x - center) - halfWidth, p.y - height);");
    const auto main = ExtractBlock(source, "void main()");
    EXPECT_EQ(CountOccurrences(main, "bladeDistance("), 3u);
    ExpectContains(main, "bladeDistance(p, -0.55, -0.20, 0.78)");
    ExpectContains(main, "bladeDistance(p, 0.0, 0.16, 1.0)");
    ExpectContains(main, "bladeDistance(p, 0.55, 0.20, 0.88)");
    ExpectContains(main, "length(vec2(p.x, p.y * 2.0 - 1.0)) - 1.0");
    ExpectContains(main, "fs_in.color.a > 0.5 ? grassDistance : clutterDistance");
    ExpectContains(main, "max(fwidth(silhouette), 0.015)");
    ExpectContains(main, "smoothstep(-edgeAA, edgeAA, silhouette)) * fs_in.fade");
    ExpectContains(ExtractBlock(main, "if (alpha < 0.02)"), "discard;");
    // CPU, compute and frozen replay draw the same vertex/fragment pair.
    const auto pass = ReadShader("src/luminumbra_client/rendering/passes/FoliagePass.cpp");
    ExpectContains(pass, "res/shaders/foliage.vert");
    ExpectContains(pass, "res/shaders/foliage.frag");
}

TEST(WeatherFrameContract, CloudScrollDriftsDownwindFromTheSampledWind) {
    using Luminumbra::Rendering::WeatherBridge::BuildCloudRenderState;
    Luminumbra::Systems::WeatherSample sample{};
    for (const glm::vec2 wind : {glm::vec2(3.0f, 4.0f), glm::vec2(-4.0f, 3.0f)}) {
        sample.wind = {wind.x, wind.y};
        const auto at_zero = BuildCloudRenderState(sample, 0).scroll_offset;
        EXPECT_EQ(at_zero, glm::vec2(0.0f));
        const auto offset = BuildCloudRenderState(sample, 100).scroll_offset;
        const auto direction = glm::normalize(wind);
        EXPECT_LT(glm::dot(offset, direction), 0.0f);
        EXPECT_NEAR(offset.x * direction.y - offset.y * direction.x, 0.0f, 1e-5f);
        float previous_magnitude = 0.0f;
        for (const float speed : {0.0f, 0.001f, 5.0f, 13.0f, 26.0f}) {
            sample.wind = {direction.x * speed, direction.y * speed};
            const auto drift = BuildCloudRenderState(sample, 100).scroll_offset;
            EXPECT_TRUE(std::isfinite(drift.x));
            EXPECT_TRUE(std::isfinite(drift.y));
            EXPECT_GE(glm::length(drift), previous_magnitude);
            previous_magnitude = glm::length(drift);
        }
    }
    sample.wind = {0.0f, 0.0f};
    const auto fallback = BuildCloudRenderState(sample, 100).scroll_offset;
    EXPECT_LT(fallback.x, 0.0f);
    EXPECT_FLOAT_EQ(fallback.y, 0.0f);
    EXPECT_EQ(BuildCloudRenderState(sample, 100).scroll_offset, fallback);
}

TEST(WeatherFrameContract, DryWeatherKeepsResidualWaterAndWorldAlignedRegions) {
    namespace R = Luminumbra::Rendering;
    Luminumbra::Systems::SurfaceWeather history;
    history.Advance(1, 0, 0, [](float x, float z) {
        return Luminumbra::Systems::SurfaceClimate{.rain = x > 0 && z < 0 ? 1.0f : 0.0f};
    });
    history.global.pores = .6f;
    const auto state = R::WeatherBridge::BuildWeatherRenderState({}, &history);
    EXPECT_EQ(state.rain_intensity, 0);
    EXPECT_EQ(state.wetness, .6f);
    R::SurfaceWeatherFrame frame;
    frame.Prepare(state.surface, state.wetness);
    EXPECT_EQ(frame.history.y, .6f);
    EXPECT_EQ(frame.history.x, 0);
    EXPECT_GT(frame.film[0][3], 0);
    EXPECT_EQ(frame.film[3][0], 0);
    EXPECT_EQ(frame.grid.x, history.originX);
    EXPECT_EQ(frame.grid.y, history.originZ);
    EXPECT_EQ(frame.grid.z, 1 / history.spacing);

    // Scenario overrides must not inherit the last live region.
    frame.Prepare({}, .25f);
    EXPECT_EQ(frame.grid.z, 0);
    EXPECT_EQ(frame.history, glm::vec4(.25f, .25f, 0, 0));
}

TEST(WeatherFrameContract, LiveRainReachesSkyAndOverlayWithoutANearbyStorm) {
    namespace R = Luminumbra::Rendering;
    using Luminumbra::Systems::WeatherCategory;
    Luminumbra::Systems::WeatherSample sample{};
    sample.category = WeatherCategory::Rain;
    sample.wind = {3.0f, 4.0f};
    // Dry, partial and full rain, with and without a stronger nearby storm.
    for (const float precipitation : {-1.0f, 0.0f, 0.4f, 1.0f, 2.0f}) {
        for (const float storm : {-1.0f, 0.0f, 0.8f, 2.0f}) {
            sample.precip_intensity = precipitation;
            sample.storm_intensity = storm;
            const auto state = R::WeatherBridge::BuildWeatherRenderState(sample);
            const auto uniforms = R::ResolveWeatherOverlayState(state, R::WeatherType::None, 0.0f);
            EXPECT_TRUE(uniforms.driven);
            const float rain = std::clamp(precipitation, 0.0f, 1.0f);
            EXPECT_FLOAT_EQ(state.storm_intensity, std::clamp(storm, 0.0f, 1.0f));
            EXPECT_FLOAT_EQ(uniforms.rain_intensity, rain);
            EXPECT_FLOAT_EQ(uniforms.snow_intensity, 0.0f);
            EXPECT_FLOAT_EQ(uniforms.storm_intensity, std::clamp(storm, 0.0f, 1.0f));
            EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(uniforms),
                            std::max(std::clamp(storm, 0.0f, 1.0f), 0.25f * rain));
            EXPECT_FLOAT_EQ(uniforms.wetness, rain);
            EXPECT_FLOAT_EQ(uniforms.fog_density, 0.0f);
            EXPECT_FLOAT_EQ(uniforms.wind_strength, 5.0f / 13.0f);
            EXPECT_EQ(uniforms.wind_direction, glm::vec3(0.6f, 0.0f, 0.8f));
            const auto clouds = R::WeatherBridge::BuildCloudRenderState(sample, 30);
            EXPECT_GE(clouds.coverage_amount, 0.8f);
        }
    }
    // Snow and fog keep their own response; returning to clear removes all rain.
    sample.storm_intensity = 0.0f;
    sample.precip_intensity = 1.0f;
    sample.category = WeatherCategory::Snow;
    const auto snow = R::WeatherBridge::BuildWeatherRenderState(sample);
    EXPECT_FLOAT_EQ(snow.rain_intensity, 0.0f);
    EXPECT_FLOAT_EQ(snow.snow_intensity, 1.0f);
    EXPECT_FLOAT_EQ(snow.storm_intensity, 0.0f);
    sample.precip_intensity = 0.0f;
    for (const auto category : {WeatherCategory::Clear, WeatherCategory::Fog}) {
        sample.category = category;
        const auto state = R::WeatherBridge::BuildWeatherRenderState(sample);
        const auto uniforms = R::ResolveWeatherOverlayState(state, R::WeatherType::Storm, 1.0f);
        EXPECT_FLOAT_EQ(uniforms.rain_intensity, 0.0f);
        EXPECT_FLOAT_EQ(uniforms.storm_intensity, 0.0f);
        EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(uniforms), 0.0f);
        EXPECT_FLOAT_EQ(uniforms.wetness, 0.0f);
        EXPECT_FLOAT_EQ(uniforms.fog_density, category == WeatherCategory::Fog ? 0.4f : 0.0f);
    }
}

TEST(WeatherFrameContract, CalmFullRainKeepsRainIdentityAndQuarterOvercast) {
    namespace R = Luminumbra::Rendering;
    Luminumbra::Systems::WeatherSample sample{};
    sample.category = Luminumbra::Systems::WeatherCategory::Rain;
    sample.precip_intensity = 1.0f;
    const auto state = R::WeatherBridge::BuildWeatherRenderState(sample);
    EXPECT_FLOAT_EQ(state.storm_intensity, 0.0f);
    const auto classification = R::ClassifyWeatherState(state);
    EXPECT_EQ(classification.type, R::WeatherType::Rain);
    EXPECT_FLOAT_EQ(classification.intensity, 1.0f);
    const auto resolved =
        R::ResolveWeatherOverlayState(state, classification.type, classification.intensity);
    const auto direct = R::ResolveWeatherOverlayState({}, R::WeatherType::Rain, 1.0f);
    EXPECT_FLOAT_EQ(resolved.storm_intensity, 0.0f);
    EXPECT_FLOAT_EQ(direct.storm_intensity, 0.0f);
    EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(resolved), 0.25f);
    EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(direct), 0.25f);
}

TEST(WeatherFrameContract, RealStormKeepsStormIdentitySeparateFromRainOvercast) {
    namespace R = Luminumbra::Rendering;
    Luminumbra::Systems::WeatherSample sample{};
    sample.category = Luminumbra::Systems::WeatherCategory::Rain;
    sample.precip_intensity = 1.0f;
    for (const float storm : {0.1f, 0.8f}) {
        sample.storm_intensity = storm;
        const auto state = R::WeatherBridge::BuildWeatherRenderState(sample);
        EXPECT_FLOAT_EQ(state.storm_intensity, storm);
        const auto classification = R::ClassifyWeatherState(state);
        EXPECT_EQ(classification.type, R::WeatherType::Storm);
        EXPECT_FLOAT_EQ(classification.intensity, 1.0f);
        const auto resolved =
            R::ResolveWeatherOverlayState(state, classification.type, classification.intensity);
        EXPECT_FLOAT_EQ(resolved.storm_intensity, storm);
        EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(resolved), std::max(storm, 0.25f));
    }
}

TEST(WeatherFrameContract, ClassificationPreservesThresholdsAndPrecedence) {
    namespace R = Luminumbra::Rendering;
    struct Case {
        float rain;
        float snow;
        float fog;
        float storm;
        R::WeatherType type;
        float intensity;
    };
    const Case cases[]{
        {0.0f, 0.0f, 0.0f, 0.0f, R::WeatherType::None, 0.0f},
        {0.02f, 0.02f, 0.02f, 0.0f, R::WeatherType::None, 0.0f},
        {0.0f, 0.0f, 0.4f, 0.0f, R::WeatherType::Fog, 0.4f},
        {0.021f, 0.0f, 0.4f, 0.0f, R::WeatherType::Rain, 0.021f},
        {1.0f, 0.021f, 0.4f, 0.0f, R::WeatherType::Snow, 0.021f},
        {1.0f, 0.0f, 0.0f, 0.05f, R::WeatherType::Rain, 1.0f},
        {0.05f, 0.0f, 0.0f, 1.0f, R::WeatherType::Rain, 0.05f},
        {0.051f, 0.0f, 0.0f, 0.051f, R::WeatherType::Storm, 0.051f},
        {0.1f, 0.0f, 0.0f, 0.8f, R::WeatherType::Storm, 0.8f},
        {0.1f, 1.0f, 0.0f, 0.8f, R::WeatherType::Storm, 1.0f},
        {0.0f, 1.0f, 0.0f, 1.0f, R::WeatherType::Snow, 1.0f},
        {0.0f, 0.0f, 0.4f, 1.0f, R::WeatherType::Fog, 0.4f},
        {0.0f, 0.0f, 0.0f, 1.0f, R::WeatherType::None, 0.0f},
    };
    for (const auto& test_case : cases) {
        R::WeatherRenderState state;
        state.rain_intensity = test_case.rain;
        state.snow_intensity = test_case.snow;
        state.fog_density = test_case.fog;
        state.storm_intensity = test_case.storm;
        const auto classification = R::ClassifyWeatherState(state);
        EXPECT_EQ(classification.type, test_case.type);
        EXPECT_FLOAT_EQ(classification.intensity, test_case.intensity);
    }
}

TEST(WeatherFrameContract, DirectControlsReplaceStaleDrivenFieldsForBothConsumers) {
    namespace R = Luminumbra::Rendering;
    R::WeatherRenderState stale;
    stale.rain_intensity = stale.storm_intensity = stale.wetness = 1.0f;
    stale.fog_density = 0.8f;
    stale.wind_direction = glm::vec3(0.0f, 0.0f, 1.0f);
    stale.wind_strength = 1.0f;
    for (const float intensity : {0.0f, 0.5f, 1.0f}) {
        for (const auto type : {R::WeatherType::None,
                                R::WeatherType::Rain,
                                R::WeatherType::Snow,
                                R::WeatherType::Fog,
                                R::WeatherType::Storm,
                                static_cast<R::WeatherType>(99)}) {
            const auto uniforms = R::ResolveWeatherOverlayState(stale, type, intensity);
            const bool rain = type == R::WeatherType::Rain || type == R::WeatherType::Storm;
            EXPECT_FLOAT_EQ(uniforms.rain_intensity, rain ? intensity : 0.0f);
            EXPECT_FLOAT_EQ(uniforms.snow_intensity,
                            type == R::WeatherType::Snow ? intensity : 0.0f);
            EXPECT_FLOAT_EQ(uniforms.storm_intensity,
                            type == R::WeatherType::Storm ? intensity : 0.0f);
            EXPECT_FLOAT_EQ(R::ResolveWeatherOvercast(uniforms),
                            type == R::WeatherType::Storm  ? intensity
                            : type == R::WeatherType::Rain ? 0.25f * intensity
                                                           : 0.0f);
            const float fog = type == R::WeatherType::Fog    ? intensity
                              : type == R::WeatherType::Rain ? 0.1f * intensity
                              : type == R::WeatherType::Snow ? 0.05f * intensity
                                                             : 0.0f;
            EXPECT_FLOAT_EQ(uniforms.fog_density, fog);
            EXPECT_FLOAT_EQ(uniforms.wetness, rain ? intensity : 0.0f);
            EXPECT_EQ(uniforms.wind_direction, glm::vec3(1.0f, 0.0f, 0.0f));
            EXPECT_FLOAT_EQ(uniforms.wind_strength, 0.3f * intensity);
        }
    }
}

TEST(WeatherFrameContract, ComparisonAtmosphereHasExplicitClearAndRainInputs) {
    using namespace Luminumbra::Client::ScenarioHarness;
    // Repeated and reversed phases must produce the same independent values.
    for (const bool rain : {false, true, false, true}) {
        const auto state = BuildComparisonAtmosphere(rain);
        EXPECT_TRUE(state.weather.driven);
        EXPECT_FLOAT_EQ(state.weather.rain_intensity, rain ? 1.0f : 0.0f);
        EXPECT_FLOAT_EQ(state.weather.snow_intensity, 0.0f);
        EXPECT_FLOAT_EQ(state.weather.fog_density, rain ? 0.1f : 0.0f);
        EXPECT_FLOAT_EQ(state.weather.storm_intensity, rain ? 0.4f : 0.0f);
        EXPECT_FLOAT_EQ(state.weather.wetness, rain ? 1.0f : 0.0f);
        EXPECT_EQ(state.weather.wind_direction, glm::vec3(1, 0, 0));
        EXPECT_FLOAT_EQ(state.weather.wind_strength, 0.0f);
        EXPECT_TRUE(state.clouds.enabled);
        EXPECT_TRUE(state.clouds.shadow_enabled);
        EXPECT_FLOAT_EQ(state.clouds.coverage_amount, rain ? 0.8f : 0.0f);
        EXPECT_FLOAT_EQ(state.clouds.biome_variation, 0.0f);
        EXPECT_FLOAT_EQ(state.clouds.plane_height, 900.0f);
        EXPECT_FLOAT_EQ(state.clouds.shadow_strength, rain ? 0.45f : 0.0f);
    }
    EXPECT_EQ(kComparisonPresentationTick, 120u);
    EXPECT_EQ(kComparisonPresentationRate, 30u);
}

TEST(WeatherFrameContract, FinalScenarioPinsAndConsumersShareTheResolvedFrame) {
    const auto main = ReadShader("src/luminumbra_client/main_client.cpp");
    ExpectContains(main, "&live_weather->SurfaceState()");
    const auto live = main.find("renderPipeline.set_weather_state(weather_state);");
    const auto pins = main.find("scenario_runner->onPreRenderCapturePins();");
    ASSERT_NE(live, std::string::npos);
    ASSERT_NE(pins, std::string::npos);
    EXPECT_LT(live, pins);
    const auto capture = ReadShader("src/luminumbra_client/core/ScenarioRunnerCapture.cpp");
    const auto pin_body =
        ExtractBlock(capture, "void ScenarioRunnerImpl::onPreRenderCapturePins()");
    const auto drive = ReadShader("src/luminumbra_client/core/ScenarioRunnerDrive.cpp");
    const auto early = ExtractBlock(drive, "ScenarioRunnerImpl::onGameStateInGame(");
    ExpectContains(early, "driveAtmosphereCamera()");
    for (const char* driver :
         {"driveWeatherVisual()", "driveCloudShadow()", "drivePrecipitation()"}) {
        ExpectContains(pin_body, driver);
        EXPECT_EQ(early.find(driver), std::string::npos);
    }
    const auto weather_driver =
        ExtractBlock(drive, "bool ScenarioRunnerImpl::driveWeatherVisual()");
    ExpectContains(weather_driver, "PinComparisonAtmosphere(");
    const auto comparison = ReadShader("src/luminumbra_client/core/scenarios/WeatherVisual.cpp");
    const auto comparison_pin = ExtractBlock(comparison, "void PinComparisonAtmosphere(");
    ExpectContains(comparison_pin, "pipeline.get_weather_state()");
    ExpectContains(comparison_pin, "particles->set_precipitation(");
    ExpectContains(comparison_pin, "frame_weather.rain_intensity");
    ExpectContains(comparison_pin, "frame_weather.snow_intensity");
    ExpectContains(comparison_pin, "particles->set_wind(");
    EXPECT_EQ(CountOccurrences(drive, "wstate.storm_intensity = sample.storm_intensity;"), 1u);
    EXPECT_EQ(drive.find("std::max(sample.storm_intensity,"), std::string::npos);
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto set_weather = ExtractBlock(pipeline, "void RenderPipeline::set_weather_state(");
    ExpectContains(set_weather, "ClassifyWeatherState(m_weather_state)");
    ExpectContains(set_weather, "m_weather_type = classification.type;");
    ExpectContains(set_weather, "m_weather_intensity = classification.intensity;");
    const auto manifest = ReadShader("src/luminumbra_client/rendering/CaptureManifestLive.cpp");
    ExpectContains(manifest, "\"weather_type\", std::int64_t(pipeline.get_weather_type())");
    ExpectContains(manifest, "\"storm_intensity\", double(weather.storm_intensity)");
    const auto context = ExtractBlock(pipeline, "RenderPipeline::make_skybox_context(");
    ExpectContains(context, "ctx.weather_state = &m_weather_state;");
    ExpectContains(context, "ctx.weather_type = m_weather_type;");
    ExpectContains(context, "ctx.weather_intensity = m_weather_intensity;");
    const auto sky = ReadShader("src/luminumbra_client/rendering/passes/SkyboxPass.cpp");
    // execute, the overlay draw and the cached dome key each resolve the frame once.
    EXPECT_EQ(CountOccurrences(sky, "ResolveWeatherOverlayState("), 3u);
    ExpectContains(sky, "glm::clamp(ResolveWeatherOvercast(weather), 0.0f, 1.0f)");
    ExpectContains(sky, "setFloat(\"u_stormIntensity\", ResolveWeatherOvercast(weather))");
    ExpectContains(sky, "setFloat(\"u_fogDensity\", weather.fog_density)");
    ExpectContains(context, "ctx.surface_weather = &m_surfaceWeather;");
    ExpectContains(sky, "if (ctx.surface_weather)");
    ExpectContains(sky, "setFloat(\"u_wetness\", 0.0f)");
    ExpectContains(sky, "setFloat(\"u_wetness\", weather.wetness)");
}

TEST(FarWorldPositionContract, DiagnosticVariantDuplicatesAreNotShippingCalls) {
    const std::string source = "void main() {\n"
                               "#ifdef LUMIN_DIAG_IDS\n"
                               "    if (!farWorldPosition(a)) { discard; }\n"
                               "#else\n"
                               "    if (!farWorldPosition(a)) { return; }\n"
                               "#endif\n"
                               "#ifdef LUMIN_DIAG_IDS\n"
                               "    farWorldPosition(b);\n"
                               "#endif\n"
                               "}\n";
    EXPECT_EQ(CountOccurrences(source, "farWorldPosition("), 3u);
    const auto shipping = WithoutDiagnosticVariant(source);
    EXPECT_EQ(CountOccurrences(shipping, "farWorldPosition("), 1u);
    EXPECT_NE(shipping.find("{ return; }"), std::string::npos);
    EXPECT_EQ(shipping.find("discard"), std::string::npos);
}

TEST(FarWorldPositionContract, EveryPositionReadIncludingNeighborsUsesTheSharedHelper) {
    const char* files[]{"lighting_pass.frag",
                        "ssao.frag",
                        "ssao_gtao.frag",
                        "ssao_bilateral_upsample.frag",
                        "scent_decal.frag",
                        "debug_view.frag"};
    const std::size_t expected_calls[]{3, 2, 3, 2, 1, 1};
    for (std::size_t i = 0; i < 6; ++i) {
        SCOPED_TRACE(files[i]);
        const auto source = ReadShader(std::filesystem::path("res/shaders") / files[i]);
        ExpectContains(source, "#include \"far_world_position.glsl\"");
        EXPECT_EQ(CountOccurrences(WithoutDiagnosticVariant(source), "farWorldPosition("),
                  expected_calls[i]);
        EXPECT_EQ(source.find("texture(gPosition"), std::string::npos);
        EXPECT_EQ(source.find("texelFetch(gPosition"), std::string::npos);
    }
    const auto helper = ReadShader("res/shaders/far_world_position.glsl");
    ExpectContains(helper, "uniform int u_farWorldLadder = 0;");
    ExpectContains(helper, "if (u_farWorldLadder == 0)");
    ExpectContains(helper, "position = texture(storedPosition, uv).rgb;");
    ExpectContains(helper, "depth <= 0.0");
    ExpectContains(helper, "abs(q.w) <= 1e-8");
    ExpectContains(helper, "any(isnan(q)) || any(isinf(q))");
    ExpectContains(helper, "vec4(uv * 2.0 - 1.0, depth, 1.0)");
    ExpectContains(helper, "length(reconstructed) > FAR_WORLD_POSITION_THRESHOLD");
    ExpectContains(helper, "(floor(uv * textureSizePixels) + 0.5) / textureSizePixels");
    EXPECT_EQ(helper.find("depth * 2.0"), std::string::npos);
}

TEST(FarWorldFogContract, FinalFadeFollowsBothCapsAndKeepsUnderwaterSeparate) {
    const auto source = ReadShader("res/shaders/volumetric_lighting.frag");
    const auto compose = ExtractBlock(source, "vec4 composeFinalFog(");
    ExpectContains(compose, "float fog = min(analyticFog, 0.94);");
    ExpectContains(compose, "float outFog = clamp(fog * fx.a + fxFog, 0.0, 0.94);");
    ExpectContains(compose, "vec3 blended_num = inscatter * fog * fx.a + fxL;");
    const auto fade = compose.find("float finalTransmittance");
    ASSERT_NE(fade, std::string::npos);
    EXPECT_LT(compose.find("fog = outFog;"), fade);
    EXPECT_EQ(compose.find("0.94", fade), std::string::npos);
    ExpectContains(compose, "(1.0 - fog) * aerialOuterFade(rawRayDistance, 16384.0)");
    ExpectContains(source, "1.0 - smoothstep(0.9 * outerRadius, outerRadius, rayDistance)");
    const auto main = ExtractBlock(source, "void main()");
    ExpectContains(main, "float dist = min(rawRayDistance, u_aerialMaxDistance);");
    ExpectContains(main, "rawRayDistance = length(viewPosition);");
    ExpectContains(main, "clamp(murk, 0.0, 0.92)");
    EXPECT_LT(main.find("if (u_underwater > 0.5)"), main.find("composeFinalFog("));
}

TEST(FarWorldPositionContract, EffectiveFrameProjectionAndPostOverrideDistanceSeams) {
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    for (const char* name : {"gbuffer",
                             "plant",
                             "ssao",
                             "debug_view",
                             "ground_decal",
                             "lighting",
                             "skybox",
                             "water",
                             "aerial"}) {
        const auto body = ExtractBlock(
            pipeline, std::string("RenderContext RenderPipeline::make_") + name + "_context(");
        ExpectContains(body, "m_frame_far_selection.effective == FarWorldMode::Ladder");
        ExpectContains(body, "m_frame_prepared.projection");
        ExpectContains(body, "m_taau_jitter_ndc");
        ExpectContains(body, "ctx.frozen_replay = m_far_world_paired;");
    }
    const auto aerial =
        ExtractBlock(pipeline, "RenderContext RenderPipeline::make_aerial_context(");
    EXPECT_LT(aerial.find("atmo = *s_atmos_override;"), aerial.find("ctx.aerial_max_distance ="));
    ExpectContains(aerial, "World::kFarOuterRadiusMeters");
    const auto context = ReadShader("src/luminumbra_client/rendering/RenderContext.h");
    ExpectContains(context, "selected_projection[2][0] += jitter.x;");
    ExpectContains(context, "selected_projection[2][1] += jitter.y;");
    const std::array<const char*, 5> pass_paths{
        "src/luminumbra_client/rendering/passes/SsaoPass.cpp",
        "src/luminumbra_client/rendering/passes/AerialPass.cpp",
        "src/luminumbra_client/rendering/passes/LightingPass.cpp",
        "src/luminumbra_client/rendering/passes/GroundDecalPass.cpp",
        "src/luminumbra_client/rendering/rhi/gl/DebugView.cpp",
    };
    for (const char* path : pass_paths) {
        const auto source = ReadShader(path);
        ExpectContains(source, "ctx.far_world_ladder ? 1 : 0");
        ExpectContains(source, "ctx.gbuffer_inverse_projection");
    }
    for (const char* pass : {"WaterPass", "SkyboxPass"}) {
        const auto source =
            ReadShader(std::filesystem::path("src/luminumbra_client/rendering/passes") /
                       (std::string(pass) + ".cpp"));
        ExpectContains(source, "ctx.far_world_ladder");
        ExpectContains(source,
                       std::string(pass) == "WaterPass" ? "ctx.gbuffer_projection"
                                                        : "ctx.gbuffer_inverse_projection");
    }
    // These existing depth consumers use the zero-to-one convention. Water
    // excludes cleared depth before reconstruction; weather keeps its sky fog.
    const auto water = ReadShader("res/shaders/water.frag");
    const auto weather = ReadShader("res/shaders/weather_system.frag");
    ExpectContains(water, "float z = depth;");
    ExpectContains(weather, "float z = depth;");
}

TEST(FarWorldPositionContract, EveryGbufferDepthWriterConsumesTheSharedLadderProjection) {
    const auto gbuffer = ReadShader("src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    for (const char* name : {"chunks", "static_meshes", "skinned_meshes"}) {
        const auto body =
            ExtractBlock(gbuffer, std::string("void GBufferPass::geometry_pass_") + name + "(");
        ExpectContains(body, "ctx.gbuffer_projection");
        ExpectContains(body, "if (!ctx.far_world_ladder)");
    }
    // Tree impostors inherit the static writer's projection, including jitter.
    ExpectContains(gbuffer, "impostor_program->setMat4(\"u_proj\", static_proj);");
    const auto plant = ReadShader("src/luminumbra_client/rendering/passes/PlantProcgenPass.cpp");
    ExpectContains(plant, "ctx.far_world_ladder");
    ExpectContains(plant, "? ctx.gbuffer_projection");
    ExpectContains(plant, "m_shader->setMat4(\"projection\", projection);");
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto stage = ExtractBlock(pipeline, "void RenderPipeline::execute_stage_gbuffer(");
    ExpectContains(stage, "gbuffer_ctx.gbuffer_projection");
    ExpectContains(stage, "if (!gbuffer_ctx.far_world_ladder)");
}

TEST(ShaderCompositingContract, CloudAndAuroraGatesCoverTheFullStormSlab) {
    const std::string source = ReadShader("res/shaders/skybox.frag");
    ASSERT_FALSE(source.empty());

    ExpectContains(source, "float lowCov = cloudCoverageAt(u_cloudEye.xz + viewDir.xz * tEnter)");
    ExpectContains(source, "float highCov = cloudCoverageAt(u_cloudEye.xz + viewDir.xz * tExit)");
    ExpectContains(source, "float toBase = cloudSlabBottom() - u_cloudEye.y;");
    ExpectContains(source, "cloudSlabTop() - u_cloudEye.y");
    ExpectContains(source, "vec3 p = u_cloudEye + viewDir * t;");
    ExpectContains(source, "vec3 deckBase = u_cloudEye + viewDir * deckDistance");
    ExpectContains(source, "midCov = max(midCov, max(lowCov, highCov))");
    ExpectContains(source, "float stormGate = 1.0 - smoothstep(0.05, 0.35, u_stormSkyFloor)");
    ExpectContains(source, "overcastGate * stormGate");
}

TEST(ShaderCompositingContract, SkyGradesAllChannelsBeforeEncodingDisplayAsRadiance) {
    const auto source = ReadShader("res/shaders/skybox.frag");
    const auto main = ExtractBlock(source, "void main()");
    const auto clouds = ExtractBlock(source, "vec3 renderClouds(");
    ExpectContains(clouds, "dot(cloudColor, lumaWeights)");
    ExpectContains(clouds, "dot(warmCloud, lumaWeights)");
    const auto grade = ExtractBlock(source, "vec3 preserveSkyLuminance(");
    ASSERT_FALSE(grade.empty());
    ExpectContains(grade, "dot(color, lumaWeights)");
    ExpectContains(grade, "dot(graded, lumaWeights)");
    ExpectContains(grade, "luminance / gradedLuminance");
    ExpectContains(grade, "(1.0 - luminance) / chroma[channel]");
    ExpectContains(grade, "-luminance / chroma[channel]");
    ExpectContains(main, "skyColor = preserveSkyLuminance(skyColor, graded);");
    EXPECT_EQ(main.find("tintLuma"), std::string::npos);
    // The dome grades and gamma-encodes its display colour, reserves white for
    // the disc core, then writes the radiance post.frag maps back to that colour.
    // Only the reduced dome keeps the display colour for its upsample.
    const auto powers = main.find("graded = pow(");
    const auto correction = main.find("skyColor = preserveSkyLuminance(");
    const auto gamma = main.find("skyColor = min(pow(skyColor,");
    const auto core = main.find("skyColor = mix(skyColor, vec3(1.0)");
    const auto encoded = main.find("if (u_displayEncoded != 0)");
    const auto radiance = main.find(
        "FragColor = vec4(radianceForDisplay(skyColor) / max(u_displayExposure, 1e-4), 1.0)");
    ASSERT_NE(powers, std::string::npos);
    ASSERT_NE(correction, std::string::npos);
    ASSERT_NE(gamma, std::string::npos);
    ASSERT_NE(core, std::string::npos);
    ASSERT_NE(encoded, std::string::npos);
    ASSERT_NE(radiance, std::string::npos);
    EXPECT_LT(powers, correction);
    EXPECT_LT(correction, gamma);
    EXPECT_LT(gamma, core);
    EXPECT_LT(core, encoded);
    EXPECT_LT(encoded, radiance);
}

TEST(ShaderCompositingContract, StarsAreGatedByNightAndComposedBeforeClouds) {
    const std::string source = ReadShader("res/shaders/skybox.frag");
    ASSERT_FALSE(source.empty());

    const std::string stars =
        ExtractBlock(source, "vec3 renderStars(vec3 viewDir, float nightIntensity)");
    ExpectContains(stars, "nightIntensity < 0.1");

    const std::string main_body = ExtractBlock(source, "void main()");
    ASSERT_FALSE(main_body.empty());
    const std::size_t stars_pos = main_body.find("skyColor += renderStars(viewDir, nightFactor);");
    const std::size_t clouds_pos =
        main_body.find("skyColor = renderClouds(viewDir, skyColor, dayFactor);");
    ASSERT_NE(stars_pos, std::string::npos) << "renderStars composition missing from main()";
    ASSERT_NE(clouds_pos, std::string::npos) << "renderClouds composition missing from main()";
    EXPECT_LT(stars_pos, clouds_pos);
}

TEST(ShaderCompositingContract, SkyDomeKeepsTwilightGradientAndSmoothNightHorizon) {
    const auto source = ReadShader("res/shaders/skybox.frag");
    ASSERT_FALSE(source.empty());
    ExpectContains(source, "uniform float u_skyTwilight = 0.0;");
    ExpectContains(source, "uniform float u_skyTwilightWarmth = 0.0;");

    const auto floor = ExtractBlock(source, "vec3 nightSkyFloor(");
    ExpectContains(floor, "smoothstep(-0.35, 0.6, viewDir.y)");
    ExpectContains(floor, "vec3(0.004, 0.009, 0.024)");
    ExpectContains(floor, "vec3(0.0015, 0.004, 0.014)");

    const auto main = ExtractBlock(source, "void main()");
    EXPECT_EQ(source.find("vec3(0.006, 0.012, 0.03)"), std::string::npos);
    EXPECT_EQ(source.find("vec3(0.002, 0.004, 0.012)"), std::string::npos);
    ExpectContains(main, "vec3 nightFloor = nightSkyFloor(viewDir);");
    ExpectContains(main,
                   "skyColor = (daylightSky * dayFactor * solarVisibility + nightFloor * "
                   "nightFactor) * u_atmosDensity;");
    const auto twilight_pos =
        main.find("skyColor += twilightGlow(viewDir) * nightFactor * u_atmosDensity;");
    const auto stars_pos = main.find("skyColor += renderStars(viewDir, nightFactor);");
    ASSERT_NE(twilight_pos, std::string::npos);
    ASSERT_NE(stars_pos, std::string::npos);
    EXPECT_LT(twilight_pos, stars_pos);

    const auto glow = ExtractBlock(source, "vec3 twilightGlow(");
    ASSERT_FALSE(glow.empty());
    const auto guard_pos = glow.find("if (u_skyTwilight <= 0.0)");
    ASSERT_NE(guard_pos, std::string::npos);
    EXPECT_EQ(glow.substr(1, guard_pos - 1).find_first_not_of(" \t\r\n"), std::string::npos);
    ExpectContains(ExtractBlock(glow, "if (u_skyTwilight <= 0.0)"), "return vec3(0.0);");
    ExpectContains(glow, "u_skyTwilightWarmth");
    ExpectContains(glow, "if (viewLen > 1e-4 && sunLen > 1e-4)");
    ExpectContains(glow, "0.12 + 0.88 * az * az * az");
    ExpectContains(glow, "1.0 - smoothstep(-0.25, 0.65, viewDir.y)");
    ExpectContains(glow, "vec3 cool = vec3(0.030, 0.040, 0.110);");
    ExpectContains(main, "float lowSunAmount = 1.0 - smoothstep(0.10, 0.45, u_sunCosZenith);");
    ExpectContains(main, "duskWarm, lowSunAmount");
    // Issue #2199: the broad pow-48 aureole lit the horizon band under a low full
    // moon. Only the tight halo around the disc remains.
    ExpectContains(main, "pow(max(0.0, moonDot), 256.0)");
    EXPECT_EQ(main.find("pow(max(0.0, moonDot), 48.0)"), std::string::npos);
    ExpectContains(main, "moonElevationFade()");
    ExpectContains(ExtractBlock(source, "float moonElevationFade()"),
                   "smoothstep(-0.10, 0.25, u_moonDirection.y)");
    ExpectContains(ExtractBlock(source, "vec3 renderClouds("), "(0.35 + 0.65 * lit)");

    const auto skybox = ReadShader("src/luminumbra_client/rendering/passes/SkyboxPass.cpp");
    ExpectContains(skybox, "setFloat(\"u_skyTwilight\", SkyTwilightGlow(sun_up_factor));");
    ExpectContains(skybox, "setFloat(\"u_skyTwilightWarmth\", SkyTwilightWarmth(sun_up_factor));");
}

TEST(GlassOitContract, UsesInternalExtentAndSharedLightingDepth) {
    const std::string source =
        ReadShader("src/luminumbra_client/rendering/passes/GlassOitPass.cpp");
    ASSERT_FALSE(source.empty());

    ExpectContains(source, "ctx.internal_w()");
    ExpectContains(source, "ctx.internal_h()");
    const auto adapter = ReadShader("src/luminumbra_client/rendering/rhi/gl/GlassDraw.cpp");
    ExpectContains(source, ".depth = scene.depth");
    ExpectContains(adapter, "draw_inputs(ctx, registry)");
    ExpectContains(adapter, "Resources::name(resources, scene.depth)");
    ExpectContains(adapter, "GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, shared_depth");
    // Screen-size accessors must not leak into the internal-scene path.
    EXPECT_EQ(source.find("screen_width"), std::string::npos);
    EXPECT_EQ(source.find("screen_height"), std::string::npos);
    EXPECT_EQ(source.find("dest_width()"), std::string::npos);
    EXPECT_EQ(source.find("dest_height()"), std::string::npos);
}

TEST(GlassOitContract, DestroyedBeforeLightingDepthInEveryLifecyclePath) {
    const std::string source = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    ASSERT_FALSE(source.empty());

    // A resize keeps the pre-warmed glass programs and releases only the targets that
    // borrow the lighting depth; shutdown releases the whole pass.
    struct Lifecycle {
        const char* signature;
        const char* release;
    };
    const Lifecycle functions[] = {
        {"void RenderPipeline::on_resize(u32 new_width, u32 new_height)",
         "m_glass_oit_pass->destroy_targets()"},
        {"void RenderPipeline::cleanup_gpu_resources()", "m_glass_oit_pass->destroy()"},
    };
    for (const auto& [signature, release] : functions) {
        SCOPED_TRACE(signature);
        const std::string body = ExtractBlock(source, signature);
        ASSERT_FALSE(body.empty());
        const std::size_t destroy_pos = body.find(release);
        const std::size_t depth_pos = body.find("m_lighting_pass->destroy_lighting_fbo(");
        ASSERT_NE(destroy_pos, std::string::npos);
        ASSERT_NE(depth_pos, std::string::npos);
        EXPECT_LT(destroy_pos, depth_pos);
    }

    const auto setter = ExtractBlock(source, "void RenderPipeline::set_render_scale(float scale)");
    ExpectContains(setter,
                   "resize_graphics_targets(scale, m_shadow_pass->shadow_map().resolution)");
    const auto apply = ExtractBlock(source, "bool RenderPipeline::apply_graphics(");
    ExpectContains(apply, "resize_graphics_targets(config.render_scale,");
    const auto transaction = ExtractBlock(source, "bool RenderPipeline::resize_graphics_targets(");
    ASSERT_FALSE(transaction.empty());
    const auto destroy_oit = transaction.find("m_glass_oit_pass->destroy_targets()");
    const auto replace = transaction.find("m_render_registry.replace_targets(");
    ASSERT_NE(destroy_oit, std::string::npos);
    ASSERT_NE(replace, std::string::npos);
    EXPECT_LT(destroy_oit, replace); // Before publication AND allocation/failure cleanup.
    EXPECT_EQ(CountOccurrences(transaction, "m_render_registry.replace_targets("), 1u);

    const auto registry = ReadShader("src/luminumbra_client/rendering/RenderResourceRegistry.cpp");
    const auto replacement =
        ExtractBlock(registry, "bool RenderResourceRegistry::replace_targets(");
    const auto cleanup =
        ExtractBlock(registry, "RenderResourceRegistry::~RenderResourceRegistry()");
    ExpectContains(cleanup, "destroy_all_owned();");
    const auto guard = replacement.find("RenderResourceRegistry replacement;");
    const auto allocate = replacement.find("replacement.create_texture(");
    const auto publish =
        replacement.find("publish(m_owned_renderbuffers, replacement.m_owned_renderbuffers);");
    ASSERT_NE(guard, std::string::npos);
    ASSERT_NE(allocate, std::string::npos);
    ASSERT_NE(publish, std::string::npos);
    EXPECT_LT(guard, allocate); // Partial allocation and FBO failure retain the cleanup guard.
    EXPECT_LT(allocate, publish);
    ExpectContains(replacement, "!replacement.create_fbo(name, fbo.desc)");
    // Success retires old targets through the same guard; rollback retires only
    // candidates. In either case every framebuffer precedes depth storage.
    const auto storage = ReadShader("src/luminumbra_client/rendering/rhi/gl/ResourceStorage.cpp");
    const auto retire = ExtractBlock(storage, "void RenderResourceRegistry::destroy_all_owned()");
    const auto delete_fbos = retire.find("retire(fbo_entry, glDeleteFramebuffers)");
    const auto delete_depth = retire.find("retire(rb_entry, glDeleteRenderbuffers)");
    ASSERT_NE(delete_fbos, std::string::npos);
    ASSERT_NE(delete_depth, std::string::npos);
    EXPECT_LT(delete_fbos, delete_depth);
}

TEST(FoliagePreviewContract, BothPreviewPathsKeepTheirLookAndRestoreBeforeOtherViews) {
    const auto preview = ReadShader("src/luminumbra_client/world/WorldgenPreview.cpp");
    ExpectContains(preview, "kFoliageFadeStartM = 60.0f");
    ExpectContains(preview, "kFoliageFadeEndM = 96.0f");
    ExpectContains(preview, "kFoliagePreviewDensityScale = 1.6f");
    for (const char* signature :
         {"bool WorldgenPreview::render(", "bool WorldgenPreview::render_to_backbuffer("}) {
        const auto body = ExtractBlock(preview, signature);
        ExpectContains(body, "rebuild_foliage_if_needed(pipeline);");
    }
    const auto foliage = ExtractBlock(preview, "void WorldgenPreview::rebuild_foliage_if_needed(");
    const auto look = foliage.find("foliage->set_fade_distances(");
    const auto cached = foliage.find("if (m_last_foliage_generation != m_rebuild_generation) {");
    ASSERT_NE(look, std::string::npos);
    ASSERT_NE(cached, std::string::npos);
    EXPECT_LT(look, cached); // Re-entry preserves the preview even with a cached world.
    ExpectContains(foliage, "foliage->set_density_scale(kFoliagePreviewDensityScale);");
    const auto client = ReadShader("src/luminumbra_client/main_client.cpp");
    const auto exit = ExtractBlock(client, "if (worldgenPreview->active() &&");
    ExpectContains(client, "currentState != GameState::MAIN_MENU || !g_uiManager ||");
    ExpectContains(client, "!g_uiManager->GetWorldCreationPreviewState().active");
    ExpectContains(exit, "renderPipeline.apply_graphics(resolved_graphics)");
    ExpectContains(exit, "worldgenPreview->set_active(false)");
    const auto restore = client.find("if (worldgenPreview->active() &&");
    const auto render = client.find("UpdateFoliageScatter(g_app,");
    const auto menu = client.find("RenderMenuScreens(g_app,");
    ASSERT_NE(restore, std::string::npos);
    ASSERT_NE(render, std::string::npos);
    ASSERT_NE(menu, std::string::npos);
    EXPECT_LT(restore, render);
    EXPECT_LT(restore, menu); // Cancellation restores the menu before later gameplay.
}

TEST(FarWorldShadowContract, SignedTagIsLadderOnlyAndAfterAllMaterialPaths) {
    const auto source = ReadShader("res/shaders/g_buffer.frag");
    ASSERT_FALSE(source.empty());
    const auto body = ExtractBlock(source, "void main()");
    ExpectContains(body,
                   "gMetallicAO = vec2(metallic, ao);\n"
                   "#ifdef LUMINUMBRA_FAR_WORLD_LADDER");
    ExpectContains(body,
                   "if (u_farWorldLadder == 1)\n"
                   "        gMetallicAO.g = -(1.0 + ao);\n#endif");
    const auto tag = body.find("gMetallicAO.g = -(1.0 + ao);");
    ASSERT_NE(tag, std::string::npos);
    EXPECT_LT(body.find("case 200u:"), tag);
    EXPECT_EQ(body.find("return;"), std::string::npos);
    EXPECT_EQ(body.find("discard;", tag), std::string::npos);
    // Full byte material ID and the marker lane retain their existing writes.
    ExpectContains(body, "float material_id_normalized = float(fs_in.MaterialID) / 255.0;");
    ExpectContains(
        body, "gNormalMaterial = vec4(encoded_normal * 0.5 + 0.5, 0.0, material_id_normalized);");
    const auto marker = ReadShader("res/shaders/plant_procgen.frag");
    ExpectContains(marker, "gNormalMaterial");
    EXPECT_EQ(marker.find("LUMINUMBRA_FAR_WORLD_LADDER"), std::string::npos);
}

TEST(FarWorldShadowContract, NegativeAOBypassesOnlyTheThreeCascadeLookups) {
    const auto source = ReadShader("res/shaders/lighting_pass.frag");
    const auto body = ExtractBlock(source, "void main()");
    ASSERT_FALSE(body.empty());
    ExpectContains(body, "bool isFarSurface = matData.g < 0.0;");
    ExpectContains(body, "float materialAO = isFarSurface ? -matData.g - 1.0 : matData.g;");
    ExpectContains(body,
                   "if (authored && finish.kind != COATED) ao *= clamp(materialAO, 0.0, 1.0);");
    // GLSL conditionals evaluate only the selected operand: far fragments never
    // call the cascade samplers. The untagged operands are the original calls.
    ExpectContains(body,
                   "float shadow = (isFarSurface || u_staticStudio != 0) ? 1.0 : "
                   "CalculateShadow(FragPos, Normal, L_sun, abs(viewPos.z));");
    ExpectContains(body,
                   "vec3 shadowTint = isFarSurface ? vec3(1.0) : "
                   "SampleShadowTint(FragPos, abs(viewPos.z));");
    ExpectContains(body,
                   "float moonShadow = isFarSurface ? 1.0 : "
                   "CalculateShadow(FragPos, Normal, L_moon, abs(viewPos.z));");
    ExpectContains(body, "if (!isFarSurface) moonShadow = mix(moonShadowFloor, 1.0, moonShadow);");
    EXPECT_EQ(CountOccurrences(body, "CalculateShadow("), 2u);
    EXPECT_EQ(CountOccurrences(body, "SampleShadowTint("), 1u);
    ExpectContains(body, "uint MaterialID = uint(round(normalData.a * 255.0));");
    ExpectContains(body, "float markerEmissive = normalData.b;");
    ExpectContains(body, "float cloud_shadow = cloudShadow(FragPos);");
    ExpectContains(body, "* shadow * (1.0 - cloud_shadow) * shadowTint;");
    ExpectContains(body, "texture(u_ssao, TexCoords).r");
    ExpectContains(body, "skyVis = computeSkyVisibility(viewPos, viewNormal);");
}

TEST(CanopyAmbientContract, SkyVisibilityUsesThicknessAndContinuousDistance) {
    const auto source = ReadShader("res/shaders/lighting_pass.frag");
    const auto body = ExtractBlock(source, "float computeSkyVisibility(");
    ASSERT_FALSE(body.empty());
    ExpectContains(body,
                   "u_caveSkyMaxDist <= 0.0 || u_caveThickness <= 0.0 || u_caveSkySteps <= 0");
    ExpectContains(body, "int steps = min(u_caveSkySteps, 32);");
    ExpectContains(body, "float stepLen = u_caveSkyMaxDist / float(steps);");
    ExpectContains(body, "if (s > steps) break;");
    ExpectContains(body, "bool previousValid = true;");
    ExpectContains(body, "float previousDistance = 0.0;");
    ExpectContains(body, "float previousDepthGap = 0.0;");
    ExpectContains(body, "previousValid && previousDepthGap <= 0.05 && depthGap > 0.05");
    ExpectContains(body, "for (int refinement = 0; refinement < 8; ++refinement)");
    ExpectContains(body, "if (emptyCrossing ? recoveryTaps >= 8 : refinementTaps >= 8) break;");
    ExpectContains(body, "float midpoint = 0.5 * (frontDistance + backDistance);");
    ExpectContains(body, "previousValid = false;");
    ExpectContains(body, "if (refinedGap <= 0.05)");
    ExpectContains(body, "frontDistance = midpoint;");
    ExpectContains(body, "backDistance = midpoint;");
    ExpectContains(body, "sampPos = refinedPosition;");
    ExpectContains(body, "depthGap = refinedGap;");
    ExpectContains(body, "bool originBracket = s == 1 || emptyCrossing;");
    ExpectContains(body, "if (originBracket)");
    ExpectContains(body, "originBracket = false;");
    const auto refinement = ExtractBlock(body, "if (crossing || emptyCrossing)");
    EXPECT_EQ(refinement.find("u_caveThickness"), std::string::npos)
        << "intersection selection must not branch or stop at the thickness cutoff";
    ExpectContains(body, "farWorldPosition(gPosition, u_sceneDepth, refinedUv, refinedPosition)");
    ExpectContains(body, "depthGap > 0.05 && depthGap < u_caveThickness");
    ExpectContains(body, "length(sampPos - ro) / u_caveSkyMaxDist");
    ExpectContains(body, "smoothstep(0.5 * u_caveThickness, u_caveThickness, depthGap)");
    ExpectContains(body, "occluded = max(occluded, distanceWeight * thicknessWeight);");
    EXPECT_EQ(body.find("float(s - 1)"), std::string::npos);
    // Legacy and Ladder G-buffers share this march; authored studio bypasses it.
    ExpectContains(body, "farWorldPosition(gPosition, u_sceneDepth, uv, sampPos)");
    ExpectContains(ExtractBlock(source, "void main()"),
                   "skyVis = computeSkyVisibility(viewPos, viewNormal);");
}

namespace {
struct CanopySample {
    double gap;
    double surfaceDistance;
    bool valid;
    bool onScreen;
    double surfaceRise;
};

struct CanopyProbe {
    double visibility;
    int taps;
    double occlusion;
};

double CanopyOcclusion(const CanopySample& hit, double maxDistance, double thickness) {
    if (hit.gap > 0.05 && hit.gap < thickness) {
        const double distanceWeight = 1 - std::clamp(hit.surfaceDistance / maxDistance, 0.0, 1.0);
        const double ramp = std::clamp((hit.gap - 0.5 * thickness) / (0.5 * thickness), 0.0, 1.0);
        const double thicknessWeight = 1 - ramp * ramp * (3 - 2 * ramp);
        return distanceWeight * thicknessWeight;
    }
    return 0;
}

// Scalar mirror of computeSkyVisibility; the source contract above pins the
// origin, crossing predicate, bisection, read budget and both falloff factors.
template<typename Sample>
CanopyProbe ProbeCanopy(const Sample& sample,
                        double maxDistance,
                        double thickness,
                        int steps,
                        bool recoverEmpty = true) {
    if (maxDistance <= 0 || thickness <= 0 || steps <= 0) {
        return {1, 0, 0};
    }
    steps = std::min(steps, 32);
    const double stepLength = maxDistance / steps;
    bool previousValid = true;
    double previousDistance = 0;
    double previousGap = 0;
    int refinementTaps = 0;
    int recoveryTaps = 0;
    int taps = 0;
    double occluded = 0;
    for (int step = 1; step <= steps; ++step) {
        const double distance = stepLength * step;
        auto hit = sample(distance);
        if (!hit.onScreen) {
            break;
        }
        ++taps;
        if (!hit.valid) {
            previousValid = false;
            previousDistance = distance;
            continue;
        }
        const bool crossing = previousValid && previousGap <= 0.05 && hit.gap > 0.05;
        const bool emptyCrossing =
            recoverEmpty && !previousValid && hit.gap > 0.05 && hit.surfaceRise > 0;
        double frontDistance = previousDistance;
        double backDistance = distance;
        previousValid = true;
        previousDistance = distance;
        previousGap = hit.gap;
        if (crossing || emptyCrossing) {
            occluded = std::max(occluded, CanopyOcclusion(hit, maxDistance, thickness));
        }
        if (crossing || emptyCrossing) {
            bool originBracket = step == 1 || emptyCrossing;
            for (int refinement = 0; refinement < 8; ++refinement) {
                if (emptyCrossing ? recoveryTaps >= 8 : refinementTaps >= 8) {
                    break;
                }
                const double midpoint = 0.5 * (frontDistance + backDistance);
                const auto refined = sample(midpoint);
                if (!refined.onScreen) {
                    break;
                }
                if (emptyCrossing) {
                    ++recoveryTaps;
                } else {
                    ++refinementTaps;
                }
                ++taps;
                if (!refined.valid) {
                    if (originBracket) {
                        frontDistance = midpoint;
                        continue;
                    }
                    break;
                }
                if (emptyCrossing && refined.gap > 0.05 && refined.surfaceRise <= 0) {
                    if (originBracket) {
                        frontDistance = midpoint;
                        continue;
                    }
                    break;
                }
                if (refined.gap <= 0.05) {
                    frontDistance = midpoint;
                    originBracket = false;
                } else {
                    backDistance = midpoint;
                    hit = refined;
                }
            }
        }
        occluded = std::max(occluded, CanopyOcclusion(hit, maxDistance, thickness));
    }
    const double occlusion = std::clamp(occluded, 0.0, 1.0);
    return {1 - 0.94 * occlusion, taps, occlusion};
}

// Level perspective camera, fragment (0,-1.7,-12), upward normal, 60 degree
// vertical FOV. A floor supplies the known-open geometry below the horizon.
CanopySample CanopyRoomSample(double distance, double ceilingHeight, double originY = -1.65) {
    const double rayY = originY + distance;
    if (rayY == 0) {
        return {0, 0, false, true, 0};
    }
    const double surfaceY = rayY > 0 ? ceilingHeight : originY - 0.05;
    const double surfaceZ = -12 * surfaceY / rayY;
    return {std::hypot(rayY, 12) - std::hypot(surfaceY, surfaceZ),
            std::hypot(surfaceY - originY, surfaceZ + 12),
            true,
            std::abs(rayY) <= 12 / std::sqrt(3.0),
            surfaceY - originY};
}

void ExpectCanopyMirrorContract() {
    const auto body =
        ExtractBlock(ReadShader("res/shaders/lighting_pass.frag"), "float computeSkyVisibility(");
    ASSERT_FALSE(body.empty());
    ExpectContains(body, "bool previousValid = true;");
    ExpectContains(body, "previousValid && previousDepthGap <= 0.05 && depthGap > 0.05");
    ExpectContains(body, "bool emptyCrossing = !previousValid && depthGap > 0.05 &&");
    ExpectContains(body, "dot(sampPos - ro, skyDirView) > 0.0;");
    const auto empty = ExtractBlock(body, "if (!valid || dot(sampPos, sampPos) < 1e-6)");
    ExpectContains(empty, "previousValid = false;");
    ExpectContains(empty, "previousDistance = distanceAlongRay;");
    // Pin ordering as well as presence: the saved open endpoint must precede
    // the update, or both ordinary and recovery intervals collapse to a point.
    ExpectContains(body,
                   "float frontDistance = previousDistance;\n"
                   "        float backDistance = distanceAlongRay;\n"
                   "        previousValid = true;\n"
                   "        previousDistance = distanceAlongRay;");
    const auto coarse =
        ExtractBlock(body, "if ((crossing || emptyCrossing) && depthGap < u_caveThickness)");
    ExpectContains(
        coarse,
        "float distanceWeight = 1.0 - clamp(length(sampPos - ro) / u_caveSkyMaxDist, 0.0, 1.0);");
    ExpectContains(coarse,
                   "float thicknessWeight = 1.0 - smoothstep(0.5 * u_caveThickness, "
                   "u_caveThickness, depthGap);");
    ExpectContains(coarse, "occluded = max(occluded, distanceWeight * thicknessWeight);");
    EXPECT_LT(body.find("if ((crossing || emptyCrossing) && depthGap < u_caveThickness)"),
              body.find("if (crossing || emptyCrossing)"));
    const auto refinement = ExtractBlock(body, "if (crossing || emptyCrossing)");
    ASSERT_FALSE(refinement.empty());
    EXPECT_EQ(refinement.find("u_caveThickness"), std::string::npos);
    ExpectContains(body, "int refinementTaps = 0;");
    ExpectContains(body, "int recoveryTaps = 0;");
    ExpectContains(refinement, "bool originBracket = s == 1 || emptyCrossing;");
    ExpectContains(refinement, "for (int refinement = 0; refinement < 8; ++refinement)");
    ExpectContains(refinement,
                   "if (emptyCrossing ? recoveryTaps >= 8 : refinementTaps >= 8) break;");
    ExpectContains(refinement,
                   "if (emptyCrossing) {\n"
                   "                    ++recoveryTaps;\n"
                   "                } else {\n"
                   "                    ++refinementTaps;\n"
                   "                }");
    ExpectContains(refinement, "float midpoint = 0.5 * (frontDistance + backDistance);");
    ExpectContains(refinement, "if (emptyCrossing && refinedGap > 0.05 &&");
    const auto overhead = ExtractBlock(refinement, "if (emptyCrossing && refinedGap > 0.05 &&");
    ExpectContains(refinement, "dot(refinedPosition - ro, skyDirView) <= 0.0)");
    ExpectContains(overhead, "if (originBracket)");
    ExpectContains(overhead, "frontDistance = midpoint;");
    ExpectContains(overhead, "continue;");
    ExpectContains(overhead, "break;");
    ExpectContains(refinement, "if (refinedGap <= 0.05)");
    ExpectContains(refinement, "originBracket = false;");
    ExpectContains(refinement, "backDistance = midpoint;");
    ExpectContains(refinement, "sampPos = refinedPosition;");
    ExpectContains(refinement, "depthGap = refinedGap;");
    EXPECT_EQ(CountOccurrences(body, "farWorldPosition("), 2u);
    EXPECT_EQ(CountOccurrences(body, "occluded = max(occluded, distanceWeight * thicknessWeight);"),
              2u);
    ExpectContains(body, "int steps = min(u_caveSkySteps, 32);");
    ExpectContains(body, "depthGap > 0.05 && depthGap < u_caveThickness");
    ExpectContains(body, "length(sampPos - ro) / u_caveSkyMaxDist");
    ExpectContains(body, "smoothstep(0.5 * u_caveThickness, u_caveThickness, depthGap)");
}

} // namespace

TEST(CanopyAmbientContract, FirstIntervalCeilingIsOccluded) {
    ExpectCanopyMirrorContract();
    for (bool floorVisible : {false, true}) {
        const auto room = [floorVisible](double distance) {
            auto sample = CanopyRoomSample(distance, 1);
            sample.valid = sample.valid && (floorVisible || distance > 1.65);
            return sample;
        };
        ASSERT_GT(room(3).gap, 1.5) << "the first coarse tap has crossed the entire band";
        const auto result = ProbeCanopy(room, 24, 1.5, 8);
        EXPECT_LT(result.visibility, 0.3);
        EXPECT_GT(result.taps, 2);
        EXPECT_LE(result.taps, 40);
    }
    const auto ceilingBeforeOpenGeometry = [](double distance) {
        auto sample = CanopyRoomSample(distance, 0.1, -0.8);
        sample.valid = sample.valid && distance > 0.8;
        return sample;
    };
    EXPECT_LT(ProbeCanopy(ceilingBeforeOpenGeometry, 24, 1.5, 8).visibility, 0.3)
        << "a back-side hit before an empty open-side probe must retain the origin bracket";
}

TEST(CanopyAmbientContract, EmptyCoarseSamplesRetainFiniteCeilingRecovery) {
    ExpectCanopyMirrorContract();
    const auto roof = [](double distance) {
        auto sample = CanopyRoomSample(distance, 2, -3);
        const double rayY = -3 + distance;
        sample.valid = rayY > 0 && rayY >= 24.0 / 60 && rayY <= 24.0 / 2.5;
        return sample;
    };
    ASSERT_FALSE(roof(3).valid);
    ASSERT_NEAR(roof(6).gap, 4.12, 0.01);
    ASSERT_NEAR(roof(9).gap, 8.94, 0.01);
    for (int steps : {8, 16}) {
        const auto result = ProbeCanopy(roof, 24, 1.5, steps);
        EXPECT_LT(result.visibility, 0.4);
        EXPECT_GT(result.taps, 3);
        EXPECT_LE(result.taps, 40);
    }
    // This finite roof queries at most 12 distances, including screen exit.
    // Recovery must resolve the same crossing even when the final thickness
    // band rejects every observed back-side hit.
    std::vector<double> reference;
    for (double thickness : {0.05, 0.12, 1.5, 8.0}) {
        std::vector<double> distances;
        const auto recordedRoof = [&](double distance) {
            distances.push_back(distance);
            return roof(distance);
        };
        const auto result = ProbeCanopy(recordedRoof, 24, thickness, 8);
        EXPECT_LE(result.taps, 40);
        if (reference.empty()) {
            reference = distances;
        }
        EXPECT_EQ(distances, reference);
        if (thickness <= 0.05) {
            EXPECT_DOUBLE_EQ(result.visibility, 1);
        }
    }
    double cutoff = 1.5;
    for (double distance : reference) {
        const auto hit = roof(distance);
        if (hit.valid && hit.gap > 0.05) {
            cutoff = std::min(cutoff, hit.gap);
        }
    }
    ASSERT_LT(cutoff, 1.5);
    const auto below = ProbeCanopy(roof, 24, cutoff - 0.0001, 8);
    const auto above = ProbeCanopy(roof, 24, cutoff + 0.0001, 8);
    EXPECT_DOUBLE_EQ(below.visibility, 1);
    EXPECT_LT(above.visibility, 1);
    EXPECT_NEAR(below.visibility, above.visibility, 0.0001);
}

TEST(CanopyAmbientContract, EmptyCoarseRecoveryRequiresObservedOverheadBandHit) {
    ExpectCanopyMirrorContract();
    for (double gap : {-1.0, 0.0, 0.05}) {
        const auto open = [gap](double distance) {
            return CanopySample{gap, 1, distance >= 6, true, 5};
        };
        const auto result = ProbeCanopy(open, 6, 1.5, 2);
        EXPECT_DOUBLE_EQ(result.visibility, 1);
        EXPECT_EQ(result.taps, 2) << "an open-side hit cannot start empty-sample recovery";
    }
    for (double rise : {-1.0, 0.0, 0.05, 5.0}) {
        const auto silhouette = [rise](double distance) {
            return CanopySample{8, 1, distance >= 6, true, rise};
        };
        const auto result = ProbeCanopy(silhouette, 6, 1.5, 2);
        EXPECT_DOUBLE_EQ(result.visibility, 1);
        EXPECT_EQ(result.taps, rise > 0 ? 10 : 2);
    }
    for (bool onScreen : {false, true}) {
        const auto interrupted = [onScreen](double distance) {
            const bool present = distance == 6;
            return CanopySample{8, 1, present, present || onScreen || distance == 3, 5};
        };
        const auto result = ProbeCanopy(interrupted, 6, 1.5, 2);
        EXPECT_DOUBLE_EQ(result.visibility, 1);
        EXPECT_EQ(result.taps, onScreen ? 10 : 2);
    }
    const auto openThenHole = [](double distance) {
        return CanopySample{
            distance <= 4.5 ? 0.0 : 8.0, 1, distance != 3 && distance != 5.25, true, 5};
    };
    const auto hole = ProbeCanopy(openThenHole, 6, 1.5, 2);
    EXPECT_DOUBLE_EQ(hole.visibility, 1);
    EXPECT_EQ(hole.taps, 4) << "a refined hole after observed open geometry still aborts";
    const auto observedBand = [](double distance) {
        return CanopySample{0.5, 1, distance == 6, true, 5};
    };
    const auto retained = ProbeCanopy(observedBand, 6, 1.5, 2);
    EXPECT_NEAR(retained.visibility, 0.06 + 0.94 / 6, 1e-12);
    EXPECT_EQ(retained.taps, 10) << "empty refinements retain an observed in-band hit";
    const auto exhausted = [](double distance) {
        return CanopySample{8, 1, distance >= 1.5, true, 5};
    };
    const auto bounded = ProbeCanopy(exhausted, 24, 1.5, 64);
    EXPECT_DOUBLE_EQ(bounded.visibility, 1);
    EXPECT_EQ(bounded.taps, 40) << "empty recovery has its own eight-read refinement budget";
    // An overhead coarse endpoint outside the band followed by refined
    // in-band foreground below the origin must not darken the fragment.
    for (double refinedRise : {-1.0, 0.0, 1.0}) {
        const auto belowOrigin = [refinedRise](double distance) {
            if (distance == 6) {
                return CanopySample{8, 1, true, true, 5};
            }
            return CanopySample{0.5, 1, distance != 3, true, refinedRise};
        };
        const auto result = ProbeCanopy(belowOrigin, 6, 1.5, 2);
        EXPECT_EQ(result.taps, 10);
        if (refinedRise > 0) {
            EXPECT_LT(result.visibility, 1) << "overhead refined band hits still occlude";
        } else {
            EXPECT_DOUBLE_EQ(result.visibility, 1)
                << "below-origin refined foreground cannot become the ceiling";
        }
    }
}

TEST(CanopyAmbientContract, RecoveryRejectsBelowOriginHitAfterObservedOpenGeometry) {
    ExpectCanopyMirrorContract();
    const auto samples = [](double distance) {
        if (distance == 6) {
            return CanopySample{8, 1, true, true, 5};
        }
        return CanopySample{distance <= 4.5 ? 0.0 : 0.5, 1, distance != 3, true, -1};
    };
    const auto result = ProbeCanopy(samples, 6, 1.5, 2);
    EXPECT_DOUBLE_EQ(result.visibility, 1);
    EXPECT_EQ(result.taps, 4);
}

TEST(CanopyAmbientContract, EmptyRecoveryRetainsCoarseHitAcrossForegroundThenSky) {
    ExpectCanopyMirrorContract();
    // Perspective ray from (0,-3,-12): empty at 3 m, an overhead band hit
    // at 6 m, unrelated foreground at 4.5 m, then only empty refinements.
    const auto samples = [](double distance) {
        const double rayY = distance - 3;
        const double gap = distance == 6 ? 0.8 : 8.0;
        const double scale = 1 - gap / std::hypot(rayY, 12);
        const double rise = rayY * scale + 3;
        return CanopySample{gap,
                            std::hypot(rise, 12 * (1 - scale)),
                            distance == 6 || distance == 4.5,
                            std::abs(rayY) <= 12 / std::sqrt(3.0),
                            rise};
    };
    ASSERT_FALSE(samples(3).valid);
    const auto coarse = samples(6);
    ASSERT_TRUE(coarse.valid);
    ASSERT_GT(coarse.surfaceRise, 0);
    ASSERT_GT(coarse.gap, 0.05);
    ASSERT_LT(coarse.gap, 1.5);
    ASSERT_GT(samples(4.5).gap, 1.5);
    ASSERT_GT(samples(4.5).surfaceRise, 0);
    ASSERT_FALSE(samples(3.75).valid);
    // Independent base contribution for the only in-band coarse sample.
    const double ramp = (coarse.gap - 0.75) / 0.75;
    const double baseOcclusion =
        (1 - coarse.surfaceDistance / 24) * (1 - ramp * ramp * (3 - 2 * ramp));
    ASSERT_GT(baseOcclusion, 0.7);
    const auto result = ProbeCanopy(samples, 24, 1.5, 8);
    EXPECT_GE(result.occlusion, baseOcclusion);
    EXPECT_NEAR(result.visibility, 1 - 0.94 * baseOcclusion, 1e-12);
    EXPECT_EQ(result.taps, 11) << "three coarse reads and eight recovery refinement reads";
}

TEST(CanopyAmbientContract, EmptyRecoveryOnlyAddsToCoarseContribution) {
    ExpectCanopyMirrorContract();
    // All cases replace or interrupt the first midpoint, followed by a hole.
    // Include weaker/stronger band hits, both band boundaries, below-origin
    // geometry, missing data and projection exit. Storage is fixed at 9 cases.
    for (const auto& midpoint : std::array<CanopySample, 9>{{
             {8, 1, true, true, 5},
             {1.4, 5, true, true, 5},
             {0.5, 1, true, true, 5},
             {0.05, 1, true, true, 5},
             {1.5, 1, true, true, 5},
             {0.5, 1, true, true, 0},
             {0, 1, true, true, 5},
             {0, 0, false, true, 0},
             {0, 0, false, false, 0},
         }}) {
        SCOPED_TRACE(midpoint.gap);
        SCOPED_TRACE(midpoint.valid);
        SCOPED_TRACE(midpoint.onScreen);
        const auto samples = [&](double distance) {
            if (distance == 6) {
                return CanopySample{0.8, 5, true, true, 5};
            }
            if (distance == 4.5) {
                return midpoint;
            }
            return CanopySample{0, 0, false, true, 0};
        };
        const double ramp = (0.8 - 0.75) / 0.75;
        const double baseOcclusion = (1 - 5.0 / 6) * (1 - ramp * ramp * (3 - 2 * ramp));
        const auto result = ProbeCanopy(samples, 6, 1.5, 2);
        EXPECT_GE(result.occlusion, baseOcclusion);
        EXPECT_LE(result.taps, 10);
        if (midpoint.gap == 0.5 && midpoint.surfaceRise > 0) {
            EXPECT_GT(result.occlusion, baseOcclusion)
                << "refinement can still add a stronger observed contribution";
        } else {
            EXPECT_NEAR(result.visibility, 1 - 0.94 * baseOcclusion, 1e-12);
        }
    }
}

TEST(CanopyAmbientContract, EmptyRecoveryUsesSavedOpenEndpoint) {
    ExpectCanopyMirrorContract();
    const auto samples = [](double distance) {
        return CanopySample{distance == 6 ? 8.0 : 0.5, 1, distance != 3, true, 1};
    };
    const auto result = ProbeCanopy(samples, 6, 1.5, 2);
    EXPECT_NEAR(result.visibility, 0.06 + 0.94 / 6, 1e-12);
    EXPECT_EQ(result.taps, 10);
    EXPECT_DOUBLE_EQ(ProbeCanopy(samples, 6, 1.5, 2, false).visibility, 1);
}

TEST(CanopyAmbientContract, OrdinaryRefinementRetainsCoarseHitAcrossForegroundThenSky) {
    ExpectCanopyMirrorContract();
    // Open geometry at 3 m, an in-band ceiling at 6 m, foreground at 4.5 m,
    // then a hole at 3.75 m: the foreground must not erase the observed ceiling.
    const auto samples = [](double distance) {
        const double gap = distance == 3 ? 0 : distance == 6 ? 0.5 : 8;
        return CanopySample{gap, 1, distance != 3.75, true, 1};
    };
    ASSERT_TRUE(samples(3).valid);
    ASSERT_LE(samples(3).gap, 0.05);
    ASSERT_GT(samples(6).gap, 0.05);
    ASSERT_LT(samples(6).gap, 1.5);
    ASSERT_GT(samples(4.5).gap, 1.5);
    ASSERT_FALSE(samples(3.75).valid);
    const auto result = ProbeCanopy(samples, 6, 1.5, 2);
    EXPECT_NEAR(result.occlusion, 1 - 1.0 / 6, 1e-12);
    EXPECT_NEAR(result.visibility, 0.06 + 0.94 / 6, 1e-12);
    EXPECT_EQ(result.taps, 4) << "two coarse reads and two ordinary refinement reads";
}

TEST(CanopyAmbientContract, OrdinaryRefinementOnlyAddsToCoarseContribution) {
    ExpectCanopyMirrorContract();
    // Fixed 9-case matrix covers replacement hits, both band boundaries,
    // open geometry, missing data and projection exit, then missing data.
    for (const auto& midpoint : std::array<CanopySample, 9>{{
             {8, 1, true, true, 5},
             {1.4, 5, true, true, 5},
             {0.5, 1, true, true, 5},
             {0.05, 1, true, true, 5},
             {1.5, 1, true, true, 5},
             {0.5, 1, true, true, 0},
             {0, 1, true, true, 5},
             {0, 0, false, true, 0},
             {0, 0, false, false, 0},
         }}) {
        SCOPED_TRACE(midpoint.gap);
        SCOPED_TRACE(midpoint.surfaceRise);
        SCOPED_TRACE(midpoint.valid);
        SCOPED_TRACE(midpoint.onScreen);
        for (bool firstInterval : {false, true}) {
            SCOPED_TRACE(firstInterval);
            const auto samples = [&](double distance) {
                if (distance == 6) {
                    return CanopySample{0.8, 5, true, true, 5};
                }
                if (distance == 3 && !firstInterval) {
                    return CanopySample{0, 1, true, true, 1};
                }
                if (distance == (firstInterval ? 3 : 4.5)) {
                    return midpoint;
                }
                return CanopySample{0, 0, false, true, 0};
            };
            const double ramp = (0.8 - 0.75) / 0.75;
            const double coarseOcclusion = (1 - 5.0 / 6) * (1 - ramp * ramp * (3 - 2 * ramp));
            const auto result = ProbeCanopy(samples, 6, 1.5, firstInterval ? 1 : 2);
            const double refinedOcclusion = CanopyOcclusion(midpoint, 6, 1.5);
            EXPECT_NEAR(result.occlusion, std::max(coarseOcclusion, refinedOcclusion), 1e-12);
            EXPECT_GE(result.occlusion, coarseOcclusion);
            EXPECT_LE(result.taps, firstInterval ? 9 : 4);
        }
    }
}

TEST(CanopyAmbientContract, OrdinaryRefinementWithoutBandHitRemainsOpen) {
    ExpectCanopyMirrorContract();
    // Fixed boundaries include the self-bias and thickness cutoff. Neither a
    // coarse endpoint nor a replacement outside the band may add occlusion.
    for (double coarseGap : {0.0, 0.05, 1.5, 8.0}) {
        for (bool missing : {false, true}) {
            SCOPED_TRACE(coarseGap);
            SCOPED_TRACE(missing);
            const auto samples = [=](double distance) {
                const double gap = distance == 3 ? 0 : distance == 6 ? coarseGap : 8;
                return CanopySample{gap, 1, !missing || distance != 3.75, true, 1};
            };
            const auto result = ProbeCanopy(samples, 6, 1.5, 2);
            EXPECT_DOUBLE_EQ(result.visibility, 1);
            EXPECT_DOUBLE_EQ(result.occlusion, 0);
            const int expectedTaps = coarseGap <= 0.05 ? 2 : missing ? 4 : 10;
            EXPECT_EQ(result.taps, expectedTaps);
        }
    }
}

TEST(CanopyAmbientContract, RefinedRecoveryRejectsForegroundBelowElevatedOrigin) {
    ExpectCanopyMirrorContract();
    // Scalar rise is measured from the biased fragment, not world y=0.
    const auto samples = [](double distance) {
        return CanopySample{
            distance == 6 ? 8.0 : 0.5, 1, distance != 3, true, distance == 6 ? 5.0 : -1.0};
    };
    const auto result = ProbeCanopy(samples, 6, 1.5, 2);
    EXPECT_DOUBLE_EQ(result.visibility, 1);
    EXPECT_EQ(result.taps, 10);
}

TEST(CanopyAmbientContract, EmptyRecoveryCannotStarveLaterRealRoofCrossing) {
    ExpectCanopyMirrorContract();
    int roofTaps = 0;
    int recoveryTaps = 0;
    const auto samples = [&](double distance) {
        if (distance == 3) {
            return CanopySample{0, 0, false, true, 0};
        }
        if (distance == 6) {
            return CanopySample{8, 6, true, true, 5};
        }
        if (distance < 6) {
            ++recoveryTaps;
            return CanopySample{0, 0, false, true, 0};
        }
        if (distance > 9 && distance < 12) {
            ++roofTaps;
        }
        return CanopySample{distance - 10, 5, true, true, 5};
    };
    const auto base = ProbeCanopy(samples, 12, 1.5, 4, false);
    EXPECT_NEAR(base.visibility, 0.06 + 0.94 * 5 / 12, 1e-12);
    EXPECT_EQ(base.taps, 12);
    roofTaps = 0;
    recoveryTaps = 0;
    const auto result = ProbeCanopy(samples, 12, 1.5, 4);
    EXPECT_DOUBLE_EQ(result.visibility, base.visibility);
    EXPECT_EQ(roofTaps, 8);
    EXPECT_EQ(recoveryTaps, 8);
    EXPECT_EQ(result.taps, 20);
}

TEST(CanopyAmbientContract, IndependentBudgetsHaveTightFixedLookupBounds) {
    ExpectCanopyMirrorContract();
    for (int requested : {1, 2, 3, 32, 64}) {
        SCOPED_TRACE(requested);
        const int steps = std::min(requested, 32);
        const auto samples = [steps](double distance) {
            const double emptyDistance = steps == 2 ? 3 : 6;
            const bool laterEmpty = distance >= 12 && std::fmod(distance, 6.0) == 0;
            return CanopySample{8, 1, distance != emptyDistance && !laterEmpty, true, 1};
        };
        const auto result = ProbeCanopy(samples, 3.0 * steps, 1.5, requested);
        EXPECT_DOUBLE_EQ(result.visibility, 1);
        EXPECT_EQ(result.taps, steps + (steps <= 2 ? 8 : 16));
    }
}

TEST(CanopyAmbientContract, CrossingWeightsAreContinuousAtThicknessCutoff) {
    ExpectCanopyMirrorContract();
    // Tune the ceiling so the second coarse gap straddles 1.5 m. The first
    // coarse sample is in front of the ceiling on both sides of the cutoff.
    const double rayY = -1.65 + 6;
    const double rayDepth = std::hypot(rayY, 12);
    double visibility[2]{};
    int index = 0;
    for (double gap : {1.499, 1.501}) {
        const double ceilingHeight = rayY * (1 - gap / rayDepth);
        const auto room = [ceilingHeight](double distance) {
            return CanopyRoomSample(distance, ceilingHeight);
        };
        ASSERT_LE(room(3).gap, 0);
        ASSERT_NEAR(room(6).gap, gap, 1e-12);
        const auto result = ProbeCanopy(room, 24, 1.5, 8);
        EXPECT_LT(result.visibility, 0.4);
        EXPECT_LE(result.taps, 40);
        visibility[index++] = result.visibility;
    }
    EXPECT_NEAR(visibility[0], visibility[1], 0.005);
}

TEST(CanopyAmbientContract, InvalidRefinementAndExhaustedBudgetDoNotInventHits) {
    ExpectCanopyMirrorContract();
    for (double missingDistance : {4.5, 3.75}) {
        for (bool onScreen : {false, true}) {
            const auto missing = [onScreen, missingDistance](double distance) {
                const bool present = distance != missingDistance;
                return CanopySample{distance <= 3 ? 0.0 : 8.0, 1, present, present || onScreen, 1};
            };
            const auto result = ProbeCanopy(missing, 6, 1.5, 2);
            EXPECT_DOUBLE_EQ(result.visibility, 1);
            const int validTaps = missingDistance == 4.5 ? 2 : 3;
            EXPECT_EQ(result.taps, validTaps + (onScreen ? 1 : 0));
        }
    }
    const auto emptyOriginInterval = [](double distance) {
        return CanopySample{8, 1, distance == 3, true, 1};
    };
    const auto empty = ProbeCanopy(emptyOriginInterval, 3, 1.5, 1);
    EXPECT_DOUBLE_EQ(empty.visibility, 1) << "empty probes cannot invent a hit inside the band";
    EXPECT_EQ(empty.taps, 9);
    const auto originHole = [](double distance) {
        return CanopySample{distance <= 1.5 ? 0.0 : 8.0, 1, distance != 2.25, true, 1};
    };
    const auto hole = ProbeCanopy(originHole, 3, 1.5, 1);
    EXPECT_DOUBLE_EQ(hole.visibility, 1)
        << "a hole after observed open geometry invalidates the origin bracket";
    EXPECT_EQ(hole.taps, 3);
    const auto stripes = [](double distance) {
        const auto band = static_cast<int>(std::floor(distance / 0.75 + 0.5));
        return CanopySample{band % 2 == 0 ? 8.0 : -80.0, 1, true, true, 1};
    };
    const auto exhausted = ProbeCanopy(stripes, 24, 1.5, 64);
    EXPECT_DOUBLE_EQ(exhausted.visibility, 1);
    EXPECT_EQ(exhausted.taps, 40);
    const auto laterHit = [](double distance) {
        const double gap = distance < 1.125 || (distance > 1.5 && distance <= 2.25) ? -80
                           : distance > 2.25 && distance <= 3                       ? 0.5
                                                                                    : 8;
        return CanopySample{gap, 1, true, true, 1};
    };
    const auto retained = ProbeCanopy(laterHit, 24, 1.5, 32);
    EXPECT_LT(retained.visibility, 0.2)
        << "an observed in-band hit survives exhaustion of the shared refinement budget";
    EXPECT_EQ(retained.taps, 40);
    const auto interruptedHit = [](double distance) {
        return CanopySample{distance <= 3 ? 0 : 0.5, 1, distance != 4.5, true, 1};
    };
    const auto interrupted = ProbeCanopy(interruptedHit, 6, 1.5, 2);
    EXPECT_NEAR(interrupted.visibility, 0.06 + 0.94 / 6, 1e-12)
        << "missing refinement data retains an already observed in-band sample";
    EXPECT_EQ(interrupted.taps, 3);
    const auto room = [](double distance) {
        return CanopyRoomSample(distance, 1);
    };
    for (double invalid : {0.0, -1.0}) {
        EXPECT_EQ(ProbeCanopy(room, invalid, 1.5, 8).taps, 0);
        EXPECT_EQ(ProbeCanopy(room, 24, invalid, 8).taps, 0);
    }
    for (int invalid : {0, -1}) {
        EXPECT_EQ(ProbeCanopy(room, 24, 1.5, invalid).taps, 0);
    }
}

TEST(CanopyAmbientContract, BiasAndMissingSamplesPreserveThicknessAcceptance) {
    ExpectCanopyMirrorContract();
    const auto shallowFront = [](double distance) {
        return CanopySample{distance <= 3 ? 0.03 : 0.5, 1, true, true, 1};
    };
    const auto crossing = ProbeCanopy(shallowFront, 6, 1.5, 2);
    EXPECT_NEAR(crossing.visibility, 0.06 + 0.94 / 6, 1e-12);
    EXPECT_EQ(crossing.taps, 10) << "a positive gap below the self-bias is still an open bracket";
    for (double gap : {-0.1, 0.01, 0.05, 0.8, 1.4, 1.5, 1.6}) {
        const auto unbracketed = [gap](double distance) {
            return CanopySample{gap, 1, distance != 1.5, true, 1};
        };
        const auto result = ProbeCanopy(unbracketed, 3, 1.5, 2);
        EXPECT_EQ(result.taps, gap > 0.05 ? 10 : 2)
            << "only back-side geometry can recover after an empty coarse tap";
        if (gap > 0.05 && gap < 1.5) {
            EXPECT_LT(result.visibility, 1);
        } else {
            EXPECT_DOUBLE_EQ(result.visibility, 1);
        }
    }
}

TEST(FarWorldShadowContract, SubmissionPredicateAllowsReplayStateAndRejectsDrawAccess) {
    for (const char* source : {
             "shadow_ctx.frozen_replay = m_far_world_paired;",
             "#include \"../FarWorldReplay.h\"",
             "PreserveReplayObject(ReplayObjectKind::LayerFramebuffer, m_shadow_map.fbo_id);",
             "other_m_far_world->Submit(camera, prepare);",
             "m_farlod_state.draw();",
             "other_far_world_renderer().Submit(camera, prepare);",
             "other_legacy_far_compatibility()->draw();",
             "submit_ladder_state();",
             "SubmitSelectedFarWorldReplay();",
             "DrawFarVolumeGpuReplay();",
             "OtherFarWorldRenderer::Submit(camera, prepare);",
             "FarLodSystemState::draw();",
         }) {
        SCOPED_TRACE(source);
        EXPECT_FALSE(HasFarSubmissionAccess(source));
    }
    for (const char* source : {
             "m_far_world->Submit(camera, prepare);",
             "m_far_world -> Submit(camera, prepare);",
             "m_far_world\n\t. Submit(camera, prepare);",
             "m_farlod->draw();",
             "m_farlod \t. draw();",
             "far_world_renderer().Submit(camera, prepare);",
             "far_world_renderer \n().Submit(camera, prepare);",
             "legacy_far_compatibility()->draw();",
             "legacy_far_compatibility \n()->draw();",
             "input.submit_ladder (prepare);",
             "SubmitSelectedFarWorld (input, prepare);",
             "DrawFarVolumeGpu (allocation, driver);",
             "driver.DrawOwnedFarDrawRecords();",
             "driver.DrawOwnedPooledTileRecord(slot, 3, 0);",
             "FarWorldRenderer::Submit(camera, prepare);",
             "FarLodSystem \n\t:: draw();",
             "FarLodSystem \t:: draw();",
         }) {
        SCOPED_TRACE(source);
        EXPECT_TRUE(HasFarSubmissionAccess(source));
    }
}

TEST(FarWorldShadowContract, ProductionCascadesHaveOnlyLiveAndGlassInputs) {
    const auto input = ReadShader("src/luminumbra_client/rendering/RenderInputs.h");
    const auto shadow_input = ExtractBlock(input, "struct ShadowPassInput");
    ASSERT_FALSE(shadow_input.empty());
    ExpectContains(shadow_input, "SubmitTerrainChunksFn submit_terrain;");
    EXPECT_EQ(shadow_input.find("FarWorld"), std::string::npos);
    EXPECT_EQ(shadow_input.find("FarLod"), std::string::npos);
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto stage = ExtractBlock(pipeline, "void RenderPipeline::execute_stage_shadow(");
    ASSERT_FALSE(stage.empty());
    ExpectContains(stage, "shadow_input.submit_terrain = make_terrain_submitter();");
    EXPECT_FALSE(HasFarSubmissionAccess(stage));
    // Owner handoffs and class-qualified calls added inside this stage must trip
    // the same source-contract predicate, including dereferences and aliases.
    const auto before_closing_brace = stage.substr(0, stage.size() - 1);
    for (const char* mutation : {
             "m_far_world -> Submit(camera, prepare);",
             "(*m_far_world).Submit(camera, prepare);",
             "auto& far = *m_far_world; far.Submit(camera, prepare);",
             "helper(*m_far_world, camera, prepare);",
             "helper(m_far_world, camera, prepare);",
             "helper(m_far_world.get(), camera, prepare);",
             "m_farlod -> draw();",
             "(*m_farlod).draw();",
             "auto& far = *m_farlod; far.draw();",
             "helper(*m_farlod, camera, prepare);",
             "helper(m_farlod, camera, prepare);",
             "helper(m_farlod.get(), camera, prepare);",
             "legacy_far_compatibility()->draw();",
             "auto* far = legacy_far_compatibility(); far->draw();",
             "helper(legacy_far_compatibility(), camera, prepare);",
             "FarWorldRenderer::Submit(camera, prepare);",
             "FarLodSystem::draw();",
             "DrawFarVolumeGpu(allocation, driver);",
         }) {
        SCOPED_TRACE(mutation);
        EXPECT_TRUE(HasFarSubmissionAccess(before_closing_brace + "\n" + mutation + "\n}"));
    }
    EXPECT_FALSE(HasFarSubmissionAccess("#include \"../FarWorldReplay.h\"\n"
                                        "PreserveReplayObject(kind, id);"));
    EXPECT_FALSE(HasFarSubmissionAccess("shadow_ctx.frozen_replay = m_far_world_paired;"));
    EXPECT_TRUE(HasFarSubmissionAccess("#include \"../FarWorldReplay.h\"\n"
                                       "m_far_world -> Submit(camera, prepare);"));
    EXPECT_TRUE(HasFarSubmissionAccess("shadow_ctx.frozen_replay = m_far_world_paired;\n"
                                       "m_far_world -> Submit(camera, prepare);"));
    EXPECT_TRUE(HasFarSubmissionAccess("FarWorldRenderer* owner;"));
    EXPECT_TRUE(HasFarSubmissionAccess("FarLodSystem* owner;"));
    const auto live =
        ExtractBlock(pipeline, "SubmitTerrainChunksFn RenderPipeline::make_terrain_submitter(");
    ExpectContains(live, "CullHierarchical");
    ExpectContains(live, "draw_chunks_mdi");
    EXPECT_FALSE(HasFarSubmissionAccess(live));
    const auto pass = ReadShader("src/luminumbra_client/rendering/passes/ShadowPass.cpp");
    ExpectContains(pass, "i < ShadowMap::CASCADE_COUNT");
    ExpectContains(pass, "input.submit_terrain(cascade_planes)");
    EXPECT_FALSE(HasFarSubmissionAccess(pass));
}

} // namespace

TEST(FarWorldWaterContract, ProductionWaterUsesIndependentReadinessAndCombinedSubmission) {
    const auto fragment = ReadShader("res/shaders/g_buffer.frag");
    ExpectContains(fragment, "materialId == 200u ? 2 : 1");
    ExpectContains(fragment, "farLiveOwns(local, fs_in.MaterialID)");
    ExpectContains(fragment, "(u_farLiveCells[lo].w & readiness) != 0");
    ExpectContains(fragment, "case 200u: albedo = vec3(0.018, 0.065, 0.11);");
    const auto pipeline = ReadShader("src/luminumbra_client/rendering/RenderPipeline.cpp");
    ExpectContains(pipeline, "upload.water_snapshot_version = chunk.water_mesh_version;");
    // Drawing and ownership must certify the retained presentation, even while
    // the current snapshot is waiting for adoption. Check calls within their
    // owning functions without depending on local names or line wrapping.
    const auto draw = ExtractBlock(pipeline, "void RenderPipeline::execute_stage_opaque_snapshot(");
    ExpectContains(draw, "m_water_draw_preparation.prepare(renderable_chunk_snapshots,");
    const auto builder = ReadShader("src/luminumbra_client/rendering/DrawPreparation.h");
    const auto assembly = ExtractBlock(builder, "void prepare(");
    EXPECT_TRUE(
        std::regex_search(assembly, std::regex(R"(\.\s*PresentedLadderWaterEligible\s*\()")));
    ExpectContains(assembly, "m_input.draw_items.push_back(");
    const auto water = ExtractBlock(pipeline, "void RenderPipeline::execute_stage_water(");
    ExpectContains(water, "const auto& water_input = m_water_draw_preparation.input();");
    EXPECT_TRUE(std::regex_search(water, std::regex(R"(water_ctx\s*,\s*water_input\s*,)")));
    const auto prepare = ExtractBlock(pipeline, "void RenderPipeline::prepare_frame(");
    EXPECT_TRUE(
        std::regex_search(prepare, std::regex(R"(\.\s*SetPresentedLadderWaterUpload\s*\()")));
    const auto header = ReadShader("src/luminumbra_client/rendering/rhi/SceneStorage.h");
    const auto eligibility = ExtractBlock(header, "bool PresentedLadderWaterEligible(");
    EXPECT_TRUE(std::regex_search(
        eligibility,
        std::regex(
            R"(return\s+LadderWaterPassEligible\s*\(\s*mesh_version\s*,\s*mesh_version\s*,)"
            R"(\s*element_count\s*,\s*LadderUploadValid\s*\(\s*\)\s*,\s*enabled\s*\)\s*;)")));
    const auto ownership = ExtractBlock(header, "void SetPresentedLadderWaterUpload(");
    EXPECT_TRUE(std::regex_search(
        ownership,
        std::regex(
            R"(\bSetLadderWaterUpload\s*\(\s*upload\s*,\s*mesh_version\s*,\s*enabled\s*\))")));
    const auto pass = ReadShader("src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    ExpectContains(pass, "stats.far_water_indices += far_stats.water_indices;");
}
