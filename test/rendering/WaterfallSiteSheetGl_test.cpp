#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "../support/WorldgenTestData.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/DiagnosticDrawTable.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/PixelIo.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/SceneSurvey.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/WaterVisibility.h"
#include "luminumbra_client/rendering/WaterfallWater.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "pass_resource_probe.h"
#include "rhi_program_probe.h"

#include <gtest/gtest.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr int kWidth = 320;
constexpr int kHeight = 180;
constexpr std::size_t kPixelCount = std::size_t{kWidth} * kHeight;
constexpr std::size_t kPixelBytes = kPixelCount * 3;
constexpr int kChannelThreshold = 6;
constexpr int kTickCount = kSurveyWaterTicks;
constexpr std::array kDepthTicks{1, 2, 3, 5, 10, 20, 30};
// Surface admission covers up to 625 columns; settled presentation retains the
// game's eight-upload lane budgets and may need several frames per column.
constexpr int kSettleFrames = 256;
constexpr std::size_t kChordSteps = 16;
constexpr std::size_t kFloatsPerSite = 72;

class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            error_ = "glfwInit failed";
            return;
        }
        initialized_ = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window_ = glfwCreateWindow(kWidth, kHeight, "waterfall site sheet", nullptr, nullptr);
        if (!window_) {
            error_ = "glfwCreateWindow failed";
            return;
        }
        glfwMakeContextCurrent(window_);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            error_ = "gladLoadGLLoader failed";
            return;
        }
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        ready_ = true;
    }
    ~HiddenGlContext() {
        if (window_) {
            glfwDestroyWindow(window_);
        }
        if (initialized_) {
            glfwTerminate();
        }
    }
    bool ready() const {
        return ready_;
    }
    const std::string& error() const {
        return error_;
    }

private:
    GLFWwindow* window_ = nullptr;
    bool initialized_ = false;
    bool ready_ = false;
    std::string error_;
};

struct PresentationClockGuard {
    Client::PresentationClock saved = Client::presentation_clock();
    PresentationClockGuard() {
        Client::presentation_clock().set_capture_tick(0, 30);
    }
    ~PresentationClockGuard() {
        Client::presentation_clock() = saved;
    }
};

struct DepthSample {
    glm::vec3 position{0.0f};
    float terrain_y = 0.0f;
    float surface_y = 0.0f;
    float depth = 0.0f;
    bool water_grid = false;
    bool operator==(const DepthSample&) const = default;
};

struct GeneratedSample {
    glm::vec3 position{0.0f};
    float river_influence = 0.0f;
    float seed_depth = 0.0f;
    bool operator==(const GeneratedSample&) const = default;
};

struct TickDepthSample {
    int tick = 0;
    DepthSample crest{};
    bool operator==(const TickDepthSample&) const = default;
};

struct SiteCensus {
    std::size_t total = 0;
    std::size_t seed_depth_ge_0_005 = 0;
    std::size_t seed_depth_ge_0_05 = 0;
    std::size_t seed_depth_ge_0_25 = 0;
    float influence_min = 0.0f;
    float influence_median = 0.0f;
    float influence_max = 0.0f;
    bool operator==(const SiteCensus&) const = default;
};

struct ChordSample {
    glm::vec3 position{0.0f};
    float terrain_y = 0.0f;
};

struct PixelBounds {
    int x_begin = kWidth;
    int y_begin = kHeight;
    int x_end = 0;
    int y_end = 0;
};

struct SiteMeasurement {
    std::size_t site_index = 0;
    WaterfallSite site{};
    std::array<glm::vec3, 8> corners{};
    std::array<DepthSample, 4> first_depths{}, ticked_depths{};
    std::array<GeneratedSample, 4> generated_samples{};
    std::vector<TickDepthSample> crest_depth_by_tick;
    WaterfallPass::SheetDiagnostic first_diagnostic{}, ticked_diagnostic{};
    WaterfallSheetDefects flags = WATERFALL_SHEET_HEALTHY;
    std::array<ChordSample, kChordSteps * 3> chord{};
    float buried_fraction = 0.0f;
    float max_burial_depth = 0.0f;
    float max_center_burial_depth = 0.0f;
    PixelBounds bounds{};
    std::size_t control_pixel_difference = 0;
    std::size_t cancelled_pixel_difference = 0;
    std::size_t outlet_pixels = 0;
    std::size_t slope_pixels = 0;
    std::size_t draped_pixels = 0;
    std::size_t sheet_pixel_coverage = 0;
    std::size_t pool_pixel_coverage = 0;
    std::uint64_t ticks_advanced = 0;
    bool artifacts_written = false;
};

DepthSample SampleLiveDepth(const Systems::SHIELD_WorldSystem& world, const glm::vec3& position) {
    DepthSample sample;
    sample.position = position;
    sample.terrain_y = world.GetTerrainHeightAt(position.x, position.z);
    const auto cell = LiveWaterCellAt(world, position);
    sample.surface_y = cell ? cell->surface_y : sample.terrain_y;
    sample.depth = cell ? static_cast<float>(cell->depth_mm) * 0.001f : 0.0f;
    sample.water_grid = cell.has_value();
    return sample;
}

std::array<DepthSample, 4> SampleDepths(const Systems::SHIELD_WorldSystem& world,
                                        const WaterfallSite& site) {
    const glm::vec3 flow(site.flow_dir.x, 0.0f, site.flow_dir.y);
    const std::array positions{
        site.crest, site.crest - flow * 8.0f, site.foot, site.foot + flow * 8.0f};
    std::array<DepthSample, 4> samples{};
    for (std::size_t index = 0; index < samples.size(); ++index) {
        samples[index] = SampleLiveDepth(world, positions[index]);
    }
    return samples;
}

std::array<GeneratedSample, 4> SampleGeneratedDepths(const Systems::SHIELD_WorldSystem& world,
                                                     const WaterfallSite& site) {
    const glm::vec3 flow(site.flow_dir.x, 0.0f, site.flow_dir.y);
    constexpr std::array distances{0.0f, 4.0f, 8.0f, 16.0f};
    std::array<GeneratedSample, 4> samples{};
    for (std::size_t index = 0; index < samples.size(); ++index) {
        auto& sample = samples[index];
        sample.position = site.crest - flow * distances[index];
        const float x = sample.position.x;
        const float z = sample.position.z;
        sample.river_influence = world.RiverInfluenceAt(x, z);
        sample.seed_depth =
            std::max(0.0f, world.WaterLevelAt(x, z) - world.GetTerrainHeightAt(x, z));
    }
    return samples;
}

SiteCensus MeasureCensus(const Systems::SHIELD_WorldSystem& world,
                         const std::vector<WaterfallSite>& sites) {
    SiteCensus census;
    census.total = sites.size();
    // The caller bounds the baked set to 4096 sites before this CPU-only scan.
    std::vector<float> influences;
    influences.reserve(sites.size());
    for (const auto& site : sites) {
        const float x = site.crest.x;
        const float z = site.crest.z;
        const float depth =
            std::max(0.0f, world.WaterLevelAt(x, z) - world.GetTerrainHeightAt(x, z));
        census.seed_depth_ge_0_005 += depth >= 0.005f ? 1U : 0U;
        census.seed_depth_ge_0_05 += depth >= 0.05f ? 1U : 0U;
        census.seed_depth_ge_0_25 += depth >= 0.25f ? 1U : 0U;
        influences.push_back(world.RiverInfluenceAt(x, z));
    }
    if (!influences.empty()) {
        std::sort(influences.begin(), influences.end());
        census.influence_min = influences.front();
        census.influence_max = influences.back();
        const std::size_t midpoint = influences.size() / 2;
        census.influence_median = influences[midpoint];
        if (influences.size() % 2 == 0) {
            census.influence_median = (influences[midpoint - 1] + influences[midpoint]) * 0.5f;
        }
    }
    return census;
}

void MeasureChord(const Systems::SHIELD_WorldSystem& world, SiteMeasurement& data) {
    // The first four corners are the baked sheet, the last four its pool.
    // Sample exactly 16 points on each of the centre, left and right chords.
    const auto& points = data.corners;
    const std::array tops{(points[0] + points[1]) * 0.5f, points[0], points[1]};
    const std::array bottoms{(points[2] + points[3]) * 0.5f, points[2], points[3]};
    std::size_t buried = 0;
    for (std::size_t edge = 0; edge < tops.size(); ++edge) {
        for (std::size_t step = 0; step < kChordSteps; ++step) {
            const float fraction = static_cast<float>(step) / static_cast<float>(kChordSteps - 1);
            auto& sample = data.chord[edge * kChordSteps + step];
            sample.position = glm::mix(tops[edge], bottoms[edge], fraction);
            sample.terrain_y = world.GetTerrainHeightAt(sample.position.x, sample.position.z);
            const float burial = std::max(0.0f, sample.terrain_y - sample.position.y);
            data.max_burial_depth = std::max(data.max_burial_depth, burial);
            if (edge == 0) {
                data.max_center_burial_depth = std::max(data.max_center_burial_depth, burial);
                if (burial > 0.25f) {
                    ++buried;
                }
            }
        }
    }
    data.buried_fraction = static_cast<float>(buried) / static_cast<float>(kChordSteps);
}

Camera SurveyCamera(const Systems::SHIELD_WorldSystem& world, const WaterfallSite& site) {
    const glm::vec3 midpoint = (site.crest + site.foot) * 0.5f;
    Camera camera;
    camera.Position = midpoint +
                      SurveyWaterfallDownstream(site) * (16.0f + site.drop_height * 1.1f) +
                      glm::vec3(0.0f, site.drop_height * 0.45f + 4.0f, 0.0f);
    camera.Position.y = std::max(
        camera.Position.y, world.GetTerrainHeightAt(camera.Position.x, camera.Position.z) + 2.5f);
    const glm::vec3 direction = glm::normalize(midpoint - camera.Position);
    camera.Yaw = glm::degrees(std::atan2(direction.z, direction.x));
    camera.Pitch = glm::degrees(std::asin(glm::clamp(direction.y, -1.0f, 1.0f)));
    camera.updateCameraVectors();
    return camera;
}

void SettleUploads(RenderPipeline& pipeline, world::GameSession& session, const Camera& camera) {
    // No simulation or world updates in this variable-length presentation loop.
    // Thus upload throughput cannot change how much water evolution is measured.
    // Settled presentation draws (and so reaches the bounded top updater) only
    // after a frame whose uploads were all submitted; count those frames.
    const auto top_frames = (pipeline.waterfall_sites().size() + 15) / 16;
    std::size_t visiting_frames = 0;
    for (int frame = 0; frame < kSettleFrames; ++frame) {
        if (pipeline.render_uploads_settled()) {
            ++visiting_frames;
        }
        pipeline.render_frame(session.GetRegistry(),
                              *session.GetWorldSystem(),
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled);
        // Let the bounded top updater visit every baked site after world changes.
        if (visiting_frames >= top_frames && pipeline.render_uploads_settled()) {
            return;
        }
    }
    FAIL() << "Mesh uploads did not settle in " << kSettleFrames << " frames";
}

void ProjectBounds(const Camera& camera, SiteMeasurement& data) {
    // TAAU is disabled and render scale is 1: these are the pipeline's unjittered
    // output-sized matrices, with finite reversed Z and GL_ZERO_TO_ONE depth.
    const auto transform = camera.GetProjectionMatrix(kWidth, kHeight) * camera.GetViewMatrix();
    for (const auto& corner : data.corners) {
        const glm::vec4 clip = transform * glm::vec4(corner, 1.0f);
        ASSERT_TRUE(std::isfinite(clip.x) && std::isfinite(clip.y) && std::isfinite(clip.w));
        ASSERT_GT(clip.w, 0.0f) << "Survey sheet/pool corner is behind the camera";
        const float x = (std::clamp(clip.x / clip.w, -1.0f, 1.0f) + 1.0f) * 0.5f * kWidth;
        const float y = (std::clamp(clip.y / clip.w, -1.0f, 1.0f) + 1.0f) * 0.5f * kHeight;
        data.bounds.x_begin = std::min(data.bounds.x_begin, static_cast<int>(std::floor(x)));
        data.bounds.y_begin = std::min(data.bounds.y_begin, static_cast<int>(std::floor(y)));
        data.bounds.x_end = std::max(data.bounds.x_end, static_cast<int>(std::ceil(x)));
        data.bounds.y_end = std::max(data.bounds.y_end, static_cast<int>(std::ceil(y)));
    }
}

std::vector<unsigned char> ReadBackbuffer() {
    // Fixed 320x180 RGB8 buffers: 172800 bytes per readback, without size products
    // derived from runtime input. glReadPixels waits for completion before use.
    std::vector<unsigned char> pixels(kPixelBytes);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glReadPixels(0, 0, kWidth, kHeight, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    return pixels;
}

int PixelDifference(const std::vector<unsigned char>& first,
                    const std::vector<unsigned char>& second,
                    std::size_t offset) {
    int difference = 0;
    for (std::size_t channel = 0; channel < 3; ++channel) {
        difference = std::max(difference,
                              std::abs(static_cast<int>(first[offset + channel]) -
                                       static_cast<int>(second[offset + channel])));
    }
    return difference;
}

// Compare the water pass's surviving fragments with the opaque hillside, independent
// of water colour or foam. Positions in attachment zero are in view space. Use
// adjacent samples on the same face, ignoring sky and silhouette jumps.
void MeasureSlopeCoverage(const RenderPipeline& pipeline,
                          const Camera& camera,
                          SiteMeasurement& data) {
    const auto& water = pipeline.water_visibility_mask();
    ASSERT_TRUE(water.valid());
    ASSERT_EQ(water.width, kWidth);
    ASSERT_EQ(water.height, kHeight);
    EXPECT_GT(water.visible_pixels_in_target(), 0u);
    // The outlet fills the lower right of the site 18 frame. Look for actual
    // water fragments there even when a single exposed strip evades colour
    // classification. The visibility mask uses bottom-up rows.
    if (data.site_index == 18) {
        for (int y = 0; y < kHeight / 10; ++y) {
            for (int x = 7 * kWidth / 10; x < kWidth; ++x) {
                data.outlet_pixels +=
                    water.pixels[static_cast<std::size_t>(y * kWidth + x)] != 0 ? 1u : 0u;
            }
        }
    }
    std::vector<glm::vec4> positions(kPixelCount);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pipeline.gbuffer()));
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_FLOAT, positions.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    const auto view_to_world = glm::inverse(camera.GetViewMatrix());
    const auto& site = data.site;
    const glm::vec2 across(-site.flow_dir.y, site.flow_dir.x);
    for (int y = 0; y < kHeight - 1; ++y) {
        for (int x = 0; x < kWidth - 1; ++x) {
            const auto index = static_cast<std::size_t>(y * kWidth + x);
            const auto& p = positions[index];
            const glm::vec3 point(view_to_world * glm::vec4(glm::vec3(p), 1.0f));
            const glm::vec2 offset(point.x - site.crest.x, point.z - site.crest.z);
            // Inspect elevated banks within the reach, at least one channel width
            // off the centreline. The waterfall and its pool are legitimate water.
            const float along = glm::dot(offset, site.flow_dir);
            if (p.z >= 0.0f || point.y < site.foot.y + 0.25f * site.drop_height ||
                along < -site.run_length || along > site.run_length ||
                std::abs(glm::dot(offset, across)) < site.width || glm::length(offset) > 24.0f)
                continue;
            const glm::vec3 dx(positions[index + 1] - p);
            const glm::vec3 dy(positions[index + kWidth] - p);
            const auto normal = glm::mat3(view_to_world) * glm::cross(dx, dy);
            // A slope of at least 30 degrees. Exclude discontinuities over one metre.
            if (glm::length(dx) > 1.0f || glm::length(dy) > 1.0f ||
                std::abs(normal.y) >= 0.8660254f * glm::length(normal))
                continue;
            ++data.slope_pixels;
            data.draped_pixels += water.pixels[index] != 0 ? 1u : 0u;
        }
    }
}

void MeasureCoverage(RenderPipeline& pipeline,
                     world::GameSession& session,
                     const Camera& camera,
                     int run,
                     SiteMeasurement& data,
                     const WaterfallPass::PreparedGeometry& geometry) {
    const auto sheet = pipeline.waterfall_sheet_diagnostic(data.site_index);
    data.corners[0].y = data.corners[1].y = sheet.top_y;
    data.corners[2].y = data.corners[3].y = sheet.foot_y;
    for (std::size_t i = 4; i < data.corners.size(); ++i)
        data.corners[i].y = sheet.foot_y + 0.10f;
    ASSERT_NO_FATAL_FAILURE(ProjectBounds(camera, data));
    const auto render = [&] {
        pipeline.render_frame(session.GetRegistry(),
                              *session.GetWorldSystem(),
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled);
    };
    render();
    const auto control = ReadBackbuffer();
    pipeline.set_water_visibility_capture_enabled(true);
    render();
    const auto with_sheet = ReadBackbuffer();
    ASSERT_NO_FATAL_FAILURE(MeasureSlopeCoverage(pipeline, camera, data));
    pipeline.set_water_visibility_capture_enabled(false);
    const auto audit = pipeline.measure_water_horizon(camera.Position);
    EXPECT_GT(audit.triangles, 0u);
    EXPECT_EQ(audit.unaudited_chunks, 0u);
    EXPECT_EQ(audit.near_vertical_triangles, 0u);
    data.ticked_diagnostic = pipeline.waterfall_sheet_diagnostic(data.site_index);
    const auto& crest = data.ticked_depths[0];
    data.flags = ClassifyWaterfallSheet(data.ticked_diagnostic.top_y,
                                        crest.terrain_y,
                                        data.ticked_diagnostic.live_factor,
                                        data.ticked_diagnostic.sheet_draws,
                                        crest.water_grid,
                                        crest.surface_y);
    // Isolate just this site's six sheet vertices, then just its pool. Keeping
    // every other draw in both controls excludes neighbouring waterfalls. A
    // shared XZ makes a triangle degenerate even when the height updater runs.
    auto masked = geometry;
    const auto hide = [&](std::size_t first_vertex) {
        for (std::size_t i = first_vertex; i < first_vertex + 6; ++i) {
            const auto offset = data.site_index * kFloatsPerSite + i * 6;
            masked.vertices[offset] = data.site.foot.x;
            masked.vertices[offset + 2] = data.site.foot.z;
        }
        pipeline.begin_waterfall_adoption(masked);
        bool adopted = false;
        for (int attempt = 0; attempt < 64 && !adopted; ++attempt)
            adopted = pipeline.adopt_waterfalls();
        ASSERT_TRUE(adopted);
        ASSERT_NO_FATAL_FAILURE(SettleUploads(pipeline, session, camera));
    };
    ASSERT_NO_FATAL_FAILURE(hide(0));
    render();
    const auto without_sheet = ReadBackbuffer();
    render();
    const auto cancelled_control = ReadBackbuffer();
    ASSERT_NO_FATAL_FAILURE(hide(6));
    render();
    const auto without_pool = ReadBackbuffer();
    render();
    const auto pool_control = ReadBackbuffer();
    std::vector<unsigned char> difference(kPixelBytes, 0);
    // At most 320x180 pixels, three channels each. A pixel counts only if both
    // controls are stable and its removal delta exceeds both noise and 6 RGB8.
    for (int y = data.bounds.y_begin; y < data.bounds.y_end; ++y) {
        for (int x = data.bounds.x_begin; x < data.bounds.x_end; ++x) {
            const auto offset =
                (static_cast<std::size_t>(y) * kWidth + static_cast<std::size_t>(x)) * 3;
            const int noise = std::max(PixelDifference(control, with_sheet, offset),
                                       PixelDifference(without_sheet, cancelled_control, offset));
            const int pool_noise =
                std::max(PixelDifference(without_sheet, cancelled_control, offset),
                         PixelDifference(without_pool, pool_control, offset));
            if (pool_noise <= kChannelThreshold &&
                PixelDifference(without_sheet, without_pool, offset) >
                    kChannelThreshold + pool_noise)
                ++data.pool_pixel_coverage;
            const int delta = PixelDifference(with_sheet, without_sheet, offset);
            if (noise > kChannelThreshold) {
                ++data.control_pixel_difference;
            }
            if (delta > kChannelThreshold) {
                ++data.cancelled_pixel_difference;
            }
            if (noise <= kChannelThreshold && delta > kChannelThreshold + noise) {
                ++data.sheet_pixel_coverage;
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    difference[offset + channel] = 255;
                }
            }
        }
    }
    const auto directory = fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "waterfall_site_sheet";
    const auto stem = "run_" + std::to_string(run) + "_site_" + std::to_string(data.site_index);
    // Do not assert until the site's measurements have been printed by the caller.
    const bool wrote_with =
        WritePixelBufferPpm(directory / (stem + "_with.ppm"), kWidth, kHeight, with_sheet);
    const bool wrote_without =
        WritePixelBufferPpm(directory / (stem + "_without.ppm"), kWidth, kHeight, without_sheet);
    const bool wrote_difference =
        WritePixelBufferPpm(directory / (stem + "_difference.ppm"), kWidth, kHeight, difference);
    data.artifacts_written = wrote_with && wrote_without && wrote_difference;
}

Json VectorData(const glm::vec3& value) {
    return Json::array({value.x, value.y, value.z});
}

Json DepthData(const DepthSample& sample) {
    return {{"position", VectorData(sample.position)},
            {"terrain_y", sample.terrain_y},
            {"live_surface_y", sample.surface_y},
            {"depth", sample.depth},
            {"water_grid", sample.water_grid}};
}

Json DepthData(const std::array<DepthSample, 4>& samples) {
    Json result = Json::array();
    for (const auto& sample : samples) {
        result.push_back(DepthData(sample));
    }
    return result;
}

Json DiagnosticData(const WaterfallPass::SheetDiagnostic& diagnostic) {
    return {{"live_factor", diagnostic.live_factor},
            {"top_y", diagnostic.top_y},
            {"foot_y", diagnostic.foot_y},
            {"sheet_draws", diagnostic.sheet_draws},
            {"frame_sheet_draws", diagnostic.frame_sheet_draws}};
}

void PrintMeasurement(int run,
                      const SiteMeasurement& data,
                      const SiteCensus& census,
                      bool include_census) {
    Json chord = Json::array();
    for (const auto& sample : data.chord) {
        chord.push_back({{"chord_position", VectorData(sample.position)},
                         {"chord_y", sample.position.y},
                         {"terrain_y", sample.terrain_y}});
    }
    Json generated = Json::array();
    for (const auto& sample : data.generated_samples) {
        generated.push_back({{"position", VectorData(sample.position)},
                             {"river_influence", sample.river_influence},
                             {"seed_depth", sample.seed_depth}});
    }
    Json tick_depths = Json::array();
    for (const auto& sample : data.crest_depth_by_tick) {
        tick_depths.push_back({{"tick", sample.tick}, {"crest", DepthData(sample.crest)}});
    }
    Json output{{"run", run},
                {"site_index", data.site_index},
                {"crest", VectorData(data.site.crest)},
                {"foot", VectorData(data.site.foot)},
                {"drop", data.site.drop_height},
                {"width", data.site.width},
                {"run_length", data.site.run_length},
                {"lake_outlet", data.site.lake_outlet},
                {"top_y", data.ticked_diagnostic.top_y},
                {"bed_y", data.ticked_depths[0].terrain_y},
                {"crest_grid", data.ticked_depths[0].water_grid},
                {"flags", static_cast<std::uint32_t>(data.flags)},
                {"generated_samples_crest_upstream_4_8_16", generated},
                {"crest_depth_by_tick", tick_depths},
                {"ticks_advanced", data.ticks_advanced},
                {"first",
                 {{"diagnostic", DiagnosticData(data.first_diagnostic)},
                  {"depth_samples", DepthData(data.first_depths)}}},
                {"ticked",
                 {{"diagnostic", DiagnosticData(data.ticked_diagnostic)},
                  {"depth_samples", DepthData(data.ticked_depths)}}},
                {"buried_fraction", data.buried_fraction},
                {"max_burial_depth", data.max_burial_depth},
                {"max_center_burial_depth", data.max_center_burial_depth},
                {"chord_center_left_right", chord},
                {"pixel_bounds",
                 {data.bounds.x_begin, data.bounds.y_begin, data.bounds.x_end, data.bounds.y_end}},
                {"control_pixel_difference", data.control_pixel_difference},
                {"cancelled_pixel_difference", data.cancelled_pixel_difference},
                {"outlet_pixels", data.outlet_pixels},
                {"slope_pixels", data.slope_pixels},
                {"draped_pixels", data.draped_pixels},
                {"artifacts_written", data.artifacts_written},
                {"sheet_pixel_coverage", data.sheet_pixel_coverage},
                {"pool_pixel_coverage", data.pool_pixel_coverage}};
    if (include_census) {
        output["site_census"] = {{"total", census.total},
                                 {"seed_depth_ge_0_005", census.seed_depth_ge_0_005},
                                 {"seed_depth_ge_0_05", census.seed_depth_ge_0_05},
                                 {"seed_depth_ge_0_25", census.seed_depth_ge_0_25},
                                 {"crest_influence_min", census.influence_min},
                                 {"crest_influence_median", census.influence_median},
                                 {"crest_influence_max", census.influence_max}};
    }
    std::cout << "WaterfallSiteSheetGl " << output.dump() << std::endl;
}

// Per-site checks on a finished measurement; split out to keep RunScenario readable.
void ExpectHealthySheet(const SiteMeasurement& data) {
    EXPECT_GE(data.ticks_advanced, static_cast<std::uint64_t>(kTickCount));
    EXPECT_GT(data.ticked_diagnostic.sheet_draws, 0U);
    EXPECT_GT(data.sheet_pixel_coverage, 0U);
    EXPECT_GT(data.pool_pixel_coverage, 0U);
    for (const auto& sample : data.ticked_depths)
        EXPECT_TRUE(sample.water_grid);
    // The lip and channel on both sides carry renderable water. A thin
    // landing can be shallower than the water mesher's five centimetres.
    for (const auto sample : {0u, 1u, 3u})
        EXPECT_GT(data.ticked_depths[sample].depth, 0.05f);
    const auto& landing = data.ticked_depths[2];
    EXPECT_NEAR(
        data.ticked_diagnostic.foot_y, std::max(landing.terrain_y, landing.surface_y), 0.15f);
    const auto& crest = data.ticked_depths[0];
    const float supported_y =
        crest.water_grid ? std::max(crest.terrain_y, crest.surface_y) : crest.terrain_y;
    EXPECT_NEAR(data.ticked_diagnostic.top_y, supported_y, 0.15f);
    EXPECT_EQ(data.flags, WATERFALL_SHEET_HEALTHY);
    if (data.site_index == 13) {
        EXPECT_GT(data.slope_pixels, 1000u);
        EXPECT_LT(data.draped_pixels * 10u, data.slope_pixels);
    } else if (data.site_index == 18) {
        constexpr auto outlet_area = (kHeight / 10) * (kWidth - 7 * kWidth / 10);
        EXPECT_GT(data.outlet_pixels * 10u, outlet_area * 9u);
    }
}

void RunScenario(int run, std::array<SiteMeasurement, 2>& results, SiteCensus& census) {
    TestSupport::ScopedTempFile temporary("waterfall-sheet-", ".root");
    const auto root = temporary.Path().parent_path();
    const fs::path source(LUMINUMBRA_SOURCE_ROOT);
    const fs::path preset("worlds/atlas/presets/default.json");
    fs::create_directories((root / preset).parent_path());
    fs::copy_file(source / preset, root / preset);
    TestSupport::CopyWorldgenTestData(source, root);
    JobSystem jobs;
    jobs.startup(2);
    world::GameSession session;
    session.SetJobSystem(&jobs);
    session.SetRootPath(Filesystem::GenericPathString(root) + "/");
    ASSERT_TRUE(session.CreateWorld("WaterfallSheet", "424242", "default"));
    ASSERT_TRUE(session.FiniteHydrologyEnabled());
    auto* world_system = session.GetWorldSystem();
    ASSERT_NE(world_system, nullptr);
    world_system->debug_set_streaming_radius_cap(8);
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    luminumbra::core::ResolvedGraphics graphics;
    graphics.values.shadow_resolution = 1024;
    graphics.values.volumetric_quality = 0;
    graphics.values.grass_enabled = false;
    ASSERT_TRUE(pipeline.apply_graphics(graphics));
    ASSERT_TRUE(pipeline.startup(kWidth, kHeight, source));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_render_scale(1.0f);
    pipeline.set_auto_exposure_metered(false);
    pipeline.set_time_of_day(0.14f);
    pipeline.set_water_mesh_audit(true);
    pipeline.prepare_waterfalls(*world_system);
    ASSERT_FALSE(pipeline.waterfall_sites().empty());
    ASSERT_LE(pipeline.waterfall_sites().size(), 4096U);
    census = MeasureCensus(*world_system, pipeline.waterfall_sites());
    EXPECT_EQ(census.seed_depth_ge_0_005, census.total);
    EXPECT_EQ(census.seed_depth_ge_0_05, census.total);
    // Default admission is 5 cm; retain the former full-depth invariant on an
    // explicitly strict survey rather than requiring every drawable lip to be full.
    WaterfallDetectParams strict;
    strict.min_crest_water_depth = 0.25f;
    const auto strict_census =
        MeasureCensus(*world_system, DetectWaterfalls(*world_system, strict));
    EXPECT_GT(strict_census.total, 0U);
    EXPECT_EQ(strict_census.seed_depth_ge_0_25, strict_census.total);
    EXPECT_GE(census.total, strict_census.total);
    // Admission now includes shallow (5 cm to 25 cm) crests whose generated water
    // can legitimately drain once the simulation runs, retiring their sheet. This
    // measurement asserts that a healthy sheet keeps drawing after ticks. The survey
    // selection ranks full-depth crests first, so it must pick only those here.
    const auto selected =
        SelectSurveyWaterfalls(pipeline.waterfall_sites(), [&](const WaterfallSite& site) {
            return std::max(0.0f,
                            world_system->WaterLevelAt(site.crest.x, site.crest.z) -
                                world_system->GetTerrainHeightAt(site.crest.x, site.crest.z));
        });
    ASSERT_EQ(selected.count, results.size());
    ASSERT_EQ(selected.indices[0], 13u);
    ASSERT_EQ(selected.indices[1], 18u);
    for (std::size_t rank = 0; rank < selected.count; ++rank) {
        const auto& site = pipeline.waterfall_sites().at(selected.indices[rank]);
        EXPECT_GE(world_system->WaterLevelAt(site.crest.x, site.crest.z) -
                      world_system->GetTerrainHeightAt(site.crest.x, site.crest.z),
                  kWaterfallFullCrestDepth);
    }
    // Read the exact CPU bake, including its pool placement, without submitting
    // extra GL geometry. Retain it for the sheet and pool isolation controls.
    const auto geometry = pipeline.build_waterfall_geometry(*world_system);
    ASSERT_EQ(geometry.sites.size(), pipeline.waterfall_sites().size());
    ASSERT_EQ(geometry.vertices.size() % kFloatsPerSite, 0U);
    ASSERT_EQ(geometry.vertices.size() / kFloatsPerSite, geometry.sites.size());
    for (std::size_t rank = 0; rank < selected.count; ++rank) {
        auto& data = results[rank];
        data.site_index = selected.indices[rank];
        data.site = pipeline.waterfall_sites().at(data.site_index);
        data.generated_samples = SampleGeneratedDepths(*world_system, data.site);
        // Triangles: TL, BL, BR, TL, BR, TR for sheet, then pool. Eight corners.
        constexpr std::array<std::size_t, 8> vertex_indices{0, 5, 1, 2, 6, 11, 7, 8};
        for (std::size_t corner = 0; corner < vertex_indices.size(); ++corner) {
            const auto offset = data.site_index * kFloatsPerSite + vertex_indices[corner] * 6;
            data.corners[corner] = {geometry.vertices.at(offset),
                                    geometry.vertices.at(offset + 1),
                                    geometry.vertices.at(offset + 2)};
        }
        MeasureChord(*world_system, data);
    }
    // Default detection has fewer than 4096 sites; bound restore work to 64
    // adoption calls (at most 19 geometry pages and 24 spray emitters).
    ASSERT_LE(geometry.sites.size(), 4096U);
    for (std::size_t rank = 0; rank < selected.count; ++rank) {
        auto& data = results[rank];
        SCOPED_TRACE(data.site_index);
        if (rank != 0) {
            // A bounded copy preserves the reference bake for repeated adoption.
            pipeline.begin_waterfall_adoption(geometry);
            bool adopted = false;
            for (int attempt = 0; attempt < 64 && !adopted; ++attempt) {
                adopted = pipeline.adopt_waterfalls();
            }
            ASSERT_TRUE(adopted);
        }
        Camera camera = SurveyCamera(*world_system, data.site);
        std::cout << "SurveyCamera " << data.site_index << " " << VectorData(camera.Position).dump()
                  << " yaw=" << camera.Yaw << " pitch=" << camera.Pitch << '\n';
        const Vec3 anchor(camera.Position);
        // The 128 m resident radius contains camera, crest, foot and all probes.
        for (const auto& sample : SampleDepths(*world_system, data.site)) {
            const glm::vec2 delta(sample.position.x - anchor.x, sample.position.z - anchor.z);
            ASSERT_LT(glm::length(delta), 7.0f * CHUNK_SIZE_X);
        }
        world_system->update(session.GetRegistry(), anchor, session.GetPhysicsSystem());
        ASSERT_TRUE(
            world_system->EnsureSurfaceReadyNear(anchor, session.GetPhysicsSystem(), 12, 4));
        world_system->wait_for_streaming_jobs();
        ASSERT_NO_FATAL_FAILURE(SettleUploads(pipeline, session, camera));
        data.first_depths = SampleDepths(*world_system, data.site);
        data.first_diagnostic = pipeline.waterfall_sheet_diagnostic(data.site_index);
        session.SetLocalPlayerSimulationPosition(data.site.crest, true);
        const std::array anchors{data.site.crest};
        ASSERT_TRUE(session.SetHostSimulationAnchors(anchors));
        const auto tick_before = session.GetSimulationTickCount();
        // Exactly seven samples per site; sampling adds no simulation or world updates.
        data.crest_depth_by_tick.reserve(kDepthTicks.size());
        for (int tick = 0; tick < kTickCount; ++tick) {
            world_system->update(session.GetRegistry(), anchor, session.GetPhysicsSystem());
            world_system->wait_for_streaming_jobs();
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            world_system->wait_for_streaming_jobs();
            if (std::find(kDepthTicks.begin(), kDepthTicks.end(), tick + 1) != kDepthTicks.end()) {
                data.crest_depth_by_tick.push_back(
                    {.tick = tick + 1, .crest = SampleLiveDepth(*world_system, data.site.crest)});
            }
        }
        const auto tick_after = session.GetSimulationTickCount();
        data.ticks_advanced = tick_after >= tick_before ? tick_after - tick_before : 0;
        ASSERT_NO_FATAL_FAILURE(SettleUploads(pipeline, session, camera));
        data.ticked_depths = SampleDepths(*world_system, data.site);
        ASSERT_NO_FATAL_FAILURE(MeasureCoverage(pipeline, session, camera, run, data, geometry));
        PrintMeasurement(run, data, census, rank == 0);
        EXPECT_EQ(data.crest_depth_by_tick.size(), kDepthTicks.size());
        EXPECT_TRUE(data.artifacts_written) << "Could not write waterfall coverage artifacts";
        EXPECT_FALSE(session.GetRegionSchedulerFault().has_value());
        ExpectHealthySheet(data);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    world_system->wait_for_streaming_jobs();
}

TEST(WaterfallSiteSheetGl, ExecuteSubmitsUploadedCrestAfterLiveTopMoves) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    Systems::SHIELD_WorldSystem world_system(nullptr, nullptr, params, 777);
    Systems::WaterSystem water(nullptr, &world_system);
    const auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world_system.adopt_streamed_chunk(chunk));
    const float bed = world_system.GetTerrainHeightAt(0.5f, 4.5f);
    const float landing = world_system.GetTerrainHeightAt(0.5f, 0.5f);
    ASSERT_LT(landing, bed);
    WaterfallPass pass;
    pass.init_shader(fs::path(LUMINUMBRA_SOURCE_ROOT));
    ASSERT_TRUE(pass.shader());
    ASSERT_TRUE(pass.shader()->IsValid());
    WaterfallPass::PreparedGeometry geometry;
    geometry.sites.resize(1);
    geometry.sites[0].crest = {0.5f, bed + 3.82f, 4.5f};
    geometry.sites[0].foot = {0.5f, landing, 0.5f};
    geometry.vertices.resize(kFloatsPerSite, 0.0f);
    for (const auto vertex : std::array<std::size_t, 3>{0, 3, 5}) {
        geometry.vertices[vertex * 6 + 1] = bed + 0.4f;
    }
    pass.begin_adoption(std::move(geometry));
    ASSERT_TRUE(pass.adopt_next(nullptr, {}));
    Camera camera;
    RenderContext draw_context;
    draw_context.camera = &camera;
    draw_context.screen_width = kWidth;
    draw_context.screen_height = kHeight;
    const auto program = RenderProbe::Program(pass.shader()->handle());
    const GLint crest_location = glGetUniformLocation(program, "u_crest_y");
    const GLint foot_location = glGetUniformLocation(program, "u_foot_y");
    ASSERT_GE(crest_location, 0);
    ASSERT_GE(foot_location, 0);
    // Raising and lowering both exceed the upload threshold; the generated lip
    // stays fixed, so reading GL catches the original misplaced foam band.
    for (const float depth : {0.4f, 0.8f, 0.1f}) {
        std::fill(chunk->water_depth_mm.begin(),
                  chunk->water_depth_mm.end(),
                  static_cast<std::int32_t>(std::lround(depth * 1000.0f)));
        std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed + depth);
        // The first four metres of the column contain the lower landing.
        std::fill_n(
            chunk->water_level_data.begin(), chunk->water_level_data.size() / 4, landing + depth);
        pass.update_liveness(world_system, nullptr);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-2, -3);
        glEnable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        pass.execute(draw_context);
        ASSERT_EQ(pass.sheet_diagnostic(0).sheet_draws, 1U);
        EXPECT_TRUE(glIsEnabled(GL_POLYGON_OFFSET_FILL));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        GLint state = -1;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state);
        EXPECT_EQ(state, 0);
        glGetIntegerv(GL_POLYGON_OFFSET_FACTOR, &state);
        EXPECT_EQ(state, 0);
        glGetIntegerv(GL_POLYGON_OFFSET_UNITS, &state);
        EXPECT_EQ(state, 0);
        glGetIntegerv(GL_BLEND_SRC_RGB, &state);
        EXPECT_EQ(state, GL_SRC_ALPHA);
        glGetIntegerv(GL_BLEND_DST_RGB, &state);
        EXPECT_EQ(state, GL_ONE_MINUS_SRC_ALPHA);
        float crest_y = 0.0f;
        float foot_y = 0.0f;
        glGetUniformfv(program, crest_location, &crest_y);
        glGetUniformfv(program, foot_location, &foot_y);
        EXPECT_FLOAT_EQ(crest_y, bed + depth);
        EXPECT_FLOAT_EQ(crest_y, pass.sheet_diagnostic(0).top_y);
        EXPECT_NE(crest_y, pass.waterfall_sites()[0].crest.y);
        EXPECT_FLOAT_EQ(foot_y, landing + depth);
        EXPECT_FLOAT_EQ(foot_y, pass.sheet_diagnostic(0).foot_y);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// One baked site over a generated river chunk. The caller picks the water depth that decides
// whether the sheet is live; the pass keeps its real program until the test resets it.
struct SingleSiteScene {
    explicit SingleSiteScene(float depth)
        : world_system(nullptr, nullptr, Params(), 777)
        , water(nullptr, &world_system)
        , chunk(std::make_shared<Chunk>(IVec3(0, 0, 0))) {
        water.InitializeGeneratedWater(*chunk);
        adopted = world_system.adopt_streamed_chunk(chunk);
        const float bed = world_system.GetTerrainHeightAt(0.5f, 0.5f);
        pass.init_shader(fs::path(LUMINUMBRA_SOURCE_ROOT));
        WaterfallPass::PreparedGeometry geometry;
        geometry.sites.resize(1);
        geometry.sites[0].crest = {0.5f, bed + 3.82f, 0.5f};
        geometry.sites[0].foot = {0.5f, bed - 3.0f, 4.5f};
        geometry.vertices.resize(kFloatsPerSite, 0.0f);
        for (const auto vertex : std::array<std::size_t, 3>{0, 3, 5}) {
            geometry.vertices[vertex * 6 + 1] = bed + 0.4f;
        }
        pass.begin_adoption(std::move(geometry));
        adopted = adopted && pass.adopt_next(nullptr, {});
        std::fill(chunk->water_depth_mm.begin(),
                  chunk->water_depth_mm.end(),
                  static_cast<std::int32_t>(std::lround(depth * 1000.0f)));
        std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed + depth);
        pass.update_liveness(world_system, nullptr);
        draw_context.camera = &camera;
        draw_context.screen_width = kWidth;
        draw_context.screen_height = kHeight;
    }
    static Systems::TerrainGenParams Params() {
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.height_offset = 200.0f;
        params.base_amplitude = params.peaks_amplitude = 0.0f;
        params.continental_spline = {{-1, 0}, {1, 0}};
        params.rivers_enabled = true;
        params.river_pv_min = -2.0f;
        params.river_pv_max = 2.0f;
        return params;
    }
    Systems::SHIELD_WorldSystem world_system;
    Systems::WaterSystem water;
    std::shared_ptr<Chunk> chunk;
    WaterfallPass pass;
    Camera camera;
    RenderContext draw_context;
    bool adopted = false;
};

// Executes with a capture installed and reports whether the pass left coverage complete. The
// capture never attaches a deferred frame here, so only the coverage table and refusal count.
bool CapturedExecuteKeepsCoverage(SingleSiteScene& scene, std::string& json) {
    DiagnosticTargets targets;
    DiagnosticDrawTable table;
    GBufferDiagnosticCapture capture(targets, table);
    EXPECT_NO_THROW(scene.pass.execute(scene.draw_context));
    json = table.json();
    return table.complete_coverage() && !capture.refused();
}
} // namespace

TEST(WaterfallSiteSheetGl, MissingProgramRefusesLiveSheetsInsteadOfCertifyingTheCapture) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    SingleSiteScene scene(0.8f);
    ASSERT_TRUE(scene.adopted);
    ASSERT_TRUE(scene.pass.shader()->IsValid());
    scene.pass.execute(scene.draw_context);
    // The sheet is live, so the missing program would omit a visible draw.
    ASSERT_EQ(scene.pass.sheet_diagnostic(0).sheet_draws, 1U);
    scene.pass.reset_shader();
    std::string json;
    EXPECT_FALSE(CapturedExecuteKeepsCoverage(scene, json));
    EXPECT_NE(json.find("waterfall_shader_unavailable"), std::string::npos) << json;
    EXPECT_EQ(scene.pass.sheet_diagnostic(0).sheet_draws, 0U);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(WaterfallSiteSheetGl, MissingProgramRefusesOnlyWhenACaptureWouldHaveSeenALiveSheet) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    {
        // Extinguished sheet: the draw loop would skip it, so nothing is omitted.
        SingleSiteScene dry(-5.0f);
        ASSERT_TRUE(dry.adopted);
        dry.pass.execute(dry.draw_context);
        ASSERT_EQ(dry.pass.sheet_diagnostic(0).sheet_draws, 0U);
        dry.pass.reset_shader();
        std::string json;
        EXPECT_TRUE(CapturedExecuteKeepsCoverage(dry, json));
        EXPECT_EQ(json.find("waterfall_shader_unavailable"), std::string::npos) << json;
    }
    {
        // No capture: the same live scene with a missing program stays a silent no-op.
        SingleSiteScene live(0.8f);
        ASSERT_TRUE(live.adopted);
        live.pass.reset_shader();
        EXPECT_NO_THROW(live.pass.execute(live.draw_context));
        EXPECT_EQ(live.pass.sheet_diagnostic(0).sheet_draws, 0U);
    }
    {
        // No baked sites: there is nothing to attribute.
        WaterfallPass empty;
        RenderContext draw_context;
        Camera camera;
        draw_context.camera = &camera;
        draw_context.screen_width = kWidth;
        draw_context.screen_height = kHeight;
        DiagnosticTargets targets;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(targets, table);
        EXPECT_NO_THROW(empty.execute(draw_context));
        EXPECT_TRUE(table.complete_coverage());
        EXPECT_EQ(table.json().find("waterfall_shader_unavailable"), std::string::npos);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(WaterfallSiteSheetGl, TallestBakedSitesDrawAtTheirTerrainAfterSessionTicksDeterministically) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    PresentationClockGuard clock;
    std::array<SiteMeasurement, 2> first{}, replay{};
    SiteCensus first_census{}, replay_census{};
    ASSERT_NO_FATAL_FAILURE(RunScenario(0, first, first_census));
    ASSERT_NO_FATAL_FAILURE(RunScenario(1, replay, replay_census));
    EXPECT_EQ(replay_census, first_census);
    for (std::size_t rank = 0; rank < first.size(); ++rank) {
        SCOPED_TRACE(rank);
        const auto& expected = first[rank];
        const auto& actual = replay[rank];
        EXPECT_EQ(actual.site_index, expected.site_index);
        EXPECT_EQ(actual.site.crest, expected.site.crest);
        EXPECT_EQ(actual.site.foot, expected.site.foot);
        EXPECT_EQ(actual.first_diagnostic.sheet_draws, expected.first_diagnostic.sheet_draws);
        EXPECT_EQ(actual.first_diagnostic.frame_sheet_draws,
                  expected.first_diagnostic.frame_sheet_draws);
        EXPECT_EQ(actual.first_diagnostic.live_factor, expected.first_diagnostic.live_factor);
        EXPECT_EQ(actual.ticked_diagnostic.sheet_draws, expected.ticked_diagnostic.sheet_draws);
        EXPECT_EQ(actual.ticked_diagnostic.frame_sheet_draws,
                  expected.ticked_diagnostic.frame_sheet_draws);
        EXPECT_EQ(actual.ticked_diagnostic.live_factor, expected.ticked_diagnostic.live_factor);
        EXPECT_EQ(actual.first_diagnostic.top_y, expected.first_diagnostic.top_y);
        EXPECT_EQ(actual.ticked_diagnostic.top_y, expected.ticked_diagnostic.top_y);
        EXPECT_EQ(actual.ticked_diagnostic.foot_y, expected.ticked_diagnostic.foot_y);
        EXPECT_EQ(actual.flags, expected.flags);
        EXPECT_EQ(actual.first_depths, expected.first_depths);
        EXPECT_EQ(actual.ticked_depths, expected.ticked_depths);
        EXPECT_EQ(actual.generated_samples, expected.generated_samples);
        EXPECT_EQ(actual.crest_depth_by_tick, expected.crest_depth_by_tick);
        EXPECT_EQ(actual.buried_fraction, expected.buried_fraction);
        EXPECT_EQ(actual.max_burial_depth, expected.max_burial_depth);
        EXPECT_EQ(actual.max_center_burial_depth, expected.max_center_burial_depth);
        EXPECT_EQ(actual.ticks_advanced, expected.ticks_advanced);
        // Driver rasterization need not be bit-identical; both complete runs
        // must independently exceed the same stable-pixel threshold of zero.
        EXPECT_GT(expected.sheet_pixel_coverage, 0U);
        EXPECT_GT(actual.sheet_pixel_coverage, 0U);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
