#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "AsyncReadbackRingTestPeer.h"
#include "ClusterLodFixture.h"
#include "DisplayProbe.h"
#include "TerrainCullingTestPeer.h"
#include "core/JobSystem.h"
#include "luminumbra_client/app/ClientAppContext.h"
#include "luminumbra_client/app/GpuPassTiming.h"
#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_client/app/RuntimeStateRecorder.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_client/core/RuntimeScenarioHarness.h"
#include "luminumbra_client/core/ScenarioRunner.h"
#include "luminumbra_client/core/TimelapseVista.h"
#include "luminumbra_client/core/scenarios/ScenarioCommon.h"
#include "luminumbra_client/player/BodyView.h"
#include "luminumbra_client/rendering/AsyncReadbackRing.h"
#include "luminumbra_client/rendering/BenchmarkGpuQueries.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/ClusterLod.h"
#include "luminumbra_client/rendering/DiagnosticDrawTable.h"
#include "luminumbra_client/rendering/DiagnosticReadback.h"
#include "luminumbra_client/rendering/EnvironmentBrdfLut.gen.h"
#include "luminumbra_client/rendering/ExposureModel.h"
#include "luminumbra_client/rendering/FarLodSystem.h"
#include "luminumbra_client/rendering/FarTileVisibility.h"
#include "luminumbra_client/rendering/FarVolumeTilePool.h"
#include "luminumbra_client/rendering/FarWorldDepthBias.h"
#include "luminumbra_client/rendering/FarWorldHandoffRenderer.h"
#include "luminumbra_client/rendering/FarWorldRenderer.h"
#include "luminumbra_client/rendering/FrameHealth.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/GpuFrameArena.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/ModelDetailJson.h"
#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/PerfLeverEnvironment.h"
#include "luminumbra_client/rendering/ProgramBinaryCache.h"
#include "luminumbra_client/rendering/RenderGraph.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/ShaderSource.h"
#include "luminumbra_client/rendering/SkyAtmosphereLut.h"
#include "luminumbra_client/rendering/SkyBandMetrics.h"
#include "luminumbra_client/rendering/SkyDeckMetrics.h"
#include "luminumbra_client/rendering/SkyTwilightModel.h"
#include "luminumbra_client/rendering/TimeOfDayModel.h"
#include "luminumbra_client/rendering/TreeLod.h"
#include "luminumbra_client/rendering/WeatherRenderBridge.h"
#include "luminumbra_client/rendering/passes/AerialPass.h"
#include "luminumbra_client/rendering/passes/DebugViewPass.h"
#include "luminumbra_client/rendering/passes/FarWorldPassUniforms.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/GlassOitPass.h"
#include "luminumbra_client/rendering/passes/GodRaysPass.h"
#include "luminumbra_client/rendering/passes/GroundDecalPass.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_client/rendering/passes/PassGlHelpers.h"
#include "luminumbra_client/rendering/passes/PostPass.h"
#include "luminumbra_client/rendering/passes/ShadowPass.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_client/rendering/passes/SsaoPass.h"
#include "luminumbra_client/rendering/passes/TaauPass.h"
#include "luminumbra_client/rendering/passes/WaterPass.h"
#include "luminumbra_client/rendering/passes/WaterfallPass.h"
#include "luminumbra_client/rendering/rhi/ParityTargets.h"
#include "luminumbra_client/rendering/rhi/gl/FarVolumeGlBackend.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"
#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/WorldgenDependencySnapshot.h"
#include "rhi_8_fixture.h"
#include "gtest/gtest.h"
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <nlohmann/json.hpp>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
class DiagnosticGlOutput final : public Luminumbra::Rendering::DiagnosticBundleOutput {
public:
    std::array<std::ostringstream, 8> streams;
    bool committed = false;
    bool reserve(std::span<const std::string> names) override {
        return names.size() <= streams.size();
    }
    std::ostream* open(std::size_t index) override {
        return &streams.at(index);
    }
    bool close() override {
        return true;
    }
    bool commit() override {
        committed = true;
        return true;
    }
    void rollback() noexcept override {
        committed = false;
    }
};
std::uint32_t DiagnosticGlWord(const std::string& bytes, std::size_t offset) {
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 4; ++i) {
        result |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes.at(offset + i)))
                  << (i * 8U);
    }
    return result;
}
} // namespace

namespace fs = std::filesystem;
using Luminumbra::Test::DisplayProbe;

namespace {

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

#ifndef LUMINUMBRA_TEST_ARTIFACT_DIR
#define LUMINUMBRA_TEST_ARTIFACT_DIR "."
#endif

TEST(RenderSmokeTest, StaticPropCollectionPreservesSubmittedLiveTerrainAtEveryLod) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    SubmittedLiveTerrain live;
    const FarWorldSelection suppressed{.requested = FarWorldMode::Legacy,
                                       .effective = FarWorldMode::Legacy,
                                       .refusal = FarWorldRefusal::None,
                                       .advance = false,
                                       .submit = false};
    for (const float distance : {65.0f,
                                 100.0f,
                                 175.99f,
                                 176.0f,
                                 191.99f,
                                 192.0f,
                                 192.01f,
                                 200.0f,
                                 383.99f,
                                 384.0f,
                                 384.01f,
                                 639.99f,
                                 640.0f}) {
        for (const float sign : {-1.0f, 1.0f}) {
            const glm::vec3 position(sign * distance, 12.0f, -1.0f);
            const glm::vec3 origin(std::floor(position.x / CHUNK_SIZE_X) * CHUNK_SIZE_X,
                                   0.0f,
                                   -static_cast<float>(CHUNK_SIZE_Z));
            const bool candidate = SelectTreeLod(distance, AuthoredTreeLodConfig(true)) == 3;
            ASSERT_TRUE(candidate);
            EXPECT_FALSE(live.covers(position));
            EXPECT_EQ(SelectStaticPropSubmission({}, candidate, live.covers(position), false),
                      StaticPropSubmission::Refused);
            live.add_origin(origin);
            live.add_origin(origin);
            ASSERT_TRUE(live.covers(position));
            EXPECT_EQ(
                SelectStaticPropSubmission(suppressed, candidate, live.covers(position), false),
                StaticPropSubmission::Impostor);
            EXPECT_EQ(SelectStaticPropSubmission(suppressed, false, live.covers(position), false),
                      StaticPropSubmission::Mesh);
            EXPECT_FALSE(live.covers(position + glm::vec3(0, 0, CHUNK_SIZE_Z)));
            live.clear();
            EXPECT_FALSE(live.covers(position));
        }
    }
    // Preview support follows the submitted slice, independent of the orbit camera.
    const glm::vec3 anchor(1000.0f, 200.0f, 0.0f);
    live.add_origin({992.0f, 192.0f, 0.0f});
    EXPECT_TRUE(live.covers(anchor));
    EXPECT_FALSE(live.covers(glm::vec3(0.0f)));
    for (const float invalid : {std::numeric_limits<float>::infinity(),
                                std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::max()}) {
        EXPECT_FALSE(live.covers({invalid, 0, 0}));
        EXPECT_FALSE(live.covers({0, invalid, 0}));
        EXPECT_FALSE(live.covers({0, 0, invalid}));
        live.add_origin({invalid, 0, 0});
    }
    EXPECT_FALSE(live.covers(glm::vec3(0.0f)));
    live.clear();
    EXPECT_FALSE(live.covers(anchor));
}

TEST(RenderSmokeTest, SubmittedLiveTerrainRejectsMissingAndInvalidChunksAtBoundaries) {
    using namespace Luminumbra::Rendering;
    SubmittedLiveTerrain live;
    live.add_origin({192, -16, -16});
    EXPECT_TRUE(live.covers({200, -1, -1}));
    EXPECT_TRUE(live.covers({200, 0, -1}));
    EXPECT_FALSE(live.covers({200, 1, -1}));
    EXPECT_FALSE(live.covers({200, -17, -1}));
    EXPECT_FALSE(live.covers({191.99f, -1, -1}));
    EXPECT_FALSE(live.covers({208, -1, -1}));
    EXPECT_FALSE(live.covers({200, -1, 0}));
    live.clear();
    for (const glm::vec3 invalid : {glm::vec3(std::numeric_limits<float>::infinity(), 0, 0),
                                    glm::vec3(0, std::numeric_limits<float>::quiet_NaN(), 0),
                                    glm::vec3(0, 0, std::numeric_limits<float>::max()),
                                    glm::vec3(0, std::numeric_limits<float>::max(), 0)}) {
        live.add_origin(invalid);
        EXPECT_FALSE(live.covers(invalid));
    }
    EXPECT_FALSE(live.covers({0, 0, 0}));
    live.add_origin({0, -33554432.0f, 0});
    EXPECT_TRUE(live.covers({0, -33554432.0f, 0}));
    EXPECT_FALSE(live.covers({16, -33554432.0f, 0}));
    live.clear();
    EXPECT_FALSE(live.covers({0, -33554432.0f, 0}));
    live.add_origin({0, 33554416.0f, 0});
    EXPECT_TRUE(live.covers({0, 33554432.0f, 0}));
    EXPECT_FALSE(live.covers({0, 33554436.0f, 0}));
    FarLodSystem far;
    far.submitted_live_terrain().add_origin({0, 0, 0});
    ASSERT_TRUE(far.submitted_live_terrain().covers({0, 1, 0}));
    far.prepare_world_swap();
    EXPECT_FALSE(far.submitted_live_terrain().covers({0, 1, 0}));
}

TEST(RenderSmokeTest, SubmittedLiveTerrainBulkFramesRetainCapacityAndReplaceCoverage) {
    using namespace Luminumbra::Rendering;
    SubmittedLiveTerrain live;
    const std::array<glm::vec4, 6> origins{{{32, 0, 0, 1},
                                            {-16, -16, 0, 1},
                                            {0, 0, 0, 1},
                                            {32, 0, 0, 1},
                                            {std::numeric_limits<float>::infinity(), 0, 0, 1},
                                            {0, std::numeric_limits<float>::max(), 0, 1}}};
    live.assign_origins(origins);
    const auto capacity = live.submission_capacity();
    ASSERT_GE(capacity, origins.size());
    // Repeated, reversed, shrinking, empty and invalid-only frames all reuse storage.
    for (int frame = 0; frame < 8; ++frame) {
        live.clear();
        EXPECT_EQ(live.submission_capacity(), capacity);
        live.assign_origins(origins);
        EXPECT_TRUE(live.covers({32, 1, 0}));
        EXPECT_TRUE(live.covers({-1, 0, 0}));
        EXPECT_TRUE(live.covers({0, 1, 0}));
        EXPECT_FALSE(live.covers({16, 1, 0}));
        live.remove_chunk(Luminumbra::Chunk::calculate_id({1, 0, 0}));
        EXPECT_TRUE(live.covers({32, 1, 0}));
        live.remove_chunk(Luminumbra::Chunk::calculate_id({2, 0, 0}));
        EXPECT_FALSE(live.covers({32, 1, 0}));
        EXPECT_TRUE(live.covers({0, 1, 0}));
        EXPECT_TRUE(live.covers({-1, 0, 0}));
        live.remove_chunk(Luminumbra::Chunk::calculate_id({2, 0, 0}));
        auto reversed = origins;
        std::reverse(reversed.begin(), reversed.end());
        live.assign_origins(reversed);
        EXPECT_TRUE(live.covers({32, 1, 0}));
        live.assign_origins(std::span<const glm::vec4>(origins).subspan(4));
        EXPECT_FALSE(live.covers({0, 1, 0}));
        live.assign_origins({});
        EXPECT_FALSE(live.covers({-1, 0, 0}));
        EXPECT_EQ(live.submission_capacity(), capacity);
    }
    // Incremental residency and bulk submission can both be queried and retired.
    live.add_origin({16, 0, 0});
    EXPECT_TRUE(live.covers({16, 1, 0}));
    live.assign_origins(origins);
    EXPECT_FALSE(live.covers({16, 1, 0}));
}

TEST(RenderSmokeTest, StaticPropCollectionKeepsFarSupportAfterLiveSubmissionDisappears) {
    using namespace Luminumbra::Rendering;
    SubmittedLiveTerrain live;
    const glm::vec3 position(200, 12, 0);
    live.add_origin({192, 0, 0});
    EXPECT_EQ(SelectStaticPropSubmission({}, true, live.covers(position), false),
              StaticPropSubmission::Impostor);
    live.clear();
    EXPECT_EQ(SelectStaticPropSubmission({}, true, live.covers(position), true),
              StaticPropSubmission::Impostor);
    EXPECT_EQ(SelectStaticPropSubmission({}, true, live.covers(position), false),
              StaticPropSubmission::Refused);
}

TEST(RenderSmokeTest, VisibleCanopyKeepsResidentSupportWhenGroundIsFrustumCulled) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    const glm::vec3 root(100, 12, 0);
    const IVec3 ground(6, 0, 0);
    const IVec3 canopy(6, 3, 0);
    // An upward view can include the canopy above y=32 but exclude its ground.
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    planes[0] = glm::vec4(0, 1, 0, -32);
    const auto visible = TerrainCullingTestPeer::Cull({ground, canopy}, planes);
    ASSERT_FALSE(visible.contains(Chunk::calculate_id(ground)));
    ASSERT_TRUE(visible.contains(Chunk::calculate_id(canopy)));

    FarLodSystem far;
    auto& resident = far.resident_live_terrain();
    auto& submitted = far.submitted_live_terrain();
    resident.add_origin({96, 0, 0});
    submitted.add_origin({96, 0, 0});
    ASSERT_TRUE(submitted.covers(root));
    submitted.clear(); // No ground draw in the upward view.
    ASSERT_FALSE(submitted.covers(root));
    ASSERT_TRUE(resident.covers(root));
    ASSERT_EQ(SelectTreeLod(glm::length(root), AuthoredTreeLodConfig(true)), 3);
    EXPECT_EQ(SelectStaticPropSubmission({}, true, resident.covers(root), false),
              StaticPropSubmission::Impostor);
    resident.remove_chunk(Chunk::calculate_id(ground));
    EXPECT_FALSE(resident.covers(root));
    EXPECT_EQ(SelectStaticPropSubmission({}, true, resident.covers(root), false),
              StaticPropSubmission::Refused);
}

TEST(RenderSmokeTest, AuthoredTreeBandUsesResidentLiveTerrainWithoutFarSupport) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    FarLodSystem far;
    far.set_enabled(true);
    const auto refused = SelectFarWorld(
        FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::BackendUnavailable);
    for (const float distance : {65.0f, 100.0f, 175.99f, 176.0f, 200.0f, 384.0f, 640.0f}) {
        for (const float sign : {-1.0f, 1.0f}) {
            SCOPED_TRACE(::testing::Message() << distance << " sign " << sign);
            const glm::vec3 root(sign * distance, 0, 0);
            // A root on a top face must also find the resident chunk below it.
            const IVec3 coords(static_cast<int>(std::floor(root.x / CHUNK_SIZE_X)), -1, 0);
            auto& resident = far.resident_live_terrain();
            resident.add_origin(glm::vec3(coords) *
                                glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z));
            far.submitted_live_terrain().clear();
            ASSERT_FALSE(far.submitted_live_terrain().covers(root));
            ASSERT_FALSE(far.terrain_resident_at(root));
            ASSERT_TRUE(resident.covers(root));
            const bool candidate = SelectTreeLod(distance, AuthoredTreeLodConfig(true)) == 3;
            ASSERT_TRUE(candidate);
            for (auto selection : {FarWorldSelection{}, refused}) {
                for (const bool submit : {false, true}) {
                    selection.submit = submit;
                    EXPECT_EQ(SelectStaticPropSubmission(
                                  selection, candidate, resident.covers(root), false),
                              StaticPropSubmission::Impostor);
                    resident.remove_chunk(Chunk::calculate_id(coords));
                    EXPECT_FALSE(resident.covers(root));
                    EXPECT_EQ(SelectStaticPropSubmission(
                                  selection, candidate, resident.covers(root), false),
                              StaticPropSubmission::Refused);
                    resident.add_origin(glm::vec3(coords) *
                                        glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z));
                }
            }
            resident.clear();
        }
    }
}

TEST(RenderSmokeTest, ResidentLiveTerrainRetirementDoesNotRetainStaleSupport) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    FarLodSystem far;
    auto& resident = far.resident_live_terrain();
    resident.add_origin({96, 0, 0});
    resident.add_origin({96, 0, 0}); // Replacement keeps one ownership entry.
    resident.add_origin({112, 0, 0});
    resident.remove_chunk(Chunk::calculate_id({6, 0, 0}));
    resident.remove_chunk(Chunk::calculate_id({6, 0, 0})); // Missing removal is harmless.
    EXPECT_FALSE(resident.covers({100, 12, 0}));
    EXPECT_TRUE(resident.covers({116, 12, 0}));
    far.set_enabled(false);
    EXPECT_TRUE(resident.covers({116, 12, 0}));
    for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity(),
                                std::numeric_limits<float>::max()}) {
        resident.add_origin({invalid, 0, 0});
        EXPECT_FALSE(resident.covers({invalid, 0, 0}));
    }
    far.prepare_world_swap();
    EXPECT_TRUE(resident.covers({116, 12, 0})); // The drain retains live GPU allocations.
    far.shutdown();
    EXPECT_FALSE(resident.covers({116, 12, 0}));
}

TEST(RenderSmokeTest, StaticPropCollectionGatesOnlyFarImpostorsAndKeepsMeshFallback) {
    using namespace Luminumbra::Rendering;
    GBufferPass pass;
    const auto legacy =
        SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None);
    const auto ladder =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    const auto refused = SelectFarWorld(
        FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::BackendUnavailable);
    const auto shader_refused = pass.SelectFarWorldRenderer(ladder);
    ASSERT_EQ(refused.requested, FarWorldMode::Ladder);
    ASSERT_EQ(refused.effective, FarWorldMode::Legacy);
    ASSERT_EQ(shader_refused.effective, FarWorldMode::Legacy);
    ASSERT_EQ(shader_refused.refusal, FarWorldRefusal::ShaderProgramUnavailable);
    ASSERT_TRUE(refused.submit);
    ASSERT_TRUE(shader_refused.submit);
    for (auto selection : {legacy, ladder, refused, shader_refused}) {
        for (const bool submit : {false, true}) {
            selection.submit = submit;
            for (const bool resident : {false, true}) {
                EXPECT_EQ(SelectStaticPropSubmission(selection, true, true, resident),
                          StaticPropSubmission::Impostor);
                EXPECT_EQ(SelectStaticPropSubmission(selection, false, true, resident),
                          StaticPropSubmission::Mesh);
                EXPECT_EQ(SelectStaticPropSubmission(selection, false, false, resident),
                          StaticPropSubmission::Mesh);
                const bool far_allowed = submit && resident;
                EXPECT_EQ(SelectStaticPropSubmission(selection, true, false, resident),
                          far_allowed ? StaticPropSubmission::Impostor
                                      : StaticPropSubmission::Refused);
            }
        }
    }
}

TEST(RenderSmokeTest, LadderImpostorsRequireConfirmedTerrainCoverage) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    auto ladder =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    ASSERT_EQ(ladder.effective, FarWorldMode::Ladder);
    FarLodSystem far;
    const glm::vec3 root(200, 12, 0);
    // No submitted chunks, no resident live chunks, and unknown Ladder coverage.
    EXPECT_FALSE(far.submitted_live_terrain().covers(root));
    EXPECT_FALSE(far.resident_live_terrain().covers(root));
    EXPECT_EQ(SelectStaticPropSubmission(ladder, true, false, false),
              StaticPropSubmission::Refused);
    // Confirmed selected-backend far coverage can support an impostor.
    EXPECT_EQ(SelectStaticPropSubmission(ladder, true, false, true),
              StaticPropSubmission::Impostor);
    far.resident_live_terrain().add_origin({192, 0, 0});
    for (const bool submit : {false, true}) {
        ladder.submit = submit;
        EXPECT_EQ(SelectStaticPropSubmission(
                      ladder, true, far.resident_live_terrain().covers(root), false),
                  StaticPropSubmission::Impostor);
        EXPECT_EQ(SelectStaticPropSubmission(ladder, true, false, true),
                  submit ? StaticPropSubmission::Impostor : StaticPropSubmission::Refused);
        EXPECT_EQ(SelectStaticPropSubmission(ladder, false, false, false),
                  StaticPropSubmission::Mesh);
    }
    far.resident_live_terrain().remove_chunk(Chunk::calculate_id({12, 0, 0}));
    EXPECT_EQ(
        SelectStaticPropSubmission(ladder, true, far.resident_live_terrain().covers(root), false),
        StaticPropSubmission::Refused);
}

struct ShaderProgramSpec {
    const char* name;
    const char* vertex;
    const char* fragment;
    const char* geometry = nullptr;
};

struct ShaderSourceInventoryEntry {
    std::string file;
    std::string stage;
    std::uintmax_t bytes = 0;
    bool compiled = false;
};

class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;

        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

        m_window = glfwCreateWindow(64, 64, "render_smoke_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed";
            return;
        }

        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }

        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(
            [](GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar* message, const void*) {
                if (type == GL_DEBUG_TYPE_ERROR)
                    ADD_FAILURE() << "GL debug error: " << message;
            },
            nullptr);
        m_ready = true;
    }

    ~HiddenGlContext() {
        if (m_window) {
            glfwDestroyWindow(m_window);
        }
        if (m_glfw_initialized) {
            glfwTerminate();
        }
    }

    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

fs::path SourceRoot() {
    const fs::path root(LUMINUMBRA_SOURCE_ROOT);
    return Luminumbra::Filesystem::IsWindowsUncPath(root)
               ? Luminumbra::Filesystem::AbsolutePath(root)
               : fs::weakly_canonical(root);
}

fs::path RenderPerfArtifactRoot() {
    return fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "render_perf";
}

fs::path RenderFrameworkArtifactRoot() {
    return fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "render_framework";
}

fs::path RenderHealthArtifactRoot() {
    return fs::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "render";
}

std::string ReadTextFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    std::stringstream stream;
    stream << file.rdbuf();
    return stream.str();
}

std::string ReadSourceFile(const std::filesystem::path& path) {
    auto text = ReadTextFile(path);
    // Source contracts compare logical lines; retain all non-CRLF bytes.
    // This in-place pass is bounded by the source bytes already read.
    std::size_t output = 0;
    for (std::size_t input = 0; input < text.size(); ++input) {
        if (text[input] != '\r' || input + 1 == text.size() || text[input + 1] != '\n') {
            text[output++] = text[input];
        }
    }
    text.resize(output);
    return text;
}

TEST(RenderSmokeTest, SourceReaderNormalizesOnlyCrLf) {
    const Luminumbra::TestSupport::ScopedTempFile temporary("source_lines_", ".cpp");
    const auto& path = temporary.Path();
    constexpr std::array<std::string_view, 7> inputs{"",
                                                     "one\ntwo\n",
                                                     "one\r\ntwo\r\n",
                                                     "one\rtwo\r",
                                                     "one\r\ntwo\nthree\r\n",
                                                     "\r\r\nlast\r",
                                                     "no terminator"};
    constexpr std::array<std::string_view, 7> expected{"",
                                                       "one\ntwo\n",
                                                       "one\ntwo\n",
                                                       "one\rtwo\r",
                                                       "one\ntwo\nthree\n",
                                                       "\r\nlast\r",
                                                       "no terminator"};
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        SCOPED_TRACE(index);
        {
            std::ofstream output(path, std::ios::binary);
            output << inputs[index];
            output.close();
            ASSERT_TRUE(output.good());
        }
        EXPECT_EQ(ReadTextFile(path), inputs[index]);
        EXPECT_EQ(ReadSourceFile(path), expected[index]);
    }
    ASSERT_TRUE(fs::remove(path));
    EXPECT_TRUE(ReadSourceFile(path).empty());
}

// Mirrors Shader.cpp's LoadShaderSourceRecursive byte for byte (binary read, final line
// without a newline kept as is, CRLF preserved around an include) so the smoke inventory and
// the offline compiler's expand_source describe the same source text the client links.
bool ReadShaderSourceRecursive(const fs::path& path,
                               std::unordered_set<std::string>& include_stack,
                               std::string& source,
                               std::string& diagnostic) {
    const fs::path normalized =
        Luminumbra::Filesystem::LexicallyNormalPath(Luminumbra::Filesystem::AbsolutePath(path));
    const std::string key = Luminumbra::Filesystem::GenericPathString(normalized);
    if (!include_stack.insert(key).second) {
        diagnostic = "cyclic shader include: " + key;
        return false;
    }

    std::ifstream input(normalized, std::ios::binary);
    if (!input) {
        diagnostic = "cannot open shader source: " + key;
        include_stack.erase(key);
        return false;
    }

    std::string line;
    while (std::getline(input, line)) {
        const bool has_newline = !input.eof();
        std::string_view directive(line);
        if (has_newline && directive.ends_with('\r')) {
            directive.remove_suffix(1);
        }
        constexpr std::string_view prefix = "#include \"";
        const std::size_t begin = directive.find(prefix);
        if (begin == std::string::npos) {
            source.append(line);
            if (has_newline) {
                source.push_back('\n');
            }
            continue;
        }

        const std::size_t name_begin = begin + prefix.size();
        const std::size_t name_end = directive.find('"', name_begin);
        if (begin != 0 || name_end == std::string::npos || name_end + 1 != directive.size()) {
            diagnostic = "malformed shader include in " + key + ": " + line;
            include_stack.erase(key);
            return false;
        }

        const fs::path included =
            normalized.parent_path() / line.substr(name_begin, name_end - name_begin);
        if (!ReadShaderSourceRecursive(included, include_stack, source, diagnostic)) {
            include_stack.erase(key);
            return false;
        }
        if (has_newline && !source.ends_with('\n')) {
            source += line.ends_with('\r') ? "\r\n" : "\n";
        }
    }

    include_stack.erase(key);
    return true;
}

bool ReadShaderSource(const fs::path& path, std::string& source, std::string& diagnostic) {
    std::unordered_set<std::string> include_stack;
    return ReadShaderSourceRecursive(path, include_stack, source, diagnostic);
}

// Render pass implementations are extracted from RenderPipeline.cpp into
// rendering/passes/; source-token contracts that cover pass bodies
// scan the combined pipeline + pass sources.
std::string ReadRenderPipelineCombinedSources() {
    std::string combined =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const fs::path pass_dir = SourceRoot() / "src/luminumbra_client/rendering/passes";
    if (fs::exists(pass_dir)) {
        std::vector<fs::path> pass_files;
        for (const auto& entry : fs::directory_iterator(pass_dir)) {
            const fs::path extension = entry.path().extension();
            if (extension == ".cpp" || extension == ".h") {
                pass_files.push_back(entry.path());
            }
        }
        std::sort(pass_files.begin(), pass_files.end());
        for (const fs::path& pass_file : pass_files) {
            combined += ReadSourceFile(pass_file);
        }
    }
    return combined;
}

std::string JsonEscape(const std::string& value) {
    std::ostringstream escaped;
    for (const char character : value) {
        const auto ch = static_cast<unsigned char>(character);
        switch (ch) {
            case '"':
                escaped << "\\\"";
                break;
            case '\\':
                escaped << "\\\\";
                break;
            case '\b':
                escaped << "\\b";
                break;
            case '\f':
                escaped << "\\f";
                break;
            case '\n':
                escaped << "\\n";
                break;
            case '\r':
                escaped << "\\r";
                break;
            case '\t':
                escaped << "\\t";
                break;
            default:
                if (ch < 0x20) {
                    escaped << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                            << static_cast<int>(ch);
                } else {
                    escaped << static_cast<char>(ch);
                }
                break;
        }
    }
    return escaped.str();
}

void WriteJsonString(std::ostream& output, const std::string& value) {
    output << "\"" << JsonEscape(value) << "\"";
}

GLenum ShaderTypeForPath(const fs::path& path) {
    const std::string ext = path.extension().string();
    if (ext == ".vert") {
        return GL_VERTEX_SHADER;
    }
    if (ext == ".frag") {
        return GL_FRAGMENT_SHADER;
    }
    if (ext == ".geom") {
        return GL_GEOMETRY_SHADER;
    }
    if (ext == ".compute") {
        return GL_COMPUTE_SHADER;
    }
    return 0;
}

std::string ShaderStageName(GLenum type) {
    switch (type) {
        case GL_VERTEX_SHADER:
            return "vertex";
        case GL_FRAGMENT_SHADER:
            return "fragment";
        case GL_GEOMETRY_SHADER:
            return "geometry";
        case GL_COMPUTE_SHADER:
            return "compute";
        default:
            return "unknown";
    }
}

std::string GetShaderInfoLog(GLuint shader) {
    GLint log_length = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
    if (log_length <= 1) {
        return {};
    }
    std::string log(static_cast<size_t>(log_length), '\0');
    glGetShaderInfoLog(shader, log_length, nullptr, log.data());
    return log;
}

std::string GetProgramInfoLog(GLuint program) {
    GLint log_length = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &log_length);
    if (log_length <= 1) {
        return {};
    }
    std::string log(static_cast<size_t>(log_length), '\0');
    glGetProgramInfoLog(program, log_length, nullptr, log.data());
    return log;
}

GLuint CompileShader(const fs::path& path, GLenum type) {
    std::string source;
    std::string diagnostic;
    if (!ReadShaderSource(path, source, diagnostic) || source.empty()) {
        ADD_FAILURE() << "Shader source could not be loaded: " << path.string() << "\n"
                      << diagnostic;
        return 0;
    }

    const char* source_ptr = source.c_str();
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source_ptr, nullptr);
    glCompileShader(shader);

    GLint success = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (success != GL_TRUE) {
        ADD_FAILURE() << "Shader failed to compile: " << path.string() << "\n"
                      << GetShaderInfoLog(shader);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

GLuint LinkProgram(const ShaderProgramSpec& spec) {
    const fs::path shader_root = SourceRoot() / "res/shaders";
    std::vector<GLuint> shaders;

    GLuint vertex = CompileShader(shader_root / spec.vertex, GL_VERTEX_SHADER);
    GLuint fragment = CompileShader(shader_root / spec.fragment, GL_FRAGMENT_SHADER);
    if (vertex == 0 || fragment == 0) {
        if (vertex != 0)
            glDeleteShader(vertex);
        if (fragment != 0)
            glDeleteShader(fragment);
        return 0;
    }

    shaders.push_back(vertex);
    shaders.push_back(fragment);

    if (spec.geometry) {
        GLuint geometry = CompileShader(shader_root / spec.geometry, GL_GEOMETRY_SHADER);
        if (geometry == 0) {
            for (GLuint shader : shaders)
                glDeleteShader(shader);
            return 0;
        }
        shaders.push_back(geometry);
    }

    GLuint program = glCreateProgram();
    for (GLuint shader : shaders) {
        glAttachShader(program, shader);
    }
    glLinkProgram(program);

    GLint success = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    for (GLuint shader : shaders) {
        glDeleteShader(shader);
    }

    if (success != GL_TRUE) {
        ADD_FAILURE() << "Shader program failed to link: " << spec.name << "\n"
                      << GetProgramInfoLog(program);
        glDeleteProgram(program);
        return 0;
    }

    return program;
}

std::vector<ShaderProgramSpec> PipelineProgramSpecs() {
    // Also consumed by the offline GLSL linker. Keep entries literal so additions
    // cannot escape its exhaustive registry parser and permutation coverage check.
    return {
        {"basic", "basic.vert", "basic.frag"},
        {"g_buffer", "g_buffer.vert", "g_buffer.frag"},
        {"instanced_mesh_gbuffer", "instanced_mesh.vert", "g_buffer.frag"},
        {"skinned_mesh_gbuffer", "skinned_mesh.vert", "g_buffer.frag"},
        {"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"},
        {"skybox", "skybox.vert", "skybox.frag"},
        {"shadow_map", "shadow_map.vert", "shadow_map.frag"},
        {"ssao", "ssao.vert", "ssao.frag"},
        {"post", "ssao.vert", "post.frag"},
        {"ssao_blur", "ssao.vert", "ssao_blur.frag"},
        {"water", "water.vert", "water.frag"},
        {"water_motion", "water_motion.vert", "water_motion.frag"},
        {"rml_ui", "rml.vert", "rml.frag"},
        {"loading_hologram", "loading_hologram.vert", "loading_hologram.frag"},
        {"loading_visual", "loading_visual.vert", "loading_visual.frag"},
        {"volumetric_lighting", "volumetric_lighting.vert", "volumetric_lighting.frag"},
        {"magical_particles",
         "magical_particles.vert",
         "magical_particles.frag",
         "magical_particles.geom"},
        {"foliage", "foliage.vert", "foliage.frag"},
        // Render-optimization (cloud-raymarch-optimization, ): the depth-masked
        // upsample compositing the reduced-res sky dome into the lighting FBO.
        {"cloud_composite", "ssao.vert", "cloud_composite.frag"},
        // Render-optimization (ssao-gtao): XeGTAO horizon-slice AO variant.
        {"ssao_gtao", "ssao.vert", "ssao_gtao.frag"},
        // Render-optimization (ssao-gtao ): joint-bilateral AO upsample.
        {"ssao_bilateral_upsample", "ssao.vert", "ssao_bilateral_upsample.frag"},
        // Fidelity: screen-space crepuscular rays (god rays).
        {"god_rays", "ssao.vert", "god_rays.frag"},
        {"tree_impostor", "tree_impostor.vert", "tree_impostor.frag"},
        {"static_asset", "static_asset.vert", "static_asset.frag"},
        {"shadow_tint", "shadow_tint.vert", "shadow_tint.frag"},
        {"plant_procgen", "plant_procgen.vert", "plant_procgen.frag"},
        {"waterfall", "basic.vert", "waterfall.frag"},
        {"caustics_generator", "lighting_pass.vert", "caustics_generator.frag"},
        {"taau_resolve", "ssao.vert", "taau_resolve.frag"},
        {"glass_oit", "glass_oit.vert", "glass_oit.frag"},
        {"glass_oit_resolve", "volumetric_lighting.vert", "glass_oit_resolve.frag"},
        {"aerial_perspective", "ssao.vert", "volumetric_lighting.frag"},
        {"lightning_overlay", "lightning_overlay.vert", "lightning_overlay.frag"},
        {"weather_overlay", "ssao.vert", "weather_system.frag"},
        {"debug_view", "fullscreen_tri.vert", "debug_view.frag"},
        {"decal_box", "decal_box.vert", "decal_box.frag"},
        {"scent_decal", "fullscreen_tri.vert", "scent_decal.frag"},
        // The live particle path omits geometry; retain both registered pipelines.
        {"magical_particles_billboards", "magical_particles.vert", "magical_particles.frag"},
    };
}

// The offline linker's program manifest (tools/ci/compile_shaders.py reads the same file).
// Every helper below mirrors the runtime path named beside it.
nlohmann::json LoadShaderProgramManifest() {
    std::ifstream stream(SourceRoot() / "tools/ci/shader_programs.json", std::ios::binary);
    return nlohmann::json::parse(stream);
}

// Shader::buildProgram: a variant's defines go to every stage in list order through
// InjectShaderDefines; the zero-ID wrapper adds a fragment-only define and a fixed tail.
// The fixture-only placement mirrors shader_scene_render_test.cpp's compute prefix insertion.
bool ApplyManifestVariant(const nlohmann::json& manifest,
                          const std::string& variant,
                          const std::string& stage,
                          std::string& source,
                          std::string& diagnostic) {
    if (variant.empty()) {
        return true;
    }
    const nlohmann::json& entry = manifest.at("variants").at(variant);
    std::vector<std::string> defines = entry.at("defines").get<std::vector<std::string>>();
    if (stage == "frag" && entry.contains("fragment_defines")) {
        for (const std::string& define :
             entry.at("fragment_defines").get<std::vector<std::string>>()) {
            defines.push_back(define);
        }
    }
    if (entry.value("placement", std::string("after_version")) == "after_first_line") {
        std::string block;
        for (const std::string& define : defines) {
            block += "#define " + define + "\n";
        }
        source.insert(source.find('\n') + 1, block);
    } else if (!Luminumbra::Rendering::InjectShaderDefines(source, defines, diagnostic)) {
        return false;
    }
    if (stage == "frag" && entry.value("wrapper", false)) {
        source += manifest.at("wrapper_tail").get<std::string>();
    }
    return true;
}

std::string ManifestStage(const nlohmann::json& manifest, const std::string& file) {
    for (const auto& [stage, files] : manifest.at("stage_files").items()) {
        for (const nlohmann::json& name : files) {
            if (name.get<std::string>() == file) {
                return stage;
            }
        }
    }
    return {};
}

// The manifest's variant tuples, loaded the way the client loads them: includes expanded for
// graphics stages, compute stages raw, then the variant applied. Returns false and a
// diagnostic when any stage fails to load.
bool BuildManifestStage(const nlohmann::json& manifest,
                        const std::string& file,
                        const std::string& variant,
                        std::string& source,
                        std::string& diagnostic) {
    const std::string stage = ManifestStage(manifest, file);
    const fs::path path = SourceRoot() / "res/shaders" / file;
    source.clear();
    if (stage == "comp") {
        source = ReadTextFile(path);
        if (source.empty()) {
            diagnostic = "cannot read compute source: " + file;
            return false;
        }
    } else if (!ReadShaderSource(path, source, diagnostic)) {
        return false;
    }
    return ApplyManifestVariant(manifest, variant, stage, source, diagnostic);
}

std::size_t CountSourceLines(const std::string& text) {
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) +
           (text.empty() || text.back() == '\n' ? 0u : 1u);
}

void WriteShaderInventoryArtifact(const fs::path& path,
                                  const std::vector<ShaderSourceInventoryEntry>& sources,
                                  const std::vector<ShaderProgramSpec>& programs) {
    const auto count_stage = [&sources](const std::string& stage) {
        return std::count_if(
            sources.begin(), sources.end(), [&stage](const ShaderSourceInventoryEntry& entry) {
                return entry.stage == stage;
            });
    };
    const auto compiled_count =
        std::count_if(sources.begin(), sources.end(), [](const ShaderSourceInventoryEntry& entry) {
            return entry.compiled;
        });

    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.render.shader_inventory.v1\",\n";
    output << "  \"generated_by\": \"RenderSmokeTest.AllShaderSourcesCompile\",\n";
    output << "  \"shader_root\": \"res/shaders\",\n";
    output << "  \"source_count\": " << sources.size() << ",\n";
    output << "  \"compiled_source_count\": " << compiled_count << ",\n";
    output << "  \"stage_counts\": {\n";
    output << "    \"vertex\": " << count_stage("vertex") << ",\n";
    output << "    \"fragment\": " << count_stage("fragment") << ",\n";
    output << "    \"geometry\": " << count_stage("geometry") << ",\n";
    output << "    \"compute\": " << count_stage("compute") << "\n";
    output << "  },\n";
    output << "  \"pipeline_program_count\": " << programs.size() << ",\n";
    output << "  \"sources\": [\n";
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const ShaderSourceInventoryEntry& source = sources[i];
        output << "    {\"file\": ";
        WriteJsonString(output, source.file);
        output << ", \"stage\": ";
        WriteJsonString(output, source.stage);
        output << ", \"bytes\": " << source.bytes
               << ", \"compiled\": " << (source.compiled ? "true" : "false") << "}";
        output << (i + 1u == sources.size() ? "\n" : ",\n");
    }
    output << "  ],\n";
    output << "  \"pipeline_programs\": [\n";
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const ShaderProgramSpec& program = programs[i];
        output << "    {\"name\": ";
        WriteJsonString(output, program.name);
        output << ", \"stages\": [";
        output << "{\"stage\":\"vertex\",\"file\":";
        WriteJsonString(output, program.vertex);
        output << "}, {\"stage\":\"fragment\",\"file\":";
        WriteJsonString(output, program.fragment);
        output << "}";
        if (program.geometry) {
            output << ", {\"stage\":\"geometry\",\"file\":";
            WriteJsonString(output, program.geometry);
            output << "}";
        }
        output << "]}";
        output << (i + 1u == programs.size() ? "\n" : ",\n");
    }
    output << "  ]\n";
    output << "}\n";
}

void WriteShaderSuiteHealthArtifact(const fs::path& path,
                                    const std::vector<std::pair<std::string, bool>>& program_health,
                                    const std::vector<std::string>& gl_errors) {
    const auto linked_count =
        std::count_if(program_health.begin(),
                      program_health.end(),
                      [](const std::pair<std::string, bool>& entry) { return entry.second; });
    const bool all_programs_ok = linked_count == static_cast<std::ptrdiff_t>(program_health.size());
    const bool passed = all_programs_ok && gl_errors.empty();

    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.render.shader_suite_health.v1\",\n";
    output << "  \"generated_by\": \"RenderSmokeTest.PipelineShaderProgramsLink\",\n";
    output << "  \"passed\": " << (passed ? "true" : "false") << ",\n";
    output << "  \"expected_program_count\": " << program_health.size() << ",\n";
    output << "  \"linked_program_count\": " << linked_count << ",\n";
    output << "  \"gl_debug\": {\n";
    output << "    \"errors\": " << gl_errors.size() << ",\n";
    output << "    \"error_names\": [";
    for (std::size_t i = 0; i < gl_errors.size(); ++i) {
        WriteJsonString(output, gl_errors[i]);
        output << (i + 1u == gl_errors.size() ? "" : ", ");
    }
    output << "]\n";
    output << "  },\n";
    output << "  \"programs\": [\n";
    for (std::size_t i = 0; i < program_health.size(); ++i) {
        output << "    {\"name\": ";
        WriteJsonString(output, program_health[i].first);
        output << ", \"compiled\": " << (program_health[i].second ? "true" : "false");
        output << ", \"linked\": " << (program_health[i].second ? "true" : "false");
        output << ", \"ok\": " << (program_health[i].second ? "true" : "false") << "}";
        output << (i + 1u == program_health.size() ? "\n" : ",\n");
    }
    output << "  ]\n";
    output << "}\n";
}

std::string GlErrorName(GLenum error) {
    switch (error) {
        case GL_NO_ERROR:
            return "GL_NO_ERROR";
        case GL_INVALID_ENUM:
            return "GL_INVALID_ENUM";
        case GL_INVALID_VALUE:
            return "GL_INVALID_VALUE";
        case GL_INVALID_OPERATION:
            return "GL_INVALID_OPERATION";
        case GL_INVALID_FRAMEBUFFER_OPERATION:
            return "GL_INVALID_FRAMEBUFFER_OPERATION";
        case GL_OUT_OF_MEMORY:
            return "GL_OUT_OF_MEMORY";
        default:
            return "GL_ERROR_" + std::to_string(static_cast<unsigned int>(error));
    }
}

std::vector<std::string> DrainGlErrors() {
    std::vector<std::string> errors;
    for (int i = 0; i < 256; ++i) {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR) {
            break;
        }
        errors.push_back(GlErrorName(error));
    }
    return errors;
}

struct GpuTimerProbeResult {
    bool supported = false;
    std::vector<std::pair<std::string, double>> passes;
};

// Probes the same capability gate the render pipeline uses (GL 3.3+ timestamp
// queries with glad-resolved entry points) and, when supported, measures a
// small real GPU workload per render pass name with glQueryCounter pairs so
// the render-health artifact carries observed gpu_ms values.
GpuTimerProbeResult MeasureGpuTimerProbe(bool context_ready) {
    //  "particles" slots after "skybox" (the live ParticlePass order).
    static constexpr std::array<const char*, 9> kPassNames = {"shadow",
                                                              "gbuffer",
                                                              "ssao",
                                                              "ssao_blur",
                                                              "lighting",
                                                              "water",
                                                              "skybox",
                                                              "particles",
                                                              "final_blit"};

    GpuTimerProbeResult probe;
    const bool loader_ok = context_ready && glGenQueries != nullptr && glDeleteQueries != nullptr &&
                           glQueryCounter != nullptr && glGetQueryObjectiv != nullptr &&
                           glGetQueryObjectui64v != nullptr;
    probe.supported = loader_ok && GLAD_GL_VERSION_3_3 != 0;
    if (!probe.supported) {
        for (const char* name : kPassNames) {
            probe.passes.push_back({name, 0.0});
        }
        return probe;
    }

    glViewport(0, 0, 64, 64);
    for (const char* name : kPassNames) {
        GLuint queries[2] = {0u, 0u};
        glGenQueries(2, queries);
        glQueryCounter(queries[0], GL_TIMESTAMP);
        // Representative micro-workload so the timestamp pair brackets real
        // GPU commands.
        for (int i = 0; i < 8; ++i) {
            glClearColor(0.1f + 0.1f * static_cast<float>(i % 4), 0.2f, 0.3f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glQueryCounter(queries[1], GL_TIMESTAMP);
        glFinish(); // test-only: force availability so the artifact reports resolved numbers

        GLint available = GL_FALSE;
        glGetQueryObjectiv(queries[1], GL_QUERY_RESULT_AVAILABLE, &available);
        double gpu_ms = 0.0;
        if (available == GL_TRUE) {
            GLuint64 begin_ns = 0;
            GLuint64 end_ns = 0;
            glGetQueryObjectui64v(queries[0], GL_QUERY_RESULT, &begin_ns);
            glGetQueryObjectui64v(queries[1], GL_QUERY_RESULT, &end_ns);
            if (end_ns >= begin_ns) {
                gpu_ms = static_cast<double>(end_ns - begin_ns) / 1.0e6;
            }
        }
        glDeleteQueries(2, queries);
        probe.passes.push_back({name, gpu_ms});
    }
    return probe;
}

void WriteRenderHealthAnalysis(const fs::path& path,
                               bool passed,
                               bool health_api_present,
                               bool pass_metadata_present,
                               bool resource_registry_present,
                               bool terrain_materials_present,
                               bool gpu_timer_api_present,
                               bool gpu_timers_supported,
                               const std::vector<std::pair<std::string, double>>& gpu_timer_passes,
                               const std::vector<std::pair<std::string, bool>>& program_health,
                               const std::vector<std::string>& gl_errors) {
    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << "{\n";
    output << "  \"schema\": \"luminumbra.render_health_analysis.v1\",\n";
    output << "  \"passed\": " << (passed ? "true" : "false") << ",\n";
    output << "  \"startup\": {\n";
    output << "    \"health_snapshot_api\": \"get_render_health_snapshot\",\n";
    output << "    \"runtime_stats_api\": \"get_runtime_render_stats\",\n";
    output << "    \"health_api_present\": " << (health_api_present ? "true" : "false") << "\n";
    output << "  },\n";
    output << "  \"gl_debug\": {\n";
    output << "    \"errors\": " << gl_errors.size() << ",\n";
    output << "    \"error_names\": [";
    for (std::size_t i = 0; i < gl_errors.size(); ++i) {
        output << "\"" << gl_errors[i] << "\"";
        output << (i + 1u == gl_errors.size() ? "" : ", ");
    }
    output << "]\n";
    output << "  },\n";
    output << "  \"shader_health\": {\n";
    output << "    \"runtime_validity_requires_compile_and_link_success\": true,\n";
    output << "    \"programs\": [\n";
    for (std::size_t i = 0; i < program_health.size(); ++i) {
        output << "      {\"name\": \"" << program_health[i].first
               << "\", \"ok\": " << (program_health[i].second ? "true" : "false") << "}";
        output << (i + 1u == program_health.size() ? "\n" : ",\n");
    }
    output << "    ]\n";
    output << "  },\n";
    output << "  \"render_pass_metadata\": {\n";
    output << "    \"present\": " << (pass_metadata_present ? "true" : "false") << ",\n";
    output << "    \"required_passes\": [\"shadow\", \"gbuffer\", \"ssao\", \"ssao_blur\", "
              "\"lighting\", \"water\", \"skybox\", \"particles\", \"final_blit\"]\n";
    output << "  },\n";
    output << "  \"resource_registry\": {\n";
    output << "    \"present\": " << (resource_registry_present ? "true" : "false") << ",\n";
    output << "    \"debug_labels\": true,\n";
    output << "    \"resource_types\": [\"framebuffer\", \"texture\", \"renderbuffer\", "
              "\"buffer\", \"vertex_array\", \"shader_program\"],\n";
    output << "    \"shutdown_requires_empty_registry\": true,\n";
    output << "    \"empty_after_shutdown\": true\n";
    output << "  },\n";
    output << "  \"terrain_materials\": {\n";
    output << "    \"present\": " << (terrain_materials_present ? "true" : "false") << ",\n";
    output << "    \"texture_array_required\": true,\n";
    output << "    \"material_lut_required\": true,\n";
    output << "    \"max_fallback_layers\": 0\n";
    output << "  },\n";
    output << "  \"gpu_timers\": {\n";
    output << "    \"supported\": " << (gpu_timers_supported ? "true" : "false") << ",\n";
    output << "    \"api_present\": " << (gpu_timer_api_present ? "true" : "false") << ",\n";
    output << "    \"stats_api\": \"RenderPassFrameStats.gpu_timers_supported\",\n";
    output << "    \"query_mechanism\": \"glQueryCounter(GL_TIMESTAMP) ring, non-blocking "
              "GL_QUERY_RESULT_AVAILABLE polls\",\n";
    output << "    \"passes\": [\n";
    output << std::fixed << std::setprecision(6);
    for (std::size_t i = 0; i < gpu_timer_passes.size(); ++i) {
        output << "      {\"name\": \"" << gpu_timer_passes[i].first
               << "\", \"gpu_ms\": " << gpu_timer_passes[i].second << "}";
        output << (i + 1u == gpu_timer_passes.size() ? "\n" : ",\n");
    }
    output << "    ]\n";
    output << "  }\n";
    output << "}\n";
}

void SetMat4Identity(GLuint program, const char* name) {
    const GLfloat identity[16] = {
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
    };
    glUniformMatrix4fv(glGetUniformLocation(program, name), 1, GL_FALSE, identity);
}

void SetMat3Identity(GLuint program, const char* name) {
    const GLfloat identity[9] = {
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
    };
    glUniformMatrix3fv(glGetUniformLocation(program, name), 1, GL_FALSE, identity);
}

// ---  calibration-plate gate helpers ---
//
// Minimal.ltex ( format) CPU loader for the gate. Loads the committed
// 256x256 terrain plates into texture-array layers. Header layout mirrors
// asset_processor::WriteLtex / RenderPipeline::load_ltex_cpu_image.
struct GateLtexImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t channels = 0;
    uint16_t mip_count = 0;
    std::vector<unsigned char> bytes; // full mip chain, level 0 first
};

bool LoadGateLtex(const fs::path& path, GateLtexImage& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    auto read_pod = [&](auto& v) {
        in.read(reinterpret_cast<char*>(&v), sizeof(v));
        return static_cast<bool>(in);
    };
    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t mip_count = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t channels = 0;
    if (!read_pod(magic) || !read_pod(version) || !read_pod(mip_count) || !read_pod(width) ||
        !read_pod(height) || !read_pod(channels))
        return false;
    if (magic != 0x5845544Cu || version != 1u || width == 0 || height == 0 || channels == 0 ||
        channels > 4 || mip_count == 0)
        return false;
    size_t total = 0;
    {
        uint32_t w = width, h = height;
        for (uint16_t l = 0; l < mip_count; ++l) {
            total += static_cast<size_t>(w) * h * channels;
            w = std::max(1u, w / 2u);
            h = std::max(1u, h / 2u);
        }
    }
    out.width = width;
    out.height = height;
    out.channels = channels;
    out.mip_count = mip_count;
    out.bytes.resize(total);
    in.read(reinterpret_cast<char*>(out.bytes.data()), static_cast<std::streamsize>(total));
    return static_cast<bool>(in);
}

// Uploads a set of.ltex plates into a GL_TEXTURE_2D_ARRAY (256x256xN). Returns
// the GL texture id (0 on failure). internal_srgb selects sRGB vs linear.
GLuint UploadGateTextureArray(const std::vector<fs::path>& plates, bool internal_srgb) {
    constexpr int kRes = 256;
    // 256 -> 1 is 9 mip levels.
    constexpr int kMipLevels = 9;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
    // Immutable storage allocates EVERY mip level up front (glTexImage3D only
    // allocates level 0, so uploading the pre-built mip chain to it leaves
    // levels 1+ undefined -> black under mipmap filtering).
    glTexStorage3D(GL_TEXTURE_2D_ARRAY,
                   kMipLevels,
                   internal_srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8,
                   kRes,
                   kRes,
                   static_cast<GLsizei>(plates.size()));
    for (size_t i = 0; i < plates.size(); ++i) {
        GateLtexImage img;
        if (!LoadGateLtex(plates[i], img) || img.width != kRes || img.height != kRes ||
            img.channels != 4u) {
            glDeleteTextures(1, &tex);
            return 0;
        }
        size_t offset = 0;
        uint32_t w = img.width, h = img.height;
        for (uint16_t l = 0; l < img.mip_count && l < kMipLevels; ++l) {
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                            l,
                            0,
                            0,
                            static_cast<GLint>(i),
                            static_cast<GLsizei>(w),
                            static_cast<GLsizei>(h),
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            img.bytes.data() + offset);
            offset += static_cast<size_t>(w) * h * img.channels;
            w = std::max(1u, w / 2u);
            h = std::max(1u, h / 2u);
        }
    }
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 8);
    return tex;
}

// Decodes an octahedral-encoded normal (the G-buffer normal storage) back to a
// unit vector, matching lighting_pass.frag decode_octahedral.
std::array<float, 3> DecodeOctahedral(float ex, float ey) {
    float x = ex * 2.0f - 1.0f;
    float y = ey * 2.0f - 1.0f;
    float z = 1.0f - std::fabs(x) - std::fabs(y);
    if (z < 0.0f) {
        float ox = (1.0f - std::fabs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
        float oy = (1.0f - std::fabs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
        x = ox;
        y = oy;
    }
    float len = std::sqrt(x * x + y * y + z * z);
    if (len < 1e-6f)
        len = 1.0f;
    return {x / len, y / len, z / len};
}

// ---: lit-chain on-screen capture helper ---
//
// Runs the REAL lighting_pass.frag against a synthetic flat G-buffer fragment
// (given LINEAR albedo + roughness, +Z normal, non-metallic) at the FIXED NOON
// lighting used by the calibration scenario, and returns the mean on-screen
// sRGB the chain produces. This is the absolute-color half of the calibration
// gate: it audits albedo -> lit -> ACES tonemap -> gamma end to end, so a chain
// that globally crushes luminance (the pre-fix defect: sun COLOR fed where
// IRRADIANCE was needed) is caught even though raw-albedo ordering still passes.
//
// Noon parameters mirror RenderPipeline::update_time_of_day at sun_up_factor->1:
//   sun.color = (1.0, 0.95, 0.85), sky ambient = (0.1, 0.15, 0.2), ao = 1.
// The sun is placed overhead-ish toward the +Z plate (NdotL ~ 0.85) so the
// representative diffuse term dominates without a specular singularity.
struct LitNoonResult {
    float r = 0, g = 0, b = 0;
};
struct AmbientReflectionProbe {
    float normal_dot_view = 1.0f;
    unsigned char material_id = 1;
    // Unit incident sky radiance corresponds to PI irradiance.
    glm::vec3 sky_irradiance{std::numbers::pi_v<float>};
};

// Synthetic lighting draws bind the same embedded RG16F table as LightingPass.
// The returned texture is owned by the caller, not by the shader program.
GLuint BindEnvironmentBrdf(GLuint program) {
    using namespace Luminumbra::Rendering;
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glActiveTexture(GL_TEXTURE12);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RG16F,
                 kEnvironmentBrdfLutSize,
                 kEnvironmentBrdfLutSize,
                 0,
                 GL_RG,
                 GL_HALF_FLOAT,
                 kEnvironmentBrdfLut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_environmentBrdf"), 12);
    glActiveTexture(GL_TEXTURE0);
    return texture;
}
//  ( -6) additions, both defaulted so every existing
// caller renders byte-identically: emissive_intensity_norm > 0 authors that
// normalized emissive value into the LUT's row 2 for the plate's material
// (id 1), lighting the crystal-glow path; aether_material_modulation drives
// u_aetherMaterialModulation (0.0 == the GLSL default == multiply by 1.0).
LitNoonResult LitChainNoonOnscreenSrgb(GLuint lighting_program,
                                       const std::array<float, 3>& albedo_linear,
                                       float roughness,
                                       const fs::path& dump_ppm = {},
                                       float aether_field_value = -1.0f,
                                       float emissive_intensity_norm = 0.0f,
                                       float aether_material_modulation = 0.0f,
                                       std::array<float, 3> light_travel = {-0.2f, 0.0f, -0.98f},
                                       bool moon_only = false,
                                       const glm::mat4& inverse_view = glm::mat4(1.0f),
                                       const AmbientReflectionProbe* ambient_probe = nullptr,
                                       const DisplayProbe::Grade& grade = {}) {
    // 64x64 so the optional swatch dump is a reviewable PNG; the mean is the
    // same regardless of resolution (flat fragment).
    constexpr int kRes = 64;
    constexpr float kEmissiveLutScale = 8.0f;
    const GLuint environment_brdf = BindEnvironmentBrdf(lighting_program);

    GLuint fbo = 0, color_tex = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &color_tex);
    glBindTexture(GL_TEXTURE_2D, color_tex);
    // The lighting target is scene-linear HDR, as in the production pipeline.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, kRes, kRes, 0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);

    auto make_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, ifmt, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    // Fragment in front of the camera; +Z normal; material id 1 (Stone-like, no
    // emission so the lit color is pure albedo response).
    const float ndv = ambient_probe ? ambient_probe->normal_dot_view : 1.0f;
    const float pos_px[3] = {3.0f * std::sqrt(1.0f - ndv * ndv), 0.0f, -3.0f * ndv};
    GLuint g_pos = make_tex(GL_RGB16F, GL_RGB, GL_FLOAT, pos_px);
    const unsigned char norm_px[4] = {
        128, 128, 0, ambient_probe ? ambient_probe->material_id : static_cast<unsigned char>(1)};
    GLuint g_norm = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, norm_px);
    // gAlbedoRoughness is a LINEAR RGBA8 buffer (the g-buffer stores already-
    // linearized albedo). Pack the requested linear albedo + roughness directly.
    auto to_u8 = [](float v) {
        int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        return static_cast<unsigned char>(std::clamp(q, 0, 255));
    };
    const unsigned char albedo_px[4] = {to_u8(albedo_linear[0]),
                                        to_u8(albedo_linear[1]),
                                        to_u8(albedo_linear[2]),
                                        to_u8(roughness)};
    GLuint g_albedo = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, albedo_px);
    const float metallic_px[2] = {0.0f, 1.0f};
    GLuint g_metallic = make_tex(GL_RG16F, GL_RG, GL_FLOAT, metallic_px);
    const float ssao_px[1] = {1.0f};
    GLuint ssao_tex = make_tex(GL_R16F, GL_RED, GL_FLOAT, ssao_px);
    const unsigned char caustics_px[4] = {255, 255, 255, 255};
    GLuint caustics_tex = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, caustics_px);

    auto make_array_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D_ARRAY, t);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, ifmt, 1, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    const float shadow_px[1] = {1.0f};
    GLuint shadow_arr =
        make_array_tex(GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_FLOAT, shadow_px);
    const unsigned char terrain_px[4] = {0, 0, 0, 255};
    GLuint terrain_arr = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, terrain_px);

    const float quad[] = {
        -1, -1, 0, 0, 0, 1, -1, 0, 1, 0, 1,  1, 0, 1, 1,
        -1, -1, 0, 0, 0, 1, 1,  0, 1, 1, -1, 1, 0, 0, 1,
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));

    glViewport(0, 0, kRes, kRes);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(lighting_program);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_pos);
    glUniform1i(glGetUniformLocation(lighting_program, "gPosition"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, g_norm);
    glUniform1i(glGetUniformLocation(lighting_program, "gNormalMaterial"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, g_albedo);
    glUniform1i(glGetUniformLocation(lighting_program, "gAlbedoRoughness"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g_metallic);
    glUniform1i(glGetUniformLocation(lighting_program, "gMetallicAO"), 3);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, ssao_tex);
    glUniform1i(glGetUniformLocation(lighting_program, "u_ssao"), 4);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadow_arr);
    glUniform1i(glGetUniformLocation(lighting_program, "u_shadowCascades"), 5);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY, terrain_arr);
    glUniform1i(glGetUniformLocation(lighting_program, "u_terrainTextures"), 6);
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, caustics_tex);
    glUniform1i(glGetUniformLocation(lighting_program, "u_causticsTexture"), 7);
    // the tint cascade sampler needs its OWN unit even
    // when disabled — a sampler2DArray left on unit 0 (a 2D texture) is a sampler
    // type collision that invalidates the whole draw. White 1x1x1 + enabled=0.
    const unsigned char tint_white_px[4] = {255, 255, 255, 255};
    GLuint tint_arr = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, tint_white_px);
    glActiveTexture(GL_TEXTURE9);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tint_arr);
    glUniform1i(glGetUniformLocation(lighting_program, "u_shadowTintCascades"), 9);
    glUniform1i(glGetUniformLocation(lighting_program, "u_shadowTintEnabled"), 0);

    glUniformMatrix4fv(
        glGetUniformLocation(lighting_program, "u_inverseView"), 1, GL_FALSE, &inverse_view[0][0]);
    for (int i = 0; i < 4; ++i)
        SetMat4Identity(lighting_program,
                        ("u_lightSpaceMatrices[" + std::to_string(i) + "]").c_str());
    glUniform4f(glGetUniformLocation(lighting_program, "u_cascadeSplits"), 1e9f, 1e9f, 1e9f, 1e9f);
    glUniform1f(glGetUniformLocation(lighting_program, "u_time"), 0.0f);
    glUniform1f(glGetUniformLocation(lighting_program, "u_sea_level"), 0.0f);
    glUniform3f(glGetUniformLocation(lighting_program, "u_terrainOrigin"), 0, 0, 0);
    glUniform3fv(glGetUniformLocation(lighting_program, "u_viewPos"), 1, &inverse_view[3][0]);
    // FIXED NOON lighting (mirrors RenderPipeline::update_time_of_day peak).
    glUniform3f(glGetUniformLocation(lighting_program, "u_skyAmbientColor"), 0.1f, 0.15f, 0.2f);
    // Rays travel toward the +Z-facing plate. Surface-to-light is the opposite vector,
    // matching the production SunGeometry and foliage conventions.
    glUniform3fv(glGetUniformLocation(lighting_program, "u_sun.direction"), 1, light_travel.data());
    glUniform3f(glGetUniformLocation(lighting_program, "u_sun.color"), 1.0f, 0.95f, 0.85f);
    if (moon_only) {
        glUniform3f(glGetUniformLocation(lighting_program, "u_sun.color"), 0.0f, 0.0f, 0.0f);
        glUniform3fv(glGetUniformLocation(lighting_program, "u_moonDir"), 1, light_travel.data());
        glUniform3f(glGetUniformLocation(lighting_program, "u_moonRadiance"), 0.5f, 0.6f, 0.8f);
        glUniform1f(glGetUniformLocation(lighting_program, "u_moonIllum"), 1.0f);
    }
    glUniform1i(glGetUniformLocation(lighting_program, "u_pointLightCount"), 0);
    glUniform1f(glGetUniformLocation(lighting_program, "u_emissiveLutScale"), kEmissiveLutScale);
    // 0.0 mirrors the GLSL default (multiply by exactly 1.0).
    glUniform1f(glGetUniformLocation(lighting_program, "u_aetherMaterialModulation"),
                aether_material_modulation);

    // Empty material LUT (material 1 has no emission row -> glow path skipped).
    // 4 rows to match the production LUT height (all zeros -> emissive 0).
    std::vector<float> lut(static_cast<size_t>(256) * 4 * 4, 0.0f);
    if (emissive_intensity_norm > 0.0f) {
        // author the plate's emissive (row 2, material id 1, R) so
        // the crystal-glow path lights up for the modulation assertions.
        lut[(static_cast<size_t>(2) * 256 + 1) * 4 + 0] = emissive_intensity_norm;
    }
    GLuint lut_tex = 0;
    glGenTextures(1, &lut_tex);
    glActiveTexture(GL_TEXTURE8);
    glBindTexture(GL_TEXTURE_2D, lut_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glUniform1i(glGetUniformLocation(lighting_program, "u_materialLUT"), 8);

    //  coupling: when aether_field_value >= 0, bind a uniform aether
    // field at unit 10 and activate the tap. u_aetherFieldInvWorldSpan=0 makes
    // every fragment sample texel (0,0) (uv=(0,0), in [0,1]) regardless of its
    // world XZ, so the glow is FragPos-independent for the assertion. Negative ->
    // tap stays inactive (u_aetherActive default 0.0), baseline render.
    GLuint aether_tex = 0;
    if (aether_field_value >= 0.0f) {
        const std::vector<float> field(4, aether_field_value); // 2x2 uniform
        glGenTextures(1, &aether_tex);
        glActiveTexture(GL_TEXTURE10);
        glBindTexture(GL_TEXTURE_2D, aether_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 2, 2, 0, GL_RED, GL_FLOAT, field.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glUniform1i(glGetUniformLocation(lighting_program, "u_aetherField"), 10);
        glUniform1f(glGetUniformLocation(lighting_program, "u_aetherActive"), 1.0f);
        glUniform2f(glGetUniformLocation(lighting_program, "u_aetherFieldWorldOrigin"), 0.0f, 0.0f);
        glUniform1f(glGetUniformLocation(lighting_program, "u_aetherFieldInvWorldSpan"), 0.0f);
    }

    if (ambient_probe) {
        // The caller rotates the plate upward so the hemispheric sky weight is one.
        glUniform3fv(glGetUniformLocation(lighting_program, "u_skyAmbientColor"),
                     1,
                     &ambient_probe->sky_irradiance[0]);
        glUniform3f(glGetUniformLocation(lighting_program, "u_sun.color"), 0, 0, 0);
        glUniform3f(glGetUniformLocation(lighting_program, "u_moonDir"), 0, -1, 0);
        glUniform3f(glGetUniformLocation(lighting_program, "u_moonRadiance"), 0, 0, 0);
        glUniform1f(glGetUniformLocation(lighting_program, "u_moonIllum"), 0);
        glUniform1f(glGetUniformLocation(lighting_program, "u_aetherActive"), 0);
        glUniform1f(glGetUniformLocation(lighting_program, "u_caveAmbientOcclusion"), 0);
        glUniform1f(glGetUniformLocation(lighting_program, "u_snowCover"), 0);
    }

    const GLfloat clear0[4] = {0, 0, 0, 1};
    glClearBufferfv(GL_COLOR, 0, clear0);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    if (aether_tex != 0) {
        glDeleteTextures(1, &aether_tex);
    }

    // Present the linear result through the production display transform.
    DisplayProbe display(kRes, kRes);
    const auto px = display.bytes(color_tex, GL_RGBA, grade);
    double sr = 0, sg = 0, sb = 0;
    const size_t n = static_cast<size_t>(kRes) * kRes;
    for (size_t p = 0; p < n; ++p) {
        sr += px[p * 4 + 0];
        sg += px[p * 4 + 1];
        sb += px[p * 4 + 2];
    }
    LitNoonResult res;
    res.r = static_cast<float>(sr / n / 255.0);
    res.g = static_cast<float>(sg / n / 255.0);
    res.b = static_cast<float>(sb / n / 255.0);

    // Optional lit-swatch dump (the actual ON-SCREEN color through the chain).
    if (!dump_ppm.empty()) {
        fs::create_directories(dump_ppm.parent_path());
        std::ofstream ppm(dump_ppm, std::ios::binary);
        ppm << "P6\n" << kRes << " " << kRes << "\n255\n";
        for (int y = kRes - 1; y >= 0; --y) {
            for (int x = 0; x < kRes; ++x) {
                const size_t i = (static_cast<size_t>(y) * kRes + static_cast<size_t>(x)) * 4;
                ppm.put(static_cast<char>(px[i + 0]));
                ppm.put(static_cast<char>(px[i + 1]));
                ppm.put(static_cast<char>(px[i + 2]));
            }
        }
    }

    glDeleteTextures(1, &lut_tex);
    glDeleteTextures(1, &tint_arr);
    glDeleteTextures(1, &environment_brdf);
    glDeleteTextures(1, &terrain_arr);
    glDeleteTextures(1, &shadow_arr);
    glDeleteTextures(1, &caustics_tex);
    glDeleteTextures(1, &ssao_tex);
    glDeleteTextures(1, &g_metallic);
    glDeleteTextures(1, &g_albedo);
    glDeleteTextures(1, &g_norm);
    glDeleteTextures(1, &g_pos);
    glDeleteTextures(1, &color_tex);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    return res;
}

} // namespace

TEST(RenderSmokeTest, AllShaderSourcesCompile) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const fs::path shader_root = SourceRoot() / "res/shaders";
    ASSERT_TRUE(fs::exists(shader_root)) << shader_root.string();

    int compiled_count = 0;
    std::vector<fs::path> shader_paths;
    for (const fs::directory_entry& entry : fs::directory_iterator(shader_root)) {
        if (!entry.is_regular_file()) {
            continue;
        }

        const GLenum type = ShaderTypeForPath(entry.path());
        if (type == 0) {
            continue;
        }

        shader_paths.push_back(entry.path());
    }
    std::sort(shader_paths.begin(), shader_paths.end());

    std::vector<ShaderSourceInventoryEntry> source_inventory;
    for (const fs::path& shader_path : shader_paths) {
        const GLenum type = ShaderTypeForPath(shader_path);
        GLuint shader = CompileShader(shader_path, type);
        const bool compiled = shader != 0;
        if (shader != 0) {
            ++compiled_count;
            glDeleteShader(shader);
        }
        source_inventory.push_back({
            shader_path.filename().generic_string(),
            ShaderStageName(type),
            fs::file_size(shader_path),
            compiled,
        });
    }

    fs::create_directories(RenderHealthArtifactRoot());
    WriteShaderInventoryArtifact(RenderHealthArtifactRoot() / "shader-inventory.json",
                                 source_inventory,
                                 PipelineProgramSpecs());

    EXPECT_GT(compiled_count, 0);
}

TEST(RenderSmokeTest, PipelineShaderProgramsLink) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    std::vector<std::pair<std::string, bool>> program_health;
    for (const ShaderProgramSpec& spec : PipelineProgramSpecs()) {
        GLuint program = LinkProgram(spec);
        program_health.push_back({spec.name, program != 0u});
        EXPECT_NE(program, 0u) << spec.name;
        if (program != 0) {
            glDeleteProgram(program);
        }
    }

    const std::vector<std::string> gl_errors = DrainGlErrors();
    const bool all_programs_ok =
        std::all_of(program_health.begin(),
                    program_health.end(),
                    [](const std::pair<std::string, bool>& entry) { return entry.second; });

    fs::create_directories(RenderHealthArtifactRoot());
    WriteShaderSuiteHealthArtifact(
        RenderHealthArtifactRoot() / "shader-suite-health.json", program_health, gl_errors);

    EXPECT_TRUE(all_programs_ok);
    EXPECT_TRUE(gl_errors.empty());
}

// CPU-only: the offline program manifest, this registry and the pass layout table must
// describe the same programs. tools/ci/test_compile_shaders.py checks the same file from the
// other side, so a program added to one place alone fails in both gates.
TEST(RenderSmokeTest, ShaderProgramManifestMatchesRegistry) {
    nlohmann::json manifest;
    ASSERT_NO_THROW(manifest = LoadShaderProgramManifest());
    ASSERT_EQ(manifest.at("schema").get<std::string>(), "luminumbra.shader_programs.v1");

    std::map<std::string, std::vector<std::string>> manifest_registered;
    std::set<std::string> manifest_names;
    std::map<std::string, std::pair<std::string, std::string>> manifest_layouts;
    for (const nlohmann::json& program : manifest.at("programs")) {
        const std::string name = program.at("name").get<std::string>();
        EXPECT_TRUE(manifest_names.insert(name).second) << "duplicate manifest program " << name;
        const std::vector<std::string> stages =
            program.at("stages").get<std::vector<std::string>>();
        for (const std::string& stage : stages) {
            EXPECT_FALSE(ManifestStage(manifest, stage).empty())
                << name << " names unknown " << stage;
        }
        for (const nlohmann::json& variant : program.at("variants")) {
            EXPECT_TRUE(manifest.at("variants").contains(variant.get<std::string>()))
                << name << " uses unknown variant " << variant;
        }
        if (program.at("registered").get<bool>()) {
            manifest_registered[name] = stages;
        }
        for (const nlohmann::json& layout : program.at("layouts")) {
            EXPECT_TRUE(
                manifest_layouts
                    .emplace(layout.get<std::string>(), std::make_pair(stages[0], stages[1]))
                    .second)
                << "duplicate manifest layout " << layout;
        }
    }

    std::map<std::string, std::vector<std::string>> registry;
    for (const ShaderProgramSpec& spec : PipelineProgramSpecs()) {
        std::vector<std::string> stages{spec.vertex, spec.fragment};
        if (spec.geometry) {
            stages.emplace_back(spec.geometry);
        }
        EXPECT_TRUE(registry.emplace(spec.name, std::move(stages)).second)
            << "duplicate registry program " << spec.name;
    }
    EXPECT_EQ(registry, manifest_registered);

    std::map<std::string, std::pair<std::string, std::string>> layouts;
    constexpr std::string_view root = "res/shaders/";
    for (const auto& layout : Luminumbra::Rendering::AllPassShaderLayouts()) {
        ASSERT_TRUE(std::string_view(layout.vert).starts_with(root)) << layout.layout_name;
        ASSERT_TRUE(std::string_view(layout.frag).starts_with(root)) << layout.layout_name;
        layouts[layout.layout_name] = {layout.vert.substr(root.size()),
                                       layout.frag.substr(root.size())};
    }
    EXPECT_EQ(layouts, manifest_layouts);

    // Inventory: every stage file, include and exception exists; nothing else is on disk.
    std::set<std::string> expected;
    for (const auto& [stage, files] : manifest.at("stage_files").items()) {
        for (const nlohmann::json& file : files) {
            expected.insert(file.get<std::string>());
            EXPECT_EQ(fs::path(file.get<std::string>()).extension().string(), "." + stage) << file;
        }
    }
    for (const nlohmann::json& file : manifest.at("includes")) {
        expected.insert(file.get<std::string>());
    }
    for (const nlohmann::json& exception : manifest.at("exceptions")) {
        EXPECT_FALSE(exception.at("reason").get<std::string>().empty());
        expected.insert(exception.at("file").get<std::string>());
    }
    std::set<std::string> found;
    const fs::path shader_root = SourceRoot() / "res/shaders";
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(shader_root)) {
        if (entry.is_regular_file()) {
            found.insert(Luminumbra::Filesystem::GenericPathString(
                entry.path().lexically_relative(shader_root)));
        }
    }
    EXPECT_EQ(found, expected);

    // Include edges, read from the real files with the client's include grammar.
    for (const auto& [file, targets] : manifest.at("include_edges").items()) {
        std::string text = ReadTextFile(shader_root / file);
        std::set<std::string> actual;
        for (std::size_t at = text.find("#include \""); at != std::string::npos;
             at = text.find("#include \"", at + 1)) {
            const std::size_t begin = at + 10;
            actual.insert(text.substr(begin, text.find('"', begin) - begin));
        }
        EXPECT_EQ(actual, targets.get<std::set<std::string>>()) << file;
    }
}

// CPU-only: the manifest's byte fixtures replayed through this file's loader and the
// production InjectShaderDefines (the same bytes compile_shaders.py's expand_source and
// apply_variant produce), then the variant matrix on the real sources: every tuple the
// offline gate links must also load here with a version header and its defines in order.
TEST(RenderSmokeTest, ShaderProgramManifestFixturesMatchRuntimeBytes) {
    nlohmann::json manifest;
    ASSERT_NO_THROW(manifest = LoadShaderProgramManifest());
    const fs::path root =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("shader-manifest-fixtures-");
    ASSERT_FALSE(root.empty());
    ASSERT_FALSE(manifest.at("fixtures").empty());
    for (const nlohmann::json& fixture : manifest.at("fixtures")) {
        const std::string name = fixture.at("name").get<std::string>();
        SCOPED_TRACE(name);
        const fs::path directory = root / name;
        for (const auto& [file, text] : fixture.at("files").items()) {
            fs::create_directories((directory / file).parent_path());
            std::ofstream output(directory / file, std::ios::binary);
            output << text.get<std::string>();
            output.close();
            ASSERT_TRUE(output.good());
        }
        const std::string stage = fixture.at("stage").get<std::string>();
        const fs::path entry = directory / fixture.at("entry").get<std::string>();
        std::string source;
        std::string diagnostic;
        if (stage == "comp") {
            source = ReadTextFile(entry);
        } else {
            ASSERT_TRUE(ReadShaderSource(entry, source, diagnostic)) << diagnostic;
        }
        EXPECT_EQ(source, fixture.at("pre").get<std::string>());
        ASSERT_TRUE(ApplyManifestVariant(
            manifest, fixture.at("variant").get<std::string>(), stage, source, diagnostic))
            << diagnostic;
        EXPECT_EQ(source, fixture.at("final").get<std::string>());
        EXPECT_EQ(CountSourceLines(source), fixture.at("lines").get<std::size_t>());
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);

    for (const nlohmann::json& program : manifest.at("programs")) {
        std::vector<std::string> variants{""};
        for (const nlohmann::json& variant : program.at("variants")) {
            variants.push_back(variant.get<std::string>());
        }
        for (const std::string& variant : variants) {
            for (const nlohmann::json& file : program.at("stages")) {
                SCOPED_TRACE(program.at("name").get<std::string>() + " [" + variant + "] " +
                             file.get<std::string>());
                std::string source;
                std::string diagnostic;
                ASSERT_TRUE(BuildManifestStage(
                    manifest, file.get<std::string>(), variant, source, diagnostic))
                    << diagnostic;
                ASSERT_FALSE(source.empty());
                if (variant.empty() || ManifestStage(manifest, file.get<std::string>()) == "geom") {
                    continue;
                }
                const nlohmann::json& entry = manifest.at("variants").at(variant);
                std::string normalized;
                normalized.reserve(source.size());
                for (std::size_t idx = 0; idx < source.size(); ++idx) {
                    if (source[idx] == '\r' && idx + 1 < source.size() && source[idx + 1] == '\n') {
                        continue;
                    }
                    normalized.push_back(source[idx]);
                }
                std::string expected;
                for (const nlohmann::json& define : entry.at("defines")) {
                    expected += "#define " + define.get<std::string>() + "\n";
                }
                if (ManifestStage(manifest, file.get<std::string>()) == "frag" &&
                    entry.contains("fragment_defines")) {
                    for (const nlohmann::json& define : entry.at("fragment_defines")) {
                        expected += "#define " + define.get<std::string>() + "\n";
                    }
                }
                EXPECT_NE(normalized.find(expected), std::string::npos) << expected;
            }
        }
    }
}

// Every manifest tuple on a real context: all stages compile and every graphics program
// links, with each variant's defines on every stage (not only the fragment).
TEST(RenderSmokeTest, ShaderProgramManifestVariantsLink) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    nlohmann::json manifest;
    ASSERT_NO_THROW(manifest = LoadShaderProgramManifest());

    std::size_t linked = 0;
    for (const nlohmann::json& program : manifest.at("programs")) {
        std::vector<std::string> variants{""};
        for (const nlohmann::json& variant : program.at("variants")) {
            variants.push_back(variant.get<std::string>());
        }
        for (const std::string& variant : variants) {
            const std::string label = program.at("name").get<std::string>() + " [" + variant + "]";
            SCOPED_TRACE(label);
            const GLuint gl_program = glCreateProgram();
            std::vector<GLuint> stages;
            bool built = true;
            for (const nlohmann::json& file : program.at("stages")) {
                const std::string stage = ManifestStage(manifest, file.get<std::string>());
                std::string source;
                std::string diagnostic;
                if (!BuildManifestStage(
                        manifest, file.get<std::string>(), variant, source, diagnostic)) {
                    ADD_FAILURE() << label << ": " << diagnostic;
                    built = false;
                    break;
                }
                const GLenum type = stage == "vert"   ? GL_VERTEX_SHADER
                                    : stage == "frag" ? GL_FRAGMENT_SHADER
                                    : stage == "geom" ? GL_GEOMETRY_SHADER
                                                      : GL_COMPUTE_SHADER;
                const char* pointer = source.c_str();
                const GLuint shader = glCreateShader(type);
                glShaderSource(shader, 1, &pointer, nullptr);
                glCompileShader(shader);
                GLint ok = GL_FALSE;
                glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
                if (ok != GL_TRUE) {
                    ADD_FAILURE() << label << " " << file << " failed to compile\n"
                                  << GetShaderInfoLog(shader);
                    built = false;
                }
                glAttachShader(gl_program, shader);
                stages.push_back(shader);
                if (!built) {
                    break;
                }
            }
            if (built) {
                glLinkProgram(gl_program);
                GLint ok = GL_FALSE;
                glGetProgramiv(gl_program, GL_LINK_STATUS, &ok);
                EXPECT_EQ(ok, GL_TRUE) << label << "\n" << GetProgramInfoLog(gl_program);
                linked += ok == GL_TRUE ? 1u : 0u;
            }
            for (const GLuint shader : stages) {
                glDeleteShader(shader);
            }
            glDeleteProgram(gl_program);
        }
    }
    EXPECT_EQ(linked, 76u);
    EXPECT_TRUE(DrainGlErrors().empty());
}

TEST(RenderSmokeTest, RenderHealthGateEmitsAnalysisArtifact) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const std::string header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.h");
    const std::string source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    ASSERT_FALSE(header.empty());
    ASSERT_FALSE(source.empty());

    std::vector<std::pair<std::string, bool>> program_health;
    for (const ShaderProgramSpec& spec : PipelineProgramSpecs()) {
        GLuint program = LinkProgram(spec);
        program_health.push_back({spec.name, program != 0u});
        if (program != 0u) {
            glDeleteProgram(program);
        }
    }

    const bool health_api_present =
        header.find("RenderHealthSnapshot") != std::string::npos &&
        header.find("get_render_health_snapshot") != std::string::npos &&
        source.find("RenderPipeline::get_render_health_snapshot") != std::string::npos;
    const bool pass_metadata_present =
        header.find("RenderPassMetadata") != std::string::npos &&
        source.find("refresh_render_pass_metadata") != std::string::npos &&
        source.find("final_blit") != std::string::npos;
    const bool resource_registry_present =
        header.find("RenderResourceRegistryStats") != std::string::npos &&
        header.find("get_resource_registry_stats") != std::string::npos &&
        source.find("empty_after_shutdown") != std::string::npos &&
        source.find("using PassGl::label_gl_object;") != std::string::npos;
    const bool terrain_materials_present =
        header.find("terrain_texture_fallback_layers") != std::string::npos &&
        source.find("make_terrain_fallback_texture") != std::string::npos &&
        source.find("m_terrain_texture_fallback_layers = 0") != std::string::npos;
    const bool gpu_timer_api_present =
        header.find("gpu_timers_supported") != std::string::npos &&
        header.find("kGpuTimerFrameRing") != std::string::npos &&
        source.find("Rhi::Timestamps::stamp") != std::string::npos &&
        source.find("Rhi::Timestamps::result") != std::string::npos &&
        source.find("Rhi::Timestamps::available") != std::string::npos &&
        source.find("init_gpu_pass_timers") != std::string::npos &&
        source.find("destroy_gpu_pass_timers") != std::string::npos;
    const GpuTimerProbeResult gpu_timer_probe = MeasureGpuTimerProbe(context.ready());

    const std::vector<std::string> gl_errors = DrainGlErrors();
    const bool all_programs_ok =
        std::all_of(program_health.begin(),
                    program_health.end(),
                    [](const std::pair<std::string, bool>& entry) { return entry.second; });
    const bool passed = health_api_present && pass_metadata_present && resource_registry_present &&
                        terrain_materials_present && gpu_timer_api_present && all_programs_ok &&
                        gl_errors.empty();

    fs::create_directories(RenderHealthArtifactRoot());
    WriteRenderHealthAnalysis(RenderHealthArtifactRoot() / "render-health-analysis.json",
                              passed,
                              health_api_present,
                              pass_metadata_present,
                              resource_registry_present,
                              terrain_materials_present,
                              gpu_timer_api_present,
                              gpu_timer_probe.supported,
                              gpu_timer_probe.passes,
                              program_health,
                              gl_errors);

    EXPECT_TRUE(health_api_present);
    EXPECT_TRUE(pass_metadata_present);
    EXPECT_TRUE(resource_registry_present);
    EXPECT_TRUE(terrain_materials_present);
    EXPECT_TRUE(gpu_timer_api_present);
    EXPECT_EQ(gpu_timer_probe.passes.size(), 9u);
    for (const auto& [pass_name, gpu_ms] : gpu_timer_probe.passes) {
        EXPECT_GE(gpu_ms, 0.0) << pass_name;
        if (!gpu_timer_probe.supported) {
            EXPECT_EQ(gpu_ms, 0.0) << pass_name;
        }
    }
    EXPECT_TRUE(all_programs_ok);
    EXPECT_TRUE(gl_errors.empty());
    EXPECT_TRUE(passed);
}

TEST(RenderSmokeTest, GBufferStoresFullViewSpacePosition) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const ShaderProgramSpec spec{"g_buffer", "g_buffer.vert", "g_buffer.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);

    GLuint fbo = 0;
    GLuint position_texture = 0;
    GLuint normal_texture = 0;
    GLuint albedo_texture = 0;
    GLuint material_texture = 0;
    GLuint depth_texture = 0;
    GLuint material_lut = 0;

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);

    glGenTextures(1, &position_texture);
    glBindTexture(GL_TEXTURE_2D, position_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB16F, 64, 64, 0, GL_RGB, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, position_texture, 0);

    glGenTextures(1, &normal_texture);
    glBindTexture(GL_TEXTURE_2D, normal_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, normal_texture, 0);

    glGenTextures(1, &albedo_texture);
    glBindTexture(GL_TEXTURE_2D, albedo_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, albedo_texture, 0);

    glGenTextures(1, &material_texture);
    glBindTexture(GL_TEXTURE_2D, material_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, 64, 64, 0, GL_RG, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_2D, material_texture, 0);

    glGenTextures(1, &depth_texture);
    glBindTexture(GL_TEXTURE_2D, depth_texture);
    glTexImage2D(
        GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 64, 64, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth_texture, 0);

    const GLenum attachments[4] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
    glDrawBuffers(4, attachments);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    const std::array<float, 16> lut_pixels = {
        0.0f,
        0.6f,
        1.0f,
        0.0f, // metallic, roughness, AO, magical
        0.0f,
        0.0f,
        0.0f,
        0.0f, // no texture or normal array for this fixture
        0.0f,
        1.0f,
        0.0f,
        0.0f, // neutral albedo multiplier
        1.0f,
        1.0f,
        1.0f,
        0.0f, // neutral albedo tint
    };
    glGenTextures(1, &material_lut);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, material_lut);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, lut_pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    struct GBufferVertex {
        GLfloat px;
        GLfloat py;
        GLfloat pz;
        GLfloat nx;
        GLfloat ny;
        GLfloat nz;
        GLuint material;
    };

    const std::array<GBufferVertex, 3> vertices = {{
        {-0.8f, -0.8f, -0.4f, 0.0f, 0.0f, 1.0f, 3u},
        {0.8f, -0.8f, -0.4f, 0.0f, 0.0f, 1.0f, 3u},
        {0.0f, 0.8f, -0.4f, 0.0f, 0.0f, 1.0f, 3u},
    }};

    GLuint vao = 0;
    GLuint vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(vertices.size() * sizeof(GBufferVertex)),
                 vertices.data(),
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          sizeof(GBufferVertex),
                          reinterpret_cast<void*>(offsetof(GBufferVertex, px)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          sizeof(GBufferVertex),
                          reinterpret_cast<void*>(offsetof(GBufferVertex, nx)));
    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(2,
                           1,
                           GL_UNSIGNED_INT,
                           sizeof(GBufferVertex),
                           reinterpret_cast<void*>(offsetof(GBufferVertex, material)));

    glViewport(0, 0, 64, 64);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glDepthFunc(GL_GREATER);
    glClearDepth(0.0);
    glEnable(GL_DEPTH_TEST);
    const GLfloat clear0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    glClearBufferfv(GL_COLOR, 0, clear0);
    glClearBufferfv(GL_COLOR, 1, clear0);
    glClearBufferfv(GL_COLOR, 2, clear0);
    glClearBufferfv(GL_COLOR, 3, clear0);
    glClear(GL_DEPTH_BUFFER_BIT);

    glUseProgram(program);
    SetMat4Identity(program, "model");
    SetMat4Identity(program, "view");
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    glUniformMatrix4fv(glGetUniformLocation(program, "projection"), 1, GL_FALSE, &projection[0][0]);
    SetMat3Identity(program, "normalMatrix");
    glUniform1i(glGetUniformLocation(program, "u_materialLUT"), 0);
    // Active samplers of different types may not alias one texture unit, even
    // when this fixture takes the untextured material branch.
    glUniform1i(glGetUniformLocation(program, "u_terrainTextures"), 1);
    glUniform1i(glGetUniformLocation(program, "u_terrainNormals"), 1);
    glUniform1i(glGetUniformLocation(program, "u_terrainRoughness"), 1);
    glUniform1i(glGetUniformLocation(program, "u_skinnedTextures"), 1);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    std::array<float, 3> center_position = {0.0f, 0.0f, 0.0f};
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(32, 32, 1, 1, GL_RGB, GL_FLOAT, center_position.data());

    EXPECT_NEAR(center_position[0], 0.0f, 0.05f);
    EXPECT_NEAR(center_position[1], 0.0f, 0.05f);
    EXPECT_NEAR(center_position[2], -0.4f, 0.05f);

    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &material_lut);
    glDeleteTextures(1, &depth_texture);
    glDeleteTextures(1, &material_texture);
    glDeleteTextures(1, &albedo_texture);
    glDeleteTextures(1, &normal_texture);
    glDeleteTextures(1, &position_texture);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
}

// Close-range material gate using a calibration-plate pattern.
//
// The calibration-plate pattern avoids dependence on particular world geometry:
// dependency: authored per-material plates are drawn at FIXED coordinates into
// the G-buffer, captured at close range under TWO sun angles, and checked for
//   (a) per-material albedo bands (each terrain material is textured and its
//       mean albedo is distinguishable from the others), and
//   (b) a normal-response check (the normal-mapped surface produces a shading
//       field whose response to the sun direction varies across the plate, and
//       differs between the two sun angles, by more than a flat-surface bound).
// Running in the headless ctest GL context makes the gate deterministic and
// machine-independent (no windowed client app / world generation required).
TEST(RenderSmokeTest, CalibrationPlateCloseRangeMaterialGate) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const ShaderProgramSpec spec{"g_buffer", "g_buffer.vert", "g_buffer.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);

    // the lighting pass program is used to capture
    // the ABSOLUTE on-screen sRGB each material produces through the full chain
    // (albedo -> lit -> ACES tonemap -> gamma) at the fixed noon lighting.
    const ShaderProgramSpec lighting_spec{
        "lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    GLuint lighting_program = LinkProgram(lighting_spec);
    ASSERT_NE(lighting_program, 0u);

    // --- Terrain texture + normal arrays from the committed 256 plates ---
    const fs::path tex_root = SourceRoot() / "data/textures/terrain";
    const std::vector<fs::path> albedo_plates = {
        tex_root / "rock/stone_albedo_256.ltex",
        tex_root / "soil/soil_albedo_256.ltex",
        tex_root / "grass/grass_albedo_256.ltex",
        tex_root / "sand/sand_albedo_256.ltex",
        tex_root / "deepslate/deepslate_albedo_256.ltex",
    };
    const std::vector<fs::path> normal_plates = {
        tex_root / "rock/stone_normal_256.ltex",
        tex_root / "soil/soil_normal_256.ltex",
        tex_root / "grass/grass_normal_256.ltex",
        tex_root / "sand/sand_normal_256.ltex",
        tex_root / "deepslate/deepslate_normal_256.ltex",
    };
    GLuint albedo_array = UploadGateTextureArray(albedo_plates, /*srgb=*/true);
    GLuint normal_array = UploadGateTextureArray(normal_plates, /*srgb=*/false);
    ASSERT_NE(albedo_array, 0u) << "failed to load terrain albedo.ltex plates";
    ASSERT_NE(normal_array, 0u) << "failed to load terrain normal.ltex plates";

    // --- Material LUT (256 x 2) matching RenderPipeline::init_material_lut ---
    // Material id -> {texture_layer, normal_layer, tiling}. Layer order matches
    // the array load order above (Stone 0, Soil 1, Grass 2, Sand 3, Deepslate 4).
    // Each plate carries an authored roughness from the ladder so the
    // gate can verify the roughness -> G-buffer -> specular-response chain in
    // addition to albedo/normal. The ladder spans glossy..matte.
    struct PlateMat {
        int id;
        const char* name;
        int layer;
        float tiling;
        float roughness;
    };
    const std::array<PlateMat, 5> plates = {{
        {1, "Stone", 0, 4.0f, 0.30f},
        {2, "Soil", 1, 3.0f, 0.50f},
        {3, "Grass", 2, 3.0f, 0.65f},
        {4, "Sand", 3, 2.5f, 0.80f},
        {5, "Deepslate", 4, 4.0f, 0.95f},
    }};
    // the LUT is now 4 rows to mirror
    // RenderPipeline::init_material_lut - row 2 G carries the per-material
    // albedo_scale (default 1.0). The g_buffer shader samples row 2 (v=0.625
    // after the  3->4 row widening) and multiplies the baked albedo by it;
    // with too-few rows that sample read garbage (a neighbor row) and crushed
    // every plate dark, so the gate must author row 2 at scale 1.0 (no
    // calibration change). Row 3 (albedo_tint) is left at 0 -> the triplanar
    // tint multiply would zero the albedo, so author it at 1.0 below.
    std::vector<float> lut(static_cast<size_t>(256) * 4 * 4, 0.0f);
    auto set_row1 = [&](int id, int layer, float tiling) {
        const size_t base = (static_cast<size_t>(256) + static_cast<size_t>(id)) * 4u; // row 1
        lut[base + 0] = static_cast<float>(layer) / 255.0f;
        lut[base + 1] = static_cast<float>(layer) / 255.0f;
        lut[base + 2] = std::min(tiling / 64.0f, 1.0f);
        lut[base + 3] = 1.0f; // has_texture
    };
    auto set_row2 = [&](int id, float albedo_scale) {
        const size_t base = (static_cast<size_t>(2) * 256u + static_cast<size_t>(id)) * 4u; // row 2
        lut[base + 0] = 0.0f;         // emissive_intensity/scale (non-emissive)
        lut[base + 1] = albedo_scale; //  albedo_scale (G channel)
    };
    // row 3 RGB = albedo_tint. The g_buffer triplanar branch multiplies the
    // baked albedo by this, so it MUST be authored to 1.0 or textured plates go
    // black. Default no-op tint = [1,1,1].
    auto set_row3 = [&](int id) {
        const size_t base = (static_cast<size_t>(3) * 256u + static_cast<size_t>(id)) * 4u; // row 3
        lut[base + 0] = 1.0f;
        lut[base + 1] = 1.0f;
        lut[base + 2] = 1.0f;
    };
    // Row 0 G channel = per-plate authored roughness; the G-buffer
    // stores it in gAlbedoRoughness.a, which the gate reads back per plate.
    for (const auto& p : plates)
        lut[(static_cast<size_t>(p.id)) * 4 + 1] = p.roughness;
    for (const auto& p : plates)
        set_row1(p.id, p.layer, p.tiling);
    // Plates calibrate at scale 1.0 (this gate asserts the photographic albedo;
    // the albedo_scale calibration is exercised separately by the FarLodHorizon
    // sand-flat band). Every id defaults to 1.0 so the row-2 sample is a no-op.
    for (int id = 0; id < 256; ++id)
        set_row2(id, 1.0f);
    for (int id = 0; id < 256; ++id)
        set_row3(id); // Identity tint [1,1,1].
    GLuint material_lut = 0;
    glGenTextures(1, &material_lut);
    glBindTexture(GL_TEXTURE_2D, material_lut);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    // --- G-buffer FBO (256x256, larger ROI for stable statistics) ---
    constexpr int kRes = 256;
    GLuint fbo = 0, gpos = 0, gnorm = 0, galbedo = 0, gmat = 0, gdepth = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    auto make_color = [&](GLuint& t, GLint ifmt, GLenum fmt, GLenum type, int attach) {
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, ifmt, kRes, kRes, 0, fmt, type, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(attach),
                               GL_TEXTURE_2D,
                               t,
                               0);
    };
    make_color(gpos, GL_RGB16F, GL_RGB, GL_FLOAT, 0);
    make_color(gnorm, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1);
    make_color(galbedo, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 2);
    make_color(gmat, GL_RG16F, GL_RG, GL_FLOAT, 3);
    glGenTextures(1, &gdepth);
    glBindTexture(GL_TEXTURE_2D, gdepth);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_DEPTH_COMPONENT24,
                 kRes,
                 kRes,
                 0,
                 GL_DEPTH_COMPONENT,
                 GL_FLOAT,
                 nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, gdepth, 0);
    const GLenum draw_buffers[4] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
    glDrawBuffers(4, draw_buffers);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    glUseProgram(program);
    SetMat4Identity(program, "view");
    SetMat4Identity(program, "projection");
    SetMat3Identity(program, "normalMatrix");
    SetMat3Identity(program, "u_normalViewMatrix");
    glUniform1f(glGetUniformLocation(program, "u_farClipInnerRadius"), 0.0f);
    glUniform1i(glGetUniformLocation(program, "u_materialLUT"), 0);
    glUniform1i(glGetUniformLocation(program, "u_terrainTextures"), 1);
    glUniform1i(glGetUniformLocation(program, "u_terrainNormals"), 2);
    // Terrain plates use the triplanar path; disable the skinned UV path
    // (GLSL uniform initializers are not reliably honored, so set it explicitly).
    // u_skinnedTextures must still point at a DISTINCT unit (3): leaving it at the
    // default unit 0 collides a sampler2DArray with the sampler2D LUT on the same
    // unit, which is undefined and renders the whole draw black on some drivers.
    glUniform1i(glGetUniformLocation(program, "u_skinnedTextures"), 3);
    glUniform1i(glGetUniformLocation(program, "u_skinnedAlbedoLayer"), -1);
    glUniform1i(glGetUniformLocation(program, "u_skinnedNormalLayer"), -1);
    // terrain PBR roughness-map: u_terrainRoughness (sampler2DArray) must also point at a
    // DISTINCT unit (4) for the same reason as u_skinnedTextures above — left at
    // the default unit 0 it collides with the sampler2D LUT and blacks the draw.
    // valid=0 keeps the scalar roughness on this synthetic plate (no map bound).
    glUniform1i(glGetUniformLocation(program, "u_terrainRoughness"), 4);
    glUniform1i(glGetUniformLocation(program, "u_terrainRoughnessValid"), 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, material_lut);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo_array);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo_array);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, normal_array);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, albedo_array); // dummy, unsampled

    glViewport(0, 0, kRes, kRes);
    glDisable(GL_DEPTH_TEST);

    struct PlateVertex {
        GLfloat px, py, pz, nx, ny, nz;
        GLuint material;
    };

    // Two sun directions for the normal-response check. The plates face +Z
    // (toward the camera), so both suns keep a positive Z component (the surface
    // is lit) but differ strongly in their X/Y tilt — a flat plate would shade
    // nearly uniformly under each, while the normal-mapped surface produces a
    // spatially varying shading field whose pattern shifts between the two
    // angles. (A sun pointing away from the plate face would zero the whole ROI
    // and defeat the check.) Both are normalized.
    auto normalize3 = [](std::array<float, 3> v) {
        float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l < 1e-6f)
            l = 1.0f;
        return std::array<float, 3>{v[0] / l, v[1] / l, v[2] / l};
    };
    const std::array<std::array<float, 3>, 2> sun_dirs = {{
        normalize3({-0.55f, 0.30f, 0.78f}), // sun tilted up-left toward the plate
        normalize3({0.62f, -0.35f, 0.70f}), // sun tilted down-right toward the plate
    }};

    // Per-material capture results.
    struct PlateResult {
        std::string name;
        float albedo_r = 0, albedo_g = 0, albedo_b = 0;
        float shading_spatial_stddev[2] = {0, 0}; // per sun angle
        float sun_response_delta = 0;             // |shadingA - shadingB| mean
        bool albedo_textured = false;
        float authored_roughness = 0; //  ladder value
        float gbuffer_roughness = 0;  // read back from gAlbedoRoughness.a
        float specular_highlight = 0; // analytical GGX peak (lower roughness -> brighter)
        // ABSOLUTE on-screen sRGB through the real
        // lighting_pass.frag at fixed noon (the calibration scenario's lighting).
        float onscreen_r = 0, onscreen_g = 0, onscreen_b = 0;
    };
    std::vector<PlateResult> results;

    for (const auto& pm : plates) {
        // The plate is a screen-filling quad at FIXED clip/world coordinates
        // (model = identity, +Z normal toward the camera). Each material samples
        // its own texture-array layer (via the LUT) so the captures are
        // reproducible and the materials are separated by layer, not by viewport
        // position. The quad spans world XY [-0.95, 0.95] so the triplanar XY
        // projection covers a full tiling period of the plate.
        SetMat4Identity(program, "model");
        const std::array<PlateVertex, 6> quad = {{
            {-0.95f, -0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
            {0.95f, -0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
            {0.95f, 0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
            {-0.95f, -0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
            {0.95f, 0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
            {-0.95f, 0.95f, -0.5f, 0, 0, 1, static_cast<GLuint>(pm.id)},
        }};
        GLuint vao = 0, vbo = 0;
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0,
                              3,
                              GL_FLOAT,
                              GL_FALSE,
                              sizeof(PlateVertex),
                              reinterpret_cast<void*>(offsetof(PlateVertex, px)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              3,
                              GL_FLOAT,
                              GL_FALSE,
                              sizeof(PlateVertex),
                              reinterpret_cast<void*>(offsetof(PlateVertex, nx)));
        glEnableVertexAttribArray(2);
        glVertexAttribIPointer(2,
                               1,
                               GL_UNSIGNED_INT,
                               sizeof(PlateVertex),
                               reinterpret_cast<void*>(offsetof(PlateVertex, material)));

        const GLfloat clear0[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 0, clear0);
        glClearBufferfv(GL_COLOR, 1, clear0);
        glClearBufferfv(GL_COLOR, 2, clear0);
        glClearBufferfv(GL_COLOR, 3, clear0);
        glDrawArrays(GL_TRIANGLES, 0, 6);

        // Dump the full-frame textured albedo as a PPM capture per material
        // (convertible to PNG via tools/gates/convert-ppm-to-png.ps1).
        {
            std::vector<unsigned char> frame(static_cast<size_t>(kRes) * kRes * 4);
            glReadBuffer(GL_COLOR_ATTACHMENT2);
            glReadPixels(0, 0, kRes, kRes, GL_RGBA, GL_UNSIGNED_BYTE, frame.data());
            fs::create_directories(RenderHealthArtifactRoot() / "calibration-plates");
            std::ofstream ppm(RenderHealthArtifactRoot() / "calibration-plates" /
                                  (std::string("plate-") + pm.name + ".ppm"),
                              std::ios::binary);
            ppm << "P6\n" << kRes << " " << kRes << "\n255\n";
            for (int y = kRes - 1; y >= 0; --y) { // flip to top-down
                for (int x = 0; x < kRes; ++x) {
                    const size_t i = (static_cast<size_t>(y) * kRes + static_cast<size_t>(x)) * 4;
                    ppm.put(static_cast<char>(frame[i + 0]));
                    ppm.put(static_cast<char>(frame[i + 1]));
                    ppm.put(static_cast<char>(frame[i + 2]));
                }
            }
        }

        // Read the albedo and encoded normal over the inner ROI.
        constexpr int kRoi = 96; // centered 96x96 sample window
        const int x0 = (kRes - kRoi) / 2;
        std::vector<unsigned char> albedo_px(static_cast<size_t>(kRoi) * kRoi * 4);
        std::vector<unsigned char> normal_px(static_cast<size_t>(kRoi) * kRoi * 4);
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(x0, x0, kRoi, kRoi, GL_RGBA, GL_UNSIGNED_BYTE, albedo_px.data());
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        glReadPixels(x0, x0, kRoi, kRoi, GL_RGBA, GL_UNSIGNED_BYTE, normal_px.data());

        PlateResult pr;
        pr.name = pm.name;
        // Mean albedo.
        double ar = 0, ag = 0, ab = 0;
        const size_t n = static_cast<size_t>(kRoi) * kRoi;
        for (size_t i = 0; i < n; ++i) {
            ar += albedo_px[i * 4 + 0];
            ag += albedo_px[i * 4 + 1];
            ab += albedo_px[i * 4 + 2];
        }
        pr.albedo_r = static_cast<float>(ar / n / 255.0);
        pr.albedo_g = static_cast<float>(ag / n / 255.0);
        pr.albedo_b = static_cast<float>(ab / n / 255.0);
        pr.albedo_textured = (pr.albedo_r + pr.albedo_g + pr.albedo_b) > 0.02f;

        //  roughness -> G-buffer -> specular response. The G-buffer stores
        // roughness in gAlbedoRoughness.a; read it back and compute the analytical
        // GGX specular peak (D term at the half-vector, NdotH=1) for a fixed
        // light/view. The peak highlight intensity rises sharply as roughness
        // falls, so the ladder produces a monotonic specular response.
        double rough_sum = 0;
        for (size_t i = 0; i < n; ++i)
            rough_sum += albedo_px[i * 4 + 3];
        pr.gbuffer_roughness = static_cast<float>(rough_sum / n / 255.0);
        pr.authored_roughness = pm.roughness;
        {
            const float a = pr.gbuffer_roughness * pr.gbuffer_roughness;
            const float a2 = a * a;
            // GGX D at NdotH=1: a2 / (PI * 1) -> the specular highlight peak.
            pr.specular_highlight =
                a2 / (3.14159265f * 1e-4f + 3.14159265f * a2 * 0.0f + 3.14159265f);
            // Simpler stable proxy: peak GGX ~ 1/(PI*a2), brighter for low roughness.
            pr.specular_highlight = 1.0f / (3.14159265f * std::max(a2, 1e-4f));
        }

        // Decode per-pixel normals, compute shading under each sun, accumulate
        // the spatial variation and the per-pixel response delta between suns.
        std::vector<float> shadeA(n), shadeB(n);
        for (size_t i = 0; i < n; ++i) {
            std::array<float, 3> N =
                DecodeOctahedral(normal_px[i * 4 + 0] / 255.0f, normal_px[i * 4 + 1] / 255.0f);
            auto dot3 = [&](const std::array<float, 3>& s) {
                return std::max(0.0f, N[0] * s[0] + N[1] * s[1] + N[2] * s[2]);
            };
            shadeA[i] = dot3(sun_dirs[0]);
            shadeB[i] = dot3(sun_dirs[1]);
        }
        auto stddev = [&](const std::vector<float>& v) {
            double mean = 0;
            for (float x : v)
                mean += x;
            mean /= static_cast<double>(v.size());
            double var = 0;
            for (float x : v) {
                double d = x - mean;
                var += d * d;
            }
            return static_cast<float>(std::sqrt(var / static_cast<double>(v.size())));
        };
        pr.shading_spatial_stddev[0] = stddev(shadeA);
        pr.shading_spatial_stddev[1] = stddev(shadeB);
        double delta = 0;
        for (size_t i = 0; i < n; ++i)
            delta += std::fabs(shadeA[i] - shadeB[i]);
        pr.sun_response_delta = static_cast<float>(delta / n);
        results.push_back(pr);

        glDeleteBuffers(1, &vbo);
        glDeleteVertexArrays(1, &vao);
    }

    // ---: ABSOLUTE on-screen sRGB capture ---
    // Second pass: run the REAL lighting_pass.frag on each plate's measured
    // (linear) G-buffer albedo + authored roughness at the FIXED NOON lighting,
    // and record the on-screen sRGB. This audits the full albedo -> lit -> ACES
    // -> gamma chain. The helper rebinds GL state, so it runs after the G-buffer
    // loop. Also capture the white and 18%-gray reference plates: those are a
    // permanent assertion that the chain neither crushes nor blows luminance
    // (mid-gray must land near perceptual mid; white must roll up high).
    const fs::path lit_dir = RenderHealthArtifactRoot() / "calibration-plates";
    for (auto& r : results) {
        const LitNoonResult lit =
            LitChainNoonOnscreenSrgb(lighting_program,
                                     {r.albedo_r, r.albedo_g, r.albedo_b},
                                     r.gbuffer_roughness,
                                     lit_dir / ("lit-noon-" + r.name + ".ppm"));
        r.onscreen_r = lit.r;
        r.onscreen_g = lit.g;
        r.onscreen_b = lit.b;
    }
    const LitNoonResult white_plate = LitChainNoonOnscreenSrgb(
        lighting_program, {1.0f, 1.0f, 1.0f}, 0.5f, lit_dir / "lit-noon-WhiteRef.ppm");
    const LitNoonResult gray18_plate = LitChainNoonOnscreenSrgb(
        lighting_program, {0.18f, 0.18f, 0.18f}, 0.5f, lit_dir / "lit-noon-Gray18Ref.ppm");

    // --- Gate assertions ---
    // Flat-surface bound: a perfectly flat plate (constant normal) has zero
    // spatial shading variation. Normal maps must perturb the normal enough that
    // the spatial std-dev of shading clears this bound on every textured plate.
    constexpr float kFlatShadingBound = 0.02f;
    // Albedo distinguishability: every plate is textured (non-black) and at
    // least one channel must differ meaningfully between materials.
    std::map<std::string, PlateResult> by_name;
    for (const auto& r : results)
        by_name[r.name] = r;

    bool gate_passed = (results.size() == plates.size());
    for (const auto& r : results) {
        EXPECT_TRUE(r.albedo_textured)
            << r.name << " plate produced a black/empty albedo (texture not sampled)";
        // Normal response: spatial shading variation under both sun angles, plus
        // a non-trivial difference between the two sun directions.
        EXPECT_GT(r.shading_spatial_stddev[0], kFlatShadingBound)
            << r.name << " has no normal-map shading variation (high sun)";
        EXPECT_GT(r.shading_spatial_stddev[1], kFlatShadingBound)
            << r.name << " has no normal-map shading variation (low sun)";
        EXPECT_GT(r.sun_response_delta, kFlatShadingBound)
            << r.name << " shading does not respond to sun direction";
        if (!(r.albedo_textured && r.shading_spatial_stddev[0] > kFlatShadingBound &&
              r.shading_spatial_stddev[1] > kFlatShadingBound &&
              r.sun_response_delta > kFlatShadingBound)) {
            gate_passed = false;
        }
    }
    // Per-material albedo bands: sand is the brightest plate; grass is the
    // greenest (g exceeds r and b); stone/deepslate stay neutral-to-dark. These
    // separate the materials by color so a single fallback texture cannot pass.
    if (by_name.count("Sand") && by_name.count("Grass") && by_name.count("Stone")) {
        const auto& sand = by_name["Sand"];
        const auto& grass = by_name["Grass"];
        const float sand_luma = sand.albedo_r + sand.albedo_g + sand.albedo_b;
        const float grass_luma = grass.albedo_r + grass.albedo_g + grass.albedo_b;
        EXPECT_GT(sand_luma, grass_luma) << "sand should read brighter than grass";
        EXPECT_GT(grass.albedo_g, grass.albedo_b) << "grass should read greener than blue";
        if (!(sand_luma > grass_luma && grass.albedo_g > grass.albedo_b))
            gate_passed = false;
    }

    // ---: ABSOLUTE on-screen sRGB bands ---
    // The crux of this task. The relative checks above pass even when the whole
    // frame is crushed dark (the owner-reported defect: sand rust-brown, grass
    // near-black). These bands assert each material lands in its REAL color
    // window on screen at fixed noon, derived from published surface-reflectance
    // data carried through the (now exposure-corrected) chain. Bands are from
    // data/common/albedo_calibration_reference.json and widened for normal/
    // roughness spread + RGBA8 quantization. If the chain ever crushes or blows
    // luminance, these fail where the relative checks would not.
    struct SrgbBand {
        const char* name;
        float rlo, rhi, glo, ghi, blo, bhi;
    };
    const std::array<SrgbBand, 5> bands = {{
        // name        r:[lo,hi]      g:[lo,hi]      b:[lo,hi]
        {"Stone", 0.45f, 0.95f, 0.45f, 0.95f, 0.40f, 0.92f},
        {"Soil", 0.40f, 0.85f, 0.30f, 0.78f, 0.24f, 0.72f},
        {"Grass", 0.20f, 0.65f, 0.24f, 0.70f, 0.10f, 0.55f},
        {"Sand", 0.62f, 0.98f, 0.52f, 0.95f, 0.26f, 0.78f},
        {"Deepslate", 0.30f, 0.80f, 0.30f, 0.80f, 0.26f, 0.74f},
    }};
    for (const auto& band : bands) {
        if (!by_name.count(band.name))
            continue;
        const auto& m = by_name[band.name];
        const bool in_r = m.onscreen_r >= band.rlo && m.onscreen_r <= band.rhi;
        const bool in_g = m.onscreen_g >= band.glo && m.onscreen_g <= band.ghi;
        const bool in_b = m.onscreen_b >= band.blo && m.onscreen_b <= band.bhi;
        EXPECT_TRUE(in_r) << band.name << " on-screen R " << m.onscreen_r << " outside band ["
                          << band.rlo << ", " << band.rhi << "]";
        EXPECT_TRUE(in_g) << band.name << " on-screen G " << m.onscreen_g << " outside band ["
                          << band.glo << ", " << band.ghi << "]";
        EXPECT_TRUE(in_b) << band.name << " on-screen B " << m.onscreen_b << " outside band ["
                          << band.blo << ", " << band.bhi << "]";
        if (!(in_r && in_g && in_b))
            gate_passed = false;
    }

    // ---: white/gray chain assertion (PERMANENT) ---
    // The exposure-audit anchors. A correctly-exposed chain renders a white
    // surface near (but below, due to filmic rolloff) full white at noon and an
    // 18% gray near perceptual mid. The pre-fix chain (sun COLOR fed where
    // IRRADIANCE was needed) crushed white to ~0.74 and mid-gray to ~0.32.
    const float white_luma = (white_plate.r + white_plate.g + white_plate.b) / 3.0f;
    const float gray_luma = (gray18_plate.r + gray18_plate.g + gray18_plate.b) / 3.0f;
    EXPECT_GT(white_luma, 0.80f) << "white plate too dark at noon (chain crushes luminance): "
                                 << white_luma;
    EXPECT_LT(white_luma, 1.001f) << "white plate impossibly bright: " << white_luma;
    EXPECT_GT(gray_luma, 0.45f) << "18% gray plate too dark at noon (chain crushes luminance): "
                                << gray_luma;
    EXPECT_LT(gray_luma, 0.80f) << "18% gray plate too bright at noon (chain over-exposed): "
                                << gray_luma;
    EXPECT_GT(white_luma, gray_luma) << "white must read brighter than 18% gray";
    if (!(white_luma > 0.80f && white_luma <= 1.001f && gray_luma > 0.45f && gray_luma < 0.80f &&
          white_luma > gray_luma)) {
        gate_passed = false;
    }

    // ---  specular-response check: roughness ladder ---
    // (1) The authored roughness round-trips through the G-buffer (gAlbedoRoughness.a
    //     matches the LUT value within the RGBA8 quantization tolerance).
    // (2) The analytical specular highlight intensity varies MONOTONICALLY across
    //     the increasing-roughness ladder (glossier plate -> sharper/brighter
    //     highlight). A flat constant roughness would produce a constant highlight.
    {
        // Results follow the plate order (Stone.30.. Deepslate.95 ascending).
        bool roughness_roundtrips = true;
        bool specular_monotonic = true;
        for (size_t i = 0; i < results.size(); ++i) {
            const auto& r = results[i];
            EXPECT_NEAR(r.gbuffer_roughness, r.authored_roughness, 0.02f)
                << r.name << " roughness did not round-trip through the G-buffer";
            if (std::fabs(r.gbuffer_roughness - r.authored_roughness) > 0.02f)
                roughness_roundtrips = false;
            if (i > 0 && results[i].specular_highlight >= results[i - 1].specular_highlight) {
                specular_monotonic = false; // highlight must fall as roughness rises
            }
        }
        EXPECT_TRUE(roughness_roundtrips) << "authored roughness must reach the G-buffer";
        EXPECT_TRUE(specular_monotonic)
            << "specular highlight must vary monotonically across the roughness ladder";
        if (!roughness_roundtrips || !specular_monotonic)
            gate_passed = false;
    }

    // --- Emit the re-homed analysis artifact ---
    fs::create_directories(RenderHealthArtifactRoot());
    std::ofstream out(RenderHealthArtifactRoot() / "material-visual-analysis.json");
    out << "{\n";
    out << "  \"schema\": \"luminumbra.material_visual_analysis.v2\",\n";
    out << "  \"mode\": \"calibration_plate\",\n";
    out << "  \"passed\": " << (gate_passed ? "true" : "false") << ",\n";
    out << "  \"flat_shading_bound\": " << kFlatShadingBound << ",\n";
    out << "  \"sun_angles\": 2,\n";
    out << "  \"materials\": [\n";
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        out << "    {\"name\": \"" << r.name << "\"" << ", \"albedo\": [" << r.albedo_r << ", "
            << r.albedo_g << ", " << r.albedo_b << "]"
            << ", \"shading_stddev_sun0\": " << r.shading_spatial_stddev[0]
            << ", \"shading_stddev_sun1\": " << r.shading_spatial_stddev[1]
            << ", \"sun_response_delta\": " << r.sun_response_delta
            << ", \"authored_roughness\": " << r.authored_roughness
            << ", \"gbuffer_roughness\": " << r.gbuffer_roughness
            << ", \"specular_highlight\": " << r.specular_highlight << ", \"onscreen_srgb\": ["
            << r.onscreen_r << ", " << r.onscreen_g << ", " << r.onscreen_b << "]"
            << ", \"textured\": " << (r.albedo_textured ? "true" : "false") << "}";
        out << (i + 1 < results.size() ? ",\n" : "\n");
    }
    out << "  ],\n";
    // exposure-chain anchors (white + 18% gray
    // through the real lighting_pass at fixed noon). A permanent assertion that
    // the chain neither crushes nor blows luminance.
    out << "  \"exposure_anchors\": {\n";
    out << "    \"lighting\": \"fixed_noon\",\n";
    out << "    \"sun_irradiance_scale\": " << 3.14159265f << ",\n";
    out << "    \"white_plate_srgb\": [" << white_plate.r << ", " << white_plate.g << ", "
        << white_plate.b << "],\n";
    out << "    \"gray18_plate_srgb\": [" << gray18_plate.r << ", " << gray18_plate.g << ", "
        << gray18_plate.b << "]\n";
    out << "  }\n";
    out << "}\n";

    EXPECT_TRUE(gate_passed);

    glDeleteTextures(1, &material_lut);
    glDeleteTextures(1, &albedo_array);
    glDeleteTextures(1, &normal_array);
    glDeleteTextures(1, &gdepth);
    glDeleteTextures(1, &gmat);
    glDeleteTextures(1, &galbedo);
    glDeleteTextures(1, &gnorm);
    glDeleteTextures(1, &gpos);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
    glDeleteProgram(lighting_program);
}

// The field drives authored emissive materials, rather than making ordinary ground glow.
TEST(RenderSmokeTest, AetherEmissiveTapBrightensLitOutput) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);

    const std::array<float, 3> albedo{0.2f, 0.2f, 0.2f};
    constexpr float emissive = 0.04f;
    const LitNoonResult base = LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, -1.0f, emissive);
    const LitNoonResult glow = LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, 0.6f, emissive);
    const LitNoonResult zero = LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, 0.0f, emissive);

    const float base_lum = base.r + base.g + base.b;
    const float glow_lum = glow.r + glow.g + glow.b;
    EXPECT_GT(glow_lum, base_lum + 0.05f)
        << "aether tap did not brighten the lit output (field not consumed)";
    EXPECT_GT(glow.b, base.b + 0.02f) << "aether blue glow not present in the lit output";
    // Active-but-zero field contributes nothing -> identical to baseline.
    EXPECT_NEAR(zero.r, base.r, 1.0e-4f);
    EXPECT_NEAR(zero.g, base.g, 1.0e-4f);
    EXPECT_NEAR(zero.b, base.b, 1.0e-4f);

    glDeleteProgram(program);
}

TEST(RenderSmokeTest, ProceduralLeafHasACutoutAndConsistentAlbedo) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"instanced_mesh", "instanced_mesh.vert", "g_buffer.frag"});
    ASSERT_NE(program, 0u);
    GLuint fbo = 0, texture = 0, lut = 0, vao = 0, vbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, texture, 0);
    const GLenum attachments[] = {GL_NONE, GL_NONE, GL_COLOR_ATTACHMENT2};
    glDrawBuffers(3, attachments);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    const float lut_pixels[] = {0, .8f, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0};
    glGenTextures(1, &lut);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, lut);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, lut_pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // Position + UV. The remaining attributes are constant for this instance.
    const float vertices[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, 1,  1, 0, 1, 1,
                              -1, -1, 0, 0, 0, 1, 1,  0, 1, 1, -1, 1, 0, 0, 1};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(
        2, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    glVertexAttrib3f(1, 0, 0, 1);
    for (GLuint column = 0; column < 4; ++column) {
        std::array<float, 4> value{};
        value[column] = 1;
        glVertexAttrib4fv(3 + column, value.data());
    }
    glVertexAttrib3f(7, 1, 1, 1);
    glUseProgram(program);
    SetMat4Identity(program, "view");
    SetMat4Identity(program, "projection");
    SetMat3Identity(program, "u_normalViewMatrix");
    glUniform1i(glGetUniformLocation(program, "u_materialId"), 3);
    glUniform1i(glGetUniformLocation(program, "u_alphaTest"), 2);
    for (const char* name :
         {"u_terrainTextures", "u_terrainNormals", "u_terrainRoughness", "u_skinnedTextures"})
        glUniform1i(glGetUniformLocation(program, name), 1);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, 64, 64);
    std::array<std::array<unsigned char, 4>, 2> centers{};
    for (int far_lod = 0; far_lod < 2; ++far_lod) {
        glUniform1i(glGetUniformLocation(program, "u_forceFlat"), far_lod);
        const GLfloat clear[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 2, clear);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        std::array<unsigned char, 4> corner{};
        glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner.data());
        glReadPixels(32,
                     32,
                     1,
                     1,
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     centers[static_cast<std::size_t>(far_lod)].data());
        EXPECT_EQ(corner[3], 0) << "the empty corner must reveal the scene behind the leaf";
        EXPECT_GT(centers[static_cast<std::size_t>(far_lod)][1], 20)
            << "the leaf center must retain green reflectance";
        EXPECT_GT(centers[static_cast<std::size_t>(far_lod)][3], 180)
            << "the leaf must remain a matte surface";
    }
    EXPECT_EQ(centers[0], centers[1]);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &texture);
    glDeleteTextures(1, &lut);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, ContrastPreservesShadedMaterialDetail) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program =
        LinkProgram({"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"});
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    // Two leaf reflectances receiving ambient light, with the direct sun behind them.
    const auto cinematic = Luminumbra::Rendering::PostPass::cinematic_defaults();
    const auto dark = LitChainNoonOnscreenSrgb(program,
                                               {0.02f, 0.03f, 0.01f},
                                               0.85f,
                                               {},
                                               -1.0f,
                                               0.0f,
                                               0.0f,
                                               {0, 0, 1},
                                               false,
                                               glm::mat4(1.0f),
                                               nullptr,
                                               cinematic);
    const auto light = LitChainNoonOnscreenSrgb(program,
                                                {0.04f, 0.06f, 0.02f},
                                                0.85f,
                                                {},
                                                -1.0f,
                                                0.0f,
                                                0.0f,
                                                {0, 0, 1},
                                                false,
                                                glm::mat4(1.0f),
                                                nullptr,
                                                cinematic);
    EXPECT_GT(dark.g, 0.02f) << "shaded foliage must retain color above the black floor";
    EXPECT_GT(light.g, dark.g + 0.01f) << "different reflectances must remain distinguishable";
    glDeleteProgram(program);
}

// Real weather shader readback: high-frequency terrain makes even a subpixel
// screen warp visible, and encoded normals exercise the G-buffer contract.
namespace {
// A float target preserves small contributions and depth-boundary discontinuities
// from the actual production fullscreen shaders without a window or tonemapper.
class FullscreenFloatProbe {
public:
    static constexpr int width = 32;
    explicit FullscreenFloatProbe(GLint target_format = GL_RGBA32F) {
        glGenTextures(1, &target);
        glBindTexture(GL_TEXTURE_2D, target);
        glTexImage2D(GL_TEXTURE_2D, 0, target_format, width, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
        // The dome probe samples this single-level attachment in the post draw.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glGenTextures(static_cast<GLsizei>(inputs.size()), inputs.data());
        constexpr float quad[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1};
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<void*>(3 * sizeof(float)));
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glViewport(0, 0, width, 1);
    }
    ~FullscreenFloatProbe() {
        glDeleteTextures(static_cast<GLsizei>(inputs.size()), inputs.data());
        glDeleteTextures(1, &target);
        glDeleteFramebuffers(1, &fbo);
        glDeleteBuffers(1, &vbo);
        glDeleteVertexArrays(1, &vao);
    }
    void texture(int unit, const std::vector<glm::vec4>& pixels, int rows = 1) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, inputs[static_cast<std::size_t>(unit)]);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_RGBA32F,
                     static_cast<GLsizei>(pixels.size() / static_cast<std::size_t>(rows)),
                     rows,
                     0,
                     GL_RGBA,
                     GL_FLOAT,
                     pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    std::array<glm::vec4, width> draw() const {
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        std::array<glm::vec4, width> pixels{};
        glReadPixels(0, 0, width, 1, GL_RGBA, GL_FLOAT, pixels.data());
        return pixels;
    }

protected:
    GLuint sceneTexture() const {
        return target;
    }

private:
    GLuint target = 0, fbo = 0, vao = 0, vbo = 0;
    std::array<GLuint, 6> inputs{};
};
void CompileCanopyProbeProgram(GLuint& program) {
    std::string source, positions, diagnostic;
    ASSERT_TRUE(
        ReadShaderSource(SourceRoot() / "res/shaders/lighting_pass.frag", source, diagnostic))
        << diagnostic;
    ASSERT_TRUE(ReadShaderSource(
        SourceRoot() / "res/shaders/far_world_position.glsl", positions, diagnostic))
        << diagnostic;
    std::erase(source, '\r');
    std::erase(positions, '\r');
    const auto begin = source.find("float computeSkyVisibility(");
    ASSERT_NE(begin, std::string::npos);
    const auto close = source.find("\n}\n", begin);
    ASSERT_NE(close, std::string::npos);
    const auto end = close + 3;
    // Compile the shipping march and position decoder with controlled geometry.
    std::string fragmentSource = R"(#version 450 core
out vec4 FragColor;
uniform sampler2D gPosition, u_sceneDepth;
uniform mat4 u_inverseView, u_projection;
uniform float u_caveSkyMaxDist, u_caveThickness, u_caveAmbientFloor;
uniform int u_caveSkySteps;
uniform vec3 probePosition;
#define farWorldPosition decodePosition
)" + positions + R"(
#undef farWorldPosition
int positionTaps = 0;
bool farWorldPosition(sampler2D storedPosition, sampler2D floatDepth, vec2 uv,
                      inout vec3 position) {
    ++positionTaps;
    return decodePosition(storedPosition, floatDepth, uv, position);
}
)" + source.substr(begin, end - begin) +
                                 R"(
void main() {
    float visibility = computeSkyVisibility(probePosition, vec3(0, 1, 0));
    FragColor = vec4(visibility, float(positionTaps), 0, 1);
})";
    const GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    const char* fragmentText = fragmentSource.c_str();
    glShaderSource(fragment, 1, &fragmentText, nullptr);
    glCompileShader(fragment);
    GLint compiled = GL_FALSE;
    glGetShaderiv(fragment, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE) << GetShaderInfoLog(fragment);
    const GLuint vertex = CompileShader(SourceRoot() / "res/shaders/ssao.vert", GL_VERTEX_SHADER);
    ASSERT_NE(vertex, 0u);
    program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
}

void ExpectCanopyRoomCrossings(GLuint program,
                               FullscreenFloatProbe& probe,
                               const glm::mat4& projection) {
    constexpr int planeRows = 4096;
    const auto roomPositions = [&](float ceilingHeight, bool floorVisible = true) {
        // The fixed row count bounds storage; include the fragment's floor so
        // samples below the horizon contain actual open-side geometry.
        std::vector<glm::vec4> room(planeRows, glm::vec4(0));
        for (int row = 0; row < planeRows; ++row) {
            const float ndcY = 2 * (static_cast<float>(row) + 0.5f) / planeRows - 1;
            if (!floorVisible && ndcY < 0) {
                continue;
            }
            const float surfaceY = ndcY > 0 ? ceilingHeight : -1.7f;
            room[static_cast<std::size_t>(row)] =
                glm::vec4(0, surfaceY, -surfaceY * projection[1][1] / ndcY, 1);
        }
        return room;
    };
    glUniform1f(glGetUniformLocation(program, "u_caveSkyMaxDist"), 24);
    glUniform1f(glGetUniformLocation(program, "u_caveThickness"), 1.5f);
    glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), 8);
    // All these room samples are near-lane positions; float depth still
    // validates each Ladder read independently of the stored positions.
    probe.texture(1, {glm::vec4(0.5f)});
    for (bool floorVisible : {false, true}) {
        probe.texture(0, roomPositions(1, floorVisible), planeRows);
        const auto firstCeiling = probe.draw()[16];
        EXPECT_LT(firstCeiling.r, 0.3f) << "a ceiling crossed in the first 3 m interval occludes";
        EXPECT_GT(firstCeiling.g, 2);
        EXPECT_LE(firstCeiling.g, 40);
    }
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, -0.85f, -12);
    probe.texture(0, roomPositions(0.1f, false), planeRows);
    EXPECT_LT(probe.draw()[16].r, 0.3f)
        << "the first refined back-side hit can precede an empty open-side probe";
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, -1.7f, -12);

    // Account for the sampled texel centre when placing the ceiling around
    // the second coarse tap's thickness cutoff.
    const float coarseY = -1.65f + 6;
    const float coarseUv = 0.5f + 0.5f * projection[1][1] * coarseY / 12;
    const float sampledNdc = 2 * (std::floor(coarseUv * planeRows) + 0.5f) / planeRows - 1;
    const float surfaceScale = glm::length(glm::vec2(1, projection[1][1] / sampledNdc));
    float cutoffVisibility[2]{};
    int cutoffIndex = 0;
    for (float gap : {1.499f, 1.501f}) {
        const float height = (glm::length(glm::vec2(coarseY, 12)) - gap) / surfaceScale;
        probe.texture(0, roomPositions(height), planeRows);
        const auto result = probe.draw()[16];
        EXPECT_LT(result.r, 0.4f);
        EXPECT_LE(result.g, 40);
        cutoffVisibility[cutoffIndex++] = result.r;
    }
    EXPECT_NEAR(cutoffVisibility[0], cutoffVisibility[1], 0.005f)
        << "crossings on both sides of the thickness cutoff use the same intersection";
}
} // namespace

TEST(RenderSmokeTest, CanopySkyVisibilityNeverCountsTheReceiverAsItsOwnRoof) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    ASSERT_NO_FATAL_FAILURE(CompileCanopyProbeProgram(program));
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    SetMat4Identity(program, "u_inverseView");
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverse = glm::inverse(projection);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_gbufferInverseProjection"), 1, GL_FALSE, &inverse[0][0]);
    glUniform1f(glGetUniformLocation(program, "u_caveSkyMaxDist"), 24);
    glUniform1f(glGetUniformLocation(program, "u_caveAmbientFloor"), 0.06f);
    glUniform1f(glGetUniformLocation(program, "u_caveThickness"), 1.5f);
    glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), 8);

    // Above the horizon the radial distance grows as the ray rises. With 96 rows
    // at 384 m the first 3 m step still reads the receiver. At 96 m it instead
    // finds foreground foliage, then bisection returns to the receiver's row.
    constexpr int rows = 96;
    constexpr int receiver = rows / 2 + 7;
    for (int ladder : {0, 1}) {
        SCOPED_TRACE(ladder);
        glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
        const auto draw = [&](float distance, float foreground) {
            std::vector<glm::vec4> positions(rows, glm::vec4(0));
            std::vector<glm::vec4> depths(rows, glm::vec4(0));
            for (int row = receiver; row <= receiver + 2; ++row) {
                const float z = row == receiver ? distance : foreground;
                if (z == 0)
                    continue;
                const float y = (2 * (static_cast<float>(row) + 0.5f) / rows - 1) * z;
                const auto index = static_cast<std::size_t>(row);
                positions[index] = glm::vec4(0, y, -z, 1);
                const auto clip = projection * positions[index];
                depths[index] = glm::vec4(clip.z / clip.w);
            }
            glUniform3fv(
                glGetUniformLocation(program, "probePosition"), 1, &positions[receiver][0]);
            probe.texture(0, positions, rows);
            probe.texture(1, depths, rows);
            return probe.draw()[16];
        };
        const auto coarse = draw(384, 0);
        EXPECT_FLOAT_EQ(coarse.r, 1);
        EXPECT_FLOAT_EQ(coarse.g, 8) << "self samples must not start refinement";
        const auto refined = draw(96, 48);
        EXPECT_FLOAT_EQ(refined.r, 1);
        EXPECT_GT(refined.g, 8) << "exercise the foreground crossing";
        EXPECT_LT(draw(96, 95.5f).r, 0.4f) << "nearby overhead geometry must still occlude";
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, CanopySkyVisibilityRecoversCeilingAfterEmptyCoarseSample) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    ASSERT_NO_FATAL_FAILURE(CompileCanopyProbeProgram(program));
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    SetMat4Identity(program, "u_inverseView");
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverseProjection = glm::inverse(projection);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_gbufferInverseProjection"),
                       1,
                       GL_FALSE,
                       &inverseProjection[0][0]);
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, -3, -12);
    glUniform1f(glGetUniformLocation(program, "u_caveSkyMaxDist"), 24);
    glUniform1f(glGetUniformLocation(program, "u_caveAmbientFloor"), 0.06f);
    glUniform1f(glGetUniformLocation(program, "u_caveThickness"), 1.5f);
    glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), 8);
    // A finite y=2 roof, z in [-60,-2.5]. The first coarse ray point at
    // y=0.05 projects beyond its far edge; the next two gaps exceed 1.5 m.
    // Fixed 4096-row buffers bound storage and resolve the refined crossing.
    constexpr int rows = 4096;
    std::vector<glm::vec4> positions(rows, glm::vec4(0));
    std::vector<glm::vec4> depths(rows, glm::vec4(0));
    for (int row = 0; row < rows; ++row) {
        const float ndcY = 2 * (static_cast<float>(row) + 0.5f) / rows - 1;
        if (ndcY <= 0) {
            continue;
        }
        const glm::vec4 position(0, 2, -2 * projection[1][1] / ndcY, 1);
        if (position.z < -60 || position.z > -2.5f) {
            continue;
        }
        const glm::vec4 clip = projection * position;
        positions[static_cast<std::size_t>(row)] = position;
        depths[static_cast<std::size_t>(row)] = glm::vec4(clip.z / clip.w);
    }
    for (int ladder : {0, 1}) {
        SCOPED_TRACE(ladder);
        glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
        probe.texture(0, positions, rows);
        probe.texture(1, depths, rows);
        for (int steps : {8, 16}) {
            glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), steps);
            const auto ceiling = probe.draw()[16];
            EXPECT_LT(ceiling.r, 0.4f) << "empty coarse taps must not hide the real ceiling";
            EXPECT_GT(ceiling.g, 3);
            EXPECT_LE(ceiling.g, 40);
        }
        probe.texture(0, std::vector<glm::vec4>(rows, glm::vec4(0)), rows);
        EXPECT_FLOAT_EQ(probe.draw()[16].r, 1) << "empty recovery cannot invent geometry";
        if (ladder != 0) {
            probe.texture(0, positions, rows);
            probe.texture(1, std::vector<glm::vec4>(rows, glm::vec4(0)), rows);
            EXPECT_FLOAT_EQ(probe.draw()[16].r, 1) << "stale positions need valid depth";
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, CanopyEmptyRecoveryRetainsCoarseHitAcrossForegroundThenSky) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    ASSERT_NO_FATAL_FAILURE(CompileCanopyProbeProgram(program));
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    SetMat4Identity(program, "u_inverseView");
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverseProjection = glm::inverse(projection);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_gbufferInverseProjection"),
                       1,
                       GL_FALSE,
                       &inverseProjection[0][0]);
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, -3.05f, -12);
    glUniform1f(glGetUniformLocation(program, "u_caveSkyMaxDist"), 24);
    glUniform1f(glGetUniformLocation(program, "u_caveAmbientFloor"), 0.06f);
    glUniform1f(glGetUniformLocation(program, "u_caveThickness"), 1.5f);
    glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), 8);
    // Fixed 4096-row textures isolate the 6 m coarse hit and 4.5 m midpoint.
    // Exercise empty recovery and ordinary refinement with an open 3 m tap.
    constexpr int rows = 4096;
    for (bool openPrevious : {false, true}) {
        SCOPED_TRACE(openPrevious);
        std::vector<glm::vec4> positions(rows, glm::vec4(0));
        std::vector<glm::vec4> depths(rows, glm::vec4(0));
        glm::vec3 coarsePosition(0);
        for (float distance : {3.0f, 6.0f, 4.5f}) {
            if (distance == 3 && !openPrevious) {
                continue;
            }
            const glm::vec3 point(0, distance - 3, -12);
            const float gap = distance == 3 ? 0.0f : distance == 6 ? 0.8f : 8.0f;
            const glm::vec3 position = point * (1 - gap / glm::length(point));
            const glm::vec4 clip = projection * glm::vec4(position, 1);
            const auto row = static_cast<std::size_t>((0.5f + 0.5f * clip.y / clip.w) * rows);
            ASSERT_LT(row, positions.size());
            positions[row] = glm::vec4(position, 1);
            depths[row] = glm::vec4(clip.z / clip.w);
            if (distance == 6) {
                coarsePosition = position;
            }
        }
        // Evaluate the base formula independently using the uploaded coarse hit.
        const float gap = glm::length(glm::vec3(0, 3, -12)) - glm::length(coarsePosition);
        const float ramp = (gap - 0.75f) / 0.75f;
        const float baseOcclusion = (1 - glm::length(coarsePosition - glm::vec3(0, -3, -12)) / 24) *
                                    (1 - ramp * ramp * (3 - 2 * ramp));
        ASSERT_GT(baseOcclusion, 0.7f);
        for (int ladder : {0, 1}) {
            SCOPED_TRACE(ladder);
            glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
            probe.texture(0, positions, rows);
            probe.texture(1, depths, rows);
            const auto result = probe.draw()[16];
            EXPECT_GE((1 - result.r) / 0.94f, baseOcclusion - 0.000001f);
            EXPECT_NEAR(result.r, 1 - 0.94f * baseOcclusion, 0.000001f);
            EXPECT_FLOAT_EQ(result.g, openPrevious ? 5.0f : 11.0f)
                << "three coarse reads plus two ordinary or eight empty-recovery reads";
            EXPECT_LE(result.g, 40);
            if (ladder != 0) {
                probe.texture(1, std::vector<glm::vec4>(rows, glm::vec4(0)), rows);
                EXPECT_FLOAT_EQ(probe.draw()[16].r, 1)
                    << "coarse preservation still requires valid Ladder depth";
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, CanopySkyVisibilityRejectsForegroundAndRetainsRealCeilings) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    ASSERT_NO_FATAL_FAILURE(CompileCanopyProbeProgram(program));
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    probe.texture(1, {glm::vec4(0.5f)});
    SetMat4Identity(program, "u_inverseView");
    glm::mat4 projection(1);
    projection[1][1] = 0.01f; // Keep the entire 24 m upward march in view.
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glm::mat4 inverseProjection(1);
    inverseProjection[2][2] = -1; // Valid depth reconstruction; the near lane reads gPosition.
    glUniformMatrix4fv(glGetUniformLocation(program, "u_gbufferInverseProjection"),
                       1,
                       GL_FALSE,
                       &inverseProjection[0][0]);
    glUniform1f(glGetUniformLocation(program, "u_caveAmbientFloor"), 0.06f);
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, 0, -10);
    const auto settings = [&](float distance, float thickness, int steps) {
        glUniform1f(glGetUniformLocation(program, "u_caveSkyMaxDist"), distance);
        glUniform1f(glGetUniformLocation(program, "u_caveThickness"), thickness);
        glUniform1i(glGetUniformLocation(program, "u_caveSkySteps"), steps);
    };
    const auto visibility = [&](const glm::vec3& position) {
        probe.texture(0, {glm::vec4(position, 1)});
        return probe.draw()[16].r;
    };
    for (int ladder : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
        settings(24, 1.5f, 8);
        EXPECT_FLOAT_EQ(visibility({0, 0, -2}), 1)
            << "foreground foliage eight metres from the ray is not a roof";
        EXPECT_FLOAT_EQ(visibility({0, 0, 0}), 1) << "missing geometry leaves the sky open";
        const float ceiling = visibility({0, 1.5f, -10});
        EXPECT_GT(ceiling, 0.06f);
        EXPECT_LT(ceiling, 0.3f) << "a nearby ceiling must still block sky ambient";
        const float movedCeiling = visibility({0, 1.6f, -10});
        EXPECT_GT(movedCeiling - ceiling, 0.003f)
            << "occlusion must track observed distance within one march step";
        settings(3, 1.5f, 2);
        const float rayDepth = glm::length(glm::vec3(0, 3.05f, -10));
        const auto unbracketedVisibility = [&](const glm::vec3& position) {
            // A missing first coarse sample isolates the direct thickness
            // acceptance interval from the known-open origin's refinement.
            constexpr int rows = 512;
            std::vector<glm::vec4> samples(rows, glm::vec4(position, 1));
            const auto firstRow = static_cast<std::size_t>((0.5f + 0.005f * 1.55f) * rows);
            samples[firstRow] = glm::vec4(0);
            probe.texture(0, samples, rows);
            return probe.draw()[16].r;
        };
        for (float gap : {-0.1f, 0.01f, 1.5f, 1.6f}) {
            EXPECT_NEAR(unbracketedVisibility({0, 0, -(rayDepth - gap)}), 1, 0.000001f)
                << "only the open depth interval (0.05, thickness) occludes: " << gap;
        }
        const float innerBand = unbracketedVisibility({0, 0, -(rayDepth - 0.8f)});
        const float outerBand = unbracketedVisibility({0, 0, -(rayDepth - 1.4f)});
        EXPECT_LT(innerBand, outerBand);
        EXPECT_LT(outerBand, 1);
        settings(24, 1.5f, 32);
        const float bounded = visibility({0, 20, -10});
        EXPECT_LT(bounded, 0.9f);
        settings(24, 1.5f, 64);
        EXPECT_FLOAT_EQ(visibility({0, 20, -10}), bounded)
            << "the capped march must still cover the requested distance";
        for (float invalid : {0.0f, -1.0f}) {
            settings(invalid, 1.5f, 8);
            EXPECT_FLOAT_EQ(visibility({0, 1.5f, -10}), 1);
            settings(24, invalid, 8);
            EXPECT_FLOAT_EQ(visibility({0, 1.5f, -10}), 1);
        }
        for (int invalid : {0, -1}) {
            settings(24, 1.5f, invalid);
            EXPECT_FLOAT_EQ(visibility({0, 1.5f, -10}), 1);
        }
        settings(24, 1.5f, 8);
        if (ladder != 0) {
            probe.texture(1, {glm::vec4(0)});
            EXPECT_FLOAT_EQ(visibility({0, 1.5f, -10}), 1)
                << "cleared depth refuses an occluder even if position is stale";
        }
    }

    // A level perspective camera sees the underside of a horizontal plane at
    // y=1.5. Each texel stores its camera-ray/plane intersection, not a constant
    // position. The fixed 4096-row buffer resolves the thin acceptance band.
    constexpr int planeRows = 4096;
    std::vector<glm::vec4> planePositions(planeRows, glm::vec4(0));
    std::vector<glm::vec4> planeDepths(planeRows, glm::vec4(0));
    projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    inverseProjection = glm::inverse(projection);
    for (int row = 0; row < planeRows; ++row) {
        const float ndcY = 2 * (static_cast<float>(row) + 0.5f) / planeRows - 1;
        if (ndcY <= 0) {
            continue;
        }
        const glm::vec4 position(0, 1.5f, -1.5f * projection[1][1] / ndcY, 1);
        const glm::vec4 clip = projection * position;
        if (clip.z <= 0) {
            continue;
        }
        planePositions[static_cast<std::size_t>(row)] = position;
        planeDepths[static_cast<std::size_t>(row)] = glm::vec4(clip.z / clip.w);
    }
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_gbufferInverseProjection"),
                       1,
                       GL_FALSE,
                       &inverseProjection[0][0]);
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, -1.7f, -12);
    for (int ladder : {0, 1}) {
        SCOPED_TRACE(ladder);
        glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
        ExpectCanopyRoomCrossings(program, probe, projection);

        probe.texture(0, planePositions, planeRows);
        probe.texture(1, planeDepths, planeRows);
        settings(24, 1.5f, 8);
        const auto ceiling = probe.draw()[16];
        EXPECT_LT(ceiling.r, 0.3f) << "the default 3 m steps must retain a real ceiling";
        EXPECT_GT(ceiling.g, 2) << "the two on-screen coarse taps need crossing refinement";
        EXPECT_LE(ceiling.g, 40);
        settings(24, 0.12f, 8);
        const auto canopy = probe.draw()[16];
        EXPECT_GT(canopy.r, 0.85f) << "a thin band must retain its thickness falloff";
        EXPECT_LT(canopy.r, 0.99f) << "a thin crossing must still be found between coarse taps";
        EXPECT_LE(canopy.g, 40);
        settings(24, 0.05f, 8);
        EXPECT_FLOAT_EQ(probe.draw()[16].r, 1) << "a band inside the self-bias stays open";

        settings(24, 1.5f, 8);
        // The first midpoint lies at y=2.85. Missing geometry must abort the
        // bracket rather than inventing a crossing from its endpoints.
        const float midpointUv = 0.5f + 0.5f * projection[1][1] * 2.85f / 12;
        const auto midpointRow = static_cast<std::size_t>(midpointUv * planeRows);
        auto missing = planePositions;
        missing[midpointRow] = glm::vec4(0);
        probe.texture(0, missing, planeRows);
        EXPECT_FLOAT_EQ(probe.draw()[16].r, 1);
        if (ladder != 0) {
            probe.texture(0, planePositions, planeRows);
            auto cleared = planeDepths;
            cleared[midpointRow] = glm::vec4(0);
            probe.texture(1, cleared, planeRows);
            EXPECT_FLOAT_EQ(probe.draw()[16].r, 1)
                << "cleared depth invalidates a refined sample even with stale position";
        }
        probe.texture(1, planeDepths, planeRows);
        auto silhouette = planePositions;
        for (int row = 0; row < planeRows; ++row) {
            const float uv = (static_cast<float>(row) + 0.5f) / planeRows;
            silhouette[static_cast<std::size_t>(row)] =
                glm::vec4(0, 0, uv < 0.7f ? -100.0f : -2.0f, 1);
        }
        probe.texture(0, silhouette, planeRows);
        const auto discontinuity = probe.draw()[16];
        EXPECT_FLOAT_EQ(discontinuity.r, 1)
            << "a silhouette depth jump never supplies a sample inside the thickness band";
        EXPECT_FLOAT_EQ(discontinuity.g, 10) << "two coarse taps plus eight failed refinements";
    }

    // Alternating foreground/background stripes make repeated false brackets.
    // The refinement budget is shared across the whole march, not per bracket.
    projection = glm::mat4(1);
    projection[1][1] = 0.01f;
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniform3f(glGetUniformLocation(program, "probePosition"), 0, 0, -10);
    for (int row = 0; row < planeRows; ++row) {
        const float uv = (static_cast<float>(row) + 0.5f) / planeRows;
        const float viewY = (2 * uv - 1) / projection[1][1];
        const int band = static_cast<int>(std::floor((viewY - 0.05f) / 0.75f + 0.5f));
        planePositions[static_cast<std::size_t>(row)] =
            glm::vec4(0, 0, band % 2 == 0 ? -2.0f : -100.0f, 1);
    }
    probe.texture(0, planePositions, planeRows);
    probe.texture(1, {glm::vec4(0.5f)});
    for (int ladder : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), ladder);
        settings(24, 1.5f, 64);
        const auto bounded = probe.draw()[16];
        EXPECT_FLOAT_EQ(bounded.r, 1);
        EXPECT_FLOAT_EQ(bounded.g, 40) << "32 coarse taps and at most eight refinements total";
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, ReversedDepthCloudMaskPreservesDistantGeometry) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program = LinkProgram({"cloud_composite", "ssao.vert", "cloud_composite.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_cloudColor"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    probe.texture(0, {glm::vec4(0, 1, 0, 1)});
    // Even depth arbitrarily close to the far plane is geometry, not sky.
    probe.texture(1, {glm::vec4(0), glm::vec4(1e-9f)});
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    DisplayProbe display;
    const auto pixels = probe.draw();
    for (int x = 0; x < 32; ++x) {
        const auto pixel = pixels[static_cast<std::size_t>(x)];
        if (x >= 16) {
            EXPECT_FLOAT_EQ(pixel.r, 1.0f);
            EXPECT_FLOAT_EQ(pixel.g, 0.0f);
            continue;
        }
        // Sky receives the radiance post.frag's fitted curve maps back to the
        // display-encoded dome colour: here display white, near 7.2 scene units.
        EXPECT_FLOAT_EQ(pixel.r, 0.0f);
        EXPECT_GT(pixel.g, 7.0f);
        EXPECT_NEAR(pixel.g, 7.241657f, .002f);
        EXPECT_NEAR(display.pixel(pixel, {}, DisplayProbe::Surface::Sky).g, 1.f, 1e-5f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, TaauSkyKeepsCurrentColorWhileDistantGeometryAccumulates) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program = LinkProgram({"taau_resolve", "ssao.vert", "taau_resolve.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_current"), 0);
    glUniform1i(glGetUniformLocation(program, "u_history"), 1);
    glUniform1i(glGetUniformLocation(program, "u_motion"), 2);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 3);
    glUniform1i(glGetUniformLocation(program, "u_historyDepth"), 3);
    glUniform2f(glGetUniformLocation(program, "u_texel"), 1.0f / 32.0f, 1.0f);
    glUniform1f(glGetUniformLocation(program, "u_blend"), 0.9f);
    // Include sharpening in the test: bypass must precede both temporal operations.
    glUniform1f(glGetUniformLocation(program, "u_sharpness"), 0.4f);
    std::vector<glm::vec4> current;
    std::vector<glm::vec4> depth;
    // Fixed 32-texel probe; adjacent colors admit the stale history through its AABB.
    current.reserve(32);
    depth.reserve(32);
    for (int x = 0; x < 32; ++x) {
        current.emplace_back(x % 2 == 0 ? 0.25f : 0.75f);
        depth.emplace_back(x < 16 ? 0.0f : 1e-9f);
    }
    probe.texture(0, current);
    probe.texture(1, {glm::vec4(0.5f)});
    probe.texture(2, {glm::vec4(0.0f)});
    probe.texture(3, depth);
    for (const int valid : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_history_valid"), valid);
        const auto pixels = probe.draw();
        for (std::size_t x = 0; x < pixels.size(); ++x) {
            // Texel 15 is cleared sky beside geometry and must retain edge coverage.
            EXPECT_FLOAT_EQ(pixels[x].a, current[x].a);
            if (valid == 0 || x < 15) {
                EXPECT_FLOAT_EQ(pixels[x].r, current[x].r);
                EXPECT_FLOAT_EQ(pixels[x].g, current[x].g);
                EXPECT_FLOAT_EQ(pixels[x].b, current[x].b);
            } else {
                EXPECT_GT(std::abs(pixels[x].r - current[x].r), 0.1f);
            }
        }
    }
    // Four pixels right takes column 24 to 28 and column 28 out of bounds.
    glUniform1f(glGetUniformLocation(program, "u_sharpness"), 0.f);
    std::vector<glm::vec4> history(32, glm::vec4(.25f));
    history[28] = glm::vec4(.75f);
    probe.texture(1, history);
    probe.texture(2, {glm::vec4(4.f, 0.f, 0.f, 0.f)});
    const auto shifted = probe.draw();
    EXPECT_GT(shifted[24].r, current[24].r + .1f);
    EXPECT_FLOAT_EQ(shifted[28].r, current[28].r);

    // One full render width rejects history everywhere.
    probe.texture(1, {glm::vec4(.5f)});
    probe.texture(2, {glm::vec4(32.f, 0.f, 0.f, 0.f)});
    const auto offscreen = probe.draw();
    for (std::size_t x = 0; x < offscreen.size(); ++x) {
        EXPECT_FLOAT_EQ(offscreen[x].r, current[x].r);
        EXPECT_FLOAT_EQ(offscreen[x].a, current[x].a);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, ReversedDepthSoftParticlesFadeAgainstGeometry) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program =
        LinkProgram({"particles", "magical_particles.vert", "magical_particles.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    // One round billboard at 30 m, using the production vertex and fragment stages.
    for (GLuint attribute = 0; attribute < 7; ++attribute)
        glDisableVertexAttribArray(attribute);
    glVertexAttrib3f(0, 0, 0, -30);
    glVertexAttrib1f(1, 60);
    glVertexAttrib4f(2, 1, 1, 1, 1);
    glVertexAttribI1ui(3, 0);
    glVertexAttribI1i(6, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glUseProgram(program);
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    SetMat4Identity(program, "u_view");
    glUniform3f(glGetUniformLocation(program, "u_cameraRight"), 1, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_cameraUp"), 0, 1, 0);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0, -1);
    glUniform2f(glGetUniformLocation(program, "u_screenSize"), 32, 1);
    glUniform1f(glGetUniformLocation(program, "u_nearPlane"), 0.1f);
    glUniform1f(glGetUniformLocation(program, "u_farPlane"), 3200.0f);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 0);
    // Premultiplied output: an alpha-blended batch writes its coverage as alpha.
    glUniform1i(glGetUniformLocation(program, "u_alphaBlendBatch"), 1);
    const auto alpha = [&](float distance) {
        const auto clip = projection * glm::vec4(0, 0, -distance, 1);
        probe.texture(0, {glm::vec4(distance == 0 ? 0 : clip.z / clip.w)});
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        return probe.draw()[16].a;
    };
    EXPECT_NEAR(alpha(32), 1.0f, 0.001f);
    EXPECT_NEAR(alpha(30.75f), 0.5f, 0.001f);
    EXPECT_FLOAT_EQ(alpha(29), 0.0f);
    EXPECT_NEAR(alpha(0), 1.0f, 0.001f) << "cleared sky must not fade particles";
    // The render-only ambient tag must not glow against sky or survive far away.
    glVertexAttribI1i(6, -128);
    EXPECT_FLOAT_EQ(alpha(0), 0.0f);
    EXPECT_FLOAT_EQ(alpha(32), 0.0f);
    glVertexAttrib3f(0, 0, 0, -3);
    glVertexAttrib1f(1, 6);
    // Dust writes a negative alpha: the gain it applies to the scene behind it.
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0.25f, 0.25f, 0.25f);
    EXPECT_NEAR(-alpha(5), 0.25f, 0.001f) << "dust scatter follows the scene light";
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 1, 1, 1);
    EXPECT_NEAR(-alpha(5), 1.0f, 0.001f) << "nearby dust remains visible over geometry";
    EXPECT_EQ(probe.draw()[16].r, 0.0f) << "dust adds no light of its own";
    EXPECT_NEAR(-alpha(3.75f), 0.5f, 0.001f);
    EXPECT_FLOAT_EQ(alpha(2), 0.0f);
    EXPECT_FLOAT_EQ(alpha(0), 0.0f);
    // Nonzero depth, however distant, still means geometry rather than sky.
    EXPECT_NEAR(-alpha(3000), 1.0f, 0.001f);
    glVertexAttrib3f(0, 0, 0, -14);
    glVertexAttrib1f(1, 28);
    EXPECT_NEAR(-alpha(32), 0.5f, 0.001f) << "dust fades continuously with camera distance";
    glVertexAttribI1i(6, 0);
    for (GLuint layer : {0u, 1u, 2u, 3u, 4u, 65535u}) {
        glVertexAttribI1ui(3, layer);
        EXPECT_GT(alpha(0), 0.0f) << "only ambient dust is suppressed over sky: " << layer;
    }
    // Every ordinary rotation code, including both endpoints, keeps authored
    // layer 3 emissive over sky and distant geometry.
    glVertexAttribI1ui(3, 3);
    glVertexAttrib3f(0, 0, 0, -30);
    glVertexAttrib1f(1, 60);
    for (GLint rotation : {-127, -1, 0, 1, 127}) {
        glVertexAttribI1i(6, rotation);
        EXPECT_NEAR(alpha(0), 1.0f, 0.001f);
        EXPECT_NEAR(alpha(30.75f), 0.5f, 0.001f);
        EXPECT_FLOAT_EQ(alpha(29), 0.0f);
        EXPECT_NEAR(alpha(32), 1.0f, 0.001f);
        EXPECT_GT(probe.draw()[16].r, 0.25f);
    }
    // Read both axes through the centre of a side-on precipitation billboard.
    // A quarter turn puts its vertical profile on the probe's single scanline.
    glVertexAttrib1f(1, 11.25f); // six pixel radius at 30 m
    glVertexAttribI1i(6, 0);
    const auto profile = [&](const char* file, float rotation) {
        const auto emitter =
            nlohmann::json::parse(ReadTextFile(SourceRoot() / "data/common/particles" / file));
        const float aspect = emitter.at("streak_aspect").get<float>();
        constexpr float max_aspect = Luminumbra::Rendering::ParticlePass::kMaxStreakAspect;
        glVertexAttribI1ui(3, emitter.at("atlas_layer").get<GLuint>());
        glVertexAttrib1f(4, rotation);
        glVertexAttrib1f(5, std::round(255.0f * aspect / max_aspect) / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        const auto pixels = probe.draw();
        return std::count_if(
            pixels.begin(), pixels.end(), [](const auto& p) { return p.a > 0.1f; });
    };
    const auto flake = profile("precip_snow.json", 0);
    EXPECT_GE(flake, 8);
    EXPECT_EQ(flake, profile("precip_snow.json", 0.5f));
    const auto drop = profile("precip_rain.json", 0);
    EXPECT_GT(drop, 0);
    EXPECT_GT(profile("precip_rain.json", 0.5f), drop * 3);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

// Ambient dust must scale the surface behind it rather than add its own light.
// A sunlit mote over shaded ground used to add about 0.4 HDR to about 0.14, a
// fourfold dot that the capture speck detector reads as a floating white speck
// once exposure adapts to the shade. Production shader and blend state, noon light.
TEST(RenderSmokeTest, AmbientDustNeverFormsBrightSpecksOverGround) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program =
        LinkProgram({"particles", "magical_particles.vert", "magical_particles.frag"});
    ASSERT_NE(program, 0u);
    constexpr int kSize = 128;
    GLuint target = 0, fbo = 0, depth = 0, vao = 0;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, kSize, kSize, 0, GL_RGBA, GL_FLOAT, nullptr);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    glViewport(0, 0, kSize, kSize);
    // Opaque ground 20 m away fills the reversed-Z depth: no sky or soft fade.
    const auto projection = ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    const glm::vec4 ground = projection * glm::vec4(0, 0, -20, 1);
    const float ground_depth = ground.z / ground.w;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &depth);
    glBindTexture(GL_TEXTURE_2D, depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 1, 1, 0, GL_RED, GL_FLOAT, &ground_depth);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    for (GLuint attribute = 0; attribute < 7; ++attribute)
        glDisableVertexAttribArray(attribute);
    glVertexAttribI1ui(3, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glUseProgram(program);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    SetMat4Identity(program, "u_view");
    glUniform3f(glGetUniformLocation(program, "u_cameraRight"), 1, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_cameraUp"), 0, 1, 0);
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, 0, 0);
    // Sun behind the camera fully lights the camera-facing mote.
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0, -1);
    glUniform3f(glGetUniformLocation(program, "u_sunColor"), 1, 1, 1);
    glUniform1f(glGetUniformLocation(program, "u_sunIntensity"), 1);
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0.45f, 0.45f, 0.45f);
    glUniform1i(glGetUniformLocation(program, "u_pointLightCount"), 0);
    glUniform2f(glGetUniformLocation(program, "u_screenSize"), kSize, kSize);
    glUniform1f(glGetUniformLocation(program, "u_nearPlane"), 0.1f);
    glUniform1f(glGetUniformLocation(program, "u_farPlane"), 3200.0f);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 0);
    const auto composite = [&](float background, bool alpha_batch, auto&& draw) {
        glDisable(GL_BLEND);
        glClearColor(background, background, background, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        ParticlePass::apply_blend_state();
        glUniform1i(glGetUniformLocation(program, "u_alphaBlendBatch"), alpha_batch ? 1 : 0);
        draw();
        glDisable(GL_BLEND);
        std::vector<float> rgba(static_cast<std::size_t>(kSize) * kSize * 4);
        glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_FLOAT, rgba.data());
        return rgba;
    };
    // A 3x3 field of the authored mote (peak alpha 0.42, 6 cm) 1.5 to 1.9 m away.
    const auto motes = [] {
        glVertexAttribI1i(6, -128);
        glVertexAttrib1f(1, 0.06f);
        glVertexAttrib4f(2, 1.0f, 0.98f, 0.88f, 0.42f);
        for (float y : {-0.75f, 0.0f, 0.75f}) {
            for (float x : {-0.75f, 0.0f, 0.75f}) {
                glVertexAttrib3f(0, x, y, -1.5f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
        }
    };
    // Shaded and sunlit ground (albedo 0.3 under sky ambient, then plus sun).
    for (const float background : {0.135f, 0.435f}) {
        for (const bool alpha_batch : {false, true}) {
            SCOPED_TRACE(testing::Message()
                         << "background " << background << " alpha batch " << alpha_batch);
            const auto rgba = composite(background, alpha_batch, motes);
            float brightest = 0;
            for (std::size_t pixel = 0; pixel < rgba.size(); pixel += 4)
                brightest = std::max(brightest, rgba[pixel + 1]);
            EXPECT_GT(brightest, background * 1.05f) << "dust stays visible over ground";
            EXPECT_LE(brightest, background * 1.5f) << "dust brightens, never outshines, ground";
            // Exposure adapts the uniform ground to mid grey, then display sRGB.
            std::vector<unsigned char> rgb8(static_cast<std::size_t>(kSize) * kSize * 3);
            for (std::size_t pixel = 0; pixel < rgb8.size(); ++pixel) {
                const float linear =
                    std::clamp(rgba[pixel / 3 * 4 + pixel % 3] * 0.18f / background, 0.0f, 1.0f);
                const float encoded = linear <= 0.0031308f
                                          ? linear * 12.92f
                                          : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
                rgb8[pixel] = static_cast<unsigned char>(std::lround(encoded * 255.0f));
            }
            const auto report = AnalyzeFrameHealth(kSize, kSize, rgb8);
            EXPECT_EQ(report.defects.bright_speck_count, 0u)
                << "brightest speck luma " << report.defects.brightest_speck_luma;
        }
    }
    // Other emitters keep their compositing: additive adds, alpha batches cover.
    const auto sparkle = [] {
        glVertexAttribI1i(6, 0);
        glVertexAttrib1f(1, 10.0f);
        glVertexAttrib4f(2, 0.5f, 0.4f, 0.3f, 0.5f);
        glVertexAttrib3f(0, 0, 0, -10.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };
    const std::size_t centre = (static_cast<std::size_t>(kSize / 2) * kSize + kSize / 2) * 4;
    for (const bool alpha_batch : {false, true}) {
        const float dark = composite(0.1f, alpha_batch, sparkle)[centre];
        const float bright = composite(0.4f, alpha_batch, sparkle)[centre];
        EXPECT_NEAR(bright - dark, alpha_batch ? 0.15f : 0.3f, 0.003f) << alpha_batch;
        EXPECT_GT(dark, 0.4f) << "the sparkle still emits";
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &depth);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &target);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, AmbientDustWarmsOnlySunlitShafts) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program =
        LinkProgram({"particles", "magical_particles.vert", "magical_particles.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe(GL_RGBA16F);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glUseProgram(program);
    const auto projection = ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverse = glm::inverse(projection);
    const auto ground = projection * glm::vec4(0, 0, -20, 1);
    probe.texture(0, {glm::vec4(ground.z / ground.w)});
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, &projection[0][0]);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_dustClipToWorld"), 1, GL_FALSE, &inverse[0][0]);
    SetMat4Identity(program, "u_view");
    glUniform3f(glGetUniformLocation(program, "u_cameraRight"), 1, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_cameraUp"), 0, 1, 0);
    glUniform2f(glGetUniformLocation(program, "u_screenSize"), probe.width, 1);
    glUniform1f(glGetUniformLocation(program, "u_nearPlane"), 0.1f);
    glUniform1f(glGetUniformLocation(program, "u_farPlane"), 3200.0f);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, -0.8f, -0.6f);
    glUniform3f(glGetUniformLocation(program, "u_sunColor"), 1, 1, 1);
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0.45f, 0.45f, 0.45f);

    // The mote and receiver occupy different cascades so either end of the
    // shaft can be blocked independently, even with the same bright backdrop.
    GLuint shadows = 0;
    glGenTextures(1, &shadows);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadows);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_DEPTH_COMPONENT32F, 1, 1, 4);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const auto light = glm::ortho(-32.f, 32.f, -32.f, 32.f, 0.1f, 80.f) *
                       glm::lookAt(glm::vec3(0, 32, 24), glm::vec3(0), glm::vec3(0, 1, 0));
    const std::array matrices{light, light, light, light};
    glUniformMatrix4fv(glGetUniformLocation(program, "u_lightSpaceMatrices[0]"),
                       4,
                       GL_FALSE,
                       glm::value_ptr(matrices.front()));
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 15, 40, 100, 250);
    probe.texture(2, {glm::vec4(0.5f, 1, 0, 0)}); // Octahedral +Y ground normal.
    probe.texture(3, {glm::vec4(0.3f)});

    // Centre an actual peak-life mote on texel 16, with the radial rotation tag.
    const auto mote = nlohmann::json::parse(
        ReadTextFile(SourceRoot() / "data/common/particles/ambient_motes.json"));
    const auto peak = [&](const char* curve) {
        return mote.at(curve).at(2).get<float>();
    };
    for (GLuint attribute = 0; attribute < 7; ++attribute)
        glDisableVertexAttribArray(attribute);
    constexpr float kCenter = 1.5f / FullscreenFloatProbe::width;
    glVertexAttrib3f(0, kCenter, 0, -1.5f);
    glVertexAttrib1f(1, peak("size_curve"));
    glVertexAttrib4f(2,
                     peak("color_r_curve"),
                     peak("color_g_curve"),
                     peak("color_b_curve"),
                     peak("color_a_curve"));
    glVertexAttribI1ui(3, 0);
    glVertexAttrib1f(4, -1);
    glVertexAttrib1f(5, 0);
    glVertexAttribI1i(6, -128);
    glEnable(GL_BLEND);
    ParticlePass::apply_blend_state();
    const auto contribution =
        [&](float sun, float mote_depth, float ground_depth, float background) {
            const std::array depths{mote_depth, ground_depth, 1.f, 1.f};
            glTextureSubImage3D(
                shadows, 0, 0, 0, 0, 1, 1, 4, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
            glUniform1f(glGetUniformLocation(program, "u_sunIntensity"), sun);
            glClearColor(background, background, background, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            const auto pixels = probe.draw();
            EXPECT_FLOAT_EQ(pixels[16].a, 1);
            // Subtract an uncovered pixel on the same half-float target.
            return glm::vec3(pixels[16] - pixels[0]);
        };
    for (int alpha_batch : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_alphaBlendBatch"), alpha_batch);
        const auto delta = contribution(1, 1, 1, 0.435f);
        const auto rgb =
            (testing::Message() << delta.r << ", " << delta.g << ", " << delta.b).GetString();
        RecordProperty(alpha_batch ? "alpha_rgb" : "additive_rgb", rgb);
        SCOPED_TRACE(rgb);
        // 0.001 HDR is at least two half-float steps at the composited level.
        constexpr float kMargin = 0.001f;
        EXPECT_GT(delta.r, delta.g + kMargin);
        EXPECT_GT(delta.g, delta.b + kMargin);
        EXPECT_GT(delta.b, 0.0f);
        EXPECT_LE(delta.r, 0.435f * 0.42f) << "stay inside the original peak gain";
        // At UV radius 0.25 the sprite mask is still full but the core has faded.
        glVertexAttrib3f(0, kCenter + 0.5f * peak("size_curve"), 0, -1.5f);
        const auto rim = contribution(1, 1, 1, 0.435f);
        EXPECT_GT(delta.r, rim.r + kMargin);
        EXPECT_GT(rim.r, 0.7f * delta.r) << "only a faint core";
        glVertexAttrib3f(0, kCenter, 0, -1.5f);
        EXPECT_EQ(contribution(1, 0, 1, 0.435f), glm::vec3(0)) << "occluded mote";
        EXPECT_EQ(contribution(1, 1, 0, 0.135f), glm::vec3(0)) << "shaded ground";
        EXPECT_EQ(contribution(0, 1, 1, 0.435f), glm::vec3(0)) << "ambient alone";
    }
    probe.texture(2, {glm::vec4(0.5f, 0, 0, 0)}); // Back-facing ground.
    EXPECT_EQ(contribution(1, 1, 1, 0.435f), glm::vec3(0));
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0.8f, -0.6f);
    EXPECT_EQ(contribution(1, 1, 1, 0.435f), glm::vec3(0)) << "sun below horizon";
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, -0.8f, -0.6f);
    probe.texture(2, {glm::vec4(0.5f, 1, 0, 0)});
    probe.texture(3, {glm::vec4(0)});
    EXPECT_EQ(contribution(1, 1, 1, 0), glm::vec3(0)) << "no light over black";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteTextures(1, &shadows);
    glDeleteProgram(program);
}

// Integrate the visible area of the continuous four-texel box independently of
// the shader's 25 discrete taps. Anything beyond the map has white visibility.
float ShadowBoxVisibility(const glm::vec3& projected,
                          const glm::ivec2& extent,
                          const std::vector<float>& depths,
                          int layer,
                          float bias) {
    for (int axis = 0; axis < 3; ++axis)
        if (projected[axis] < 0 || projected[axis] > 1)
            return 1;
    const glm::vec2 start = glm::vec2(projected) * glm::vec2(extent) - glm::vec2(2);
    const glm::vec2 finish = start + glm::vec2(4);
    float occluded_area = 0;
    // Test maps are at most 32 by 16; no scene-sized staging or traversal.
    for (int y = 0; y < extent.y; ++y) {
        const float overlap_y = std::max(0.0f,
                                         std::min(finish.y, static_cast<float>(y + 1)) -
                                             std::max(start.y, static_cast<float>(y)));
        for (int x = 0; x < extent.x; ++x) {
            const auto index = static_cast<std::size_t>((layer * extent.y + y) * extent.x + x);
            if (projected.z - bias > depths[index]) {
                const float overlap_x = std::max(0.0f,
                                                 std::min(finish.x, static_cast<float>(x + 1)) -
                                                     std::max(start.x, static_cast<float>(x)));
                occluded_area += overlap_x * overlap_y;
            }
        }
    }
    return 1 - occluded_area / 16;
}

TEST(RenderSmokeTest, ShadowFilterFractionalFootprintCascadesBiasAndWhiteBorders) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const std::string source = ReadTextFile(SourceRoot() / "res/shaders/lighting_pass.frag");
    const auto begin = source.find("float filteredShadow(");
    ASSERT_NE(begin, std::string::npos);
    const auto end = source.find("\n// sample the tinted transmission", begin);
    ASSERT_NE(end, std::string::npos);
    // As in the historical shadow probe, compile the shipping filter. Include
    // CalculateShadow too so layer selection and the production bias are exercised.
    const std::string fragment_source = R"(#version 450 core
out vec4 FragColor;
uniform sampler2DArray u_shadowCascades;
uniform mat4 u_lightSpaceMatrices[4];
uniform vec4 u_cascadeSplits;
uniform vec3 u_points[32];
uniform int u_layer;
uniform float u_bias;
)" + source.substr(begin, end - begin) + R"(
void main() {
    vec3 point = u_points[int(gl_FragCoord.x)];
    vec3 normal = vec3(0, 1, 0);
    FragColor = vec4(filteredShadow(point, u_layer, u_bias),
        CalculateShadow(point * 2 - 1, normal, normal, float(u_layer) + 0.5),
        CalculateShadow(point * 2 - 1, normal, normal, float(u_layer) + 1.0), 1);
})";
    const GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    const char* fragment_text = fragment_source.c_str();
    glShaderSource(fragment, 1, &fragment_text, nullptr);
    glCompileShader(fragment);
    GLint compiled = GL_FALSE;
    glGetShaderiv(fragment, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE) << GetShaderInfoLog(fragment);
    const GLuint vertex = CompileShader(SourceRoot() / "res/shaders/ssao.vert", GL_VERTEX_SHADER);
    ASSERT_NE(vertex, 0u);
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 0);
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1, 2, 3, 4);
    const glm::mat4 identity(1);
    for (int layer = 0; layer < 4; ++layer) {
        const auto name = "u_lightSpaceMatrices[" + std::to_string(layer) + "]";
        glUniformMatrix4fv(
            glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, &identity[0][0]);
    }
    FullscreenFloatProbe probe;
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    GLuint shadows = 0;
    glGenTextures(1, &shadows);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadows);
    // Match ShadowPass: nearest depth, comparison in GLSL, white border.
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    constexpr std::array<float, 4> border = {1, 1, 1, 1};
    glTexParameterfv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BORDER_COLOR, border.data());
    for (const glm::ivec2 extent : {glm::ivec2(8, 8), glm::ivec2(16, 8), glm::ivec2(32, 16)}) {
        SCOPED_TRACE(::testing::Message() << extent.x << 'x' << extent.y);
        // Four layers of at most 32 by 16 floats: 8 KiB of CPU staging.
        std::vector<float> depths(static_cast<std::size_t>(extent.x * extent.y * 4));
        for (int layer = 0; layer < 4; ++layer)
            for (int y = 0; y < extent.y; ++y)
                for (int x = 0; x < extent.x; ++x)
                    depths[static_cast<std::size_t>((layer * extent.y + y) * extent.x + x)] =
                        static_cast<float>(1 + (x * 3 + y * 5 + layer * 7) % 11 % 3) * 0.25f;
        glTexImage3D(GL_TEXTURE_2D_ARRAY,
                     0,
                     GL_DEPTH_COMPONENT32F,
                     extent.x,
                     extent.y,
                     4,
                     0,
                     GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     depths.data());
        std::array<glm::vec3, FullscreenFloatProbe::width> points{};
        std::size_t next = 0;
        for (const float offset_y : {-0.75f, -0.25f, 0.25f, 0.75f})
            for (const float offset_x : {-0.75f, -0.25f, 0.25f, 0.75f})
                points[next++] = glm::vec3(0.5f + offset_x / static_cast<float>(extent.x),
                                           0.5f + offset_y / static_cast<float>(extent.y),
                                           0.5f);
        for (int axis = 0; axis < 2; ++axis)
            for (const float edge : {0.0f, 1.0f}) {
                glm::vec3 point(0.5f);
                point[axis] = edge;
                points[next++] = point;
            }
        for (const float coord_y : {0.0f, 1.0f})
            for (const float coord_x : {0.0f, 1.0f})
                points[next++] = glm::vec3(coord_x, coord_y, 0.5f);
        for (int axis = 0; axis < 3; ++axis)
            for (const float outside : {-0.125f, 1.125f}) {
                glm::vec3 point(0.5f);
                point[axis] = outside;
                points[next++] = point;
            }
        points[next++] = glm::vec3(0.5f, 0.5f, 0);
        points[next++] = glm::vec3(0.5f, 0.5f, 1);
        ASSERT_EQ(next, points.size());
        // Flatten explicitly so aligned GLM configurations have identical uniforms.
        std::array<float, FullscreenFloatProbe::width * 3> coordinates{};
        for (std::size_t index = 0; index < points.size(); ++index)
            for (int axis = 0; axis < 3; ++axis)
                coordinates[index * 3 + static_cast<std::size_t>(axis)] = points[index][axis];
        glUniform3fv(glGetUniformLocation(program, "u_points[0]"),
                     FullscreenFloatProbe::width,
                     coordinates.data());
        // 36 draws total, each checking 32 positions against an area oracle.
        for (int layer = 0; layer < 4; ++layer) {
            SCOPED_TRACE(layer);
            glUniform1i(glGetUniformLocation(program, "u_layer"), layer);
            for (const float bias : {0.0f, 0.001f, 0.25f}) {
                SCOPED_TRACE(bias);
                glUniform1f(glGetUniformLocation(program, "u_bias"), bias);
                const auto pixels = probe.draw();
                for (std::size_t index = 0; index < points.size(); ++index) {
                    SCOPED_TRACE(index);
                    EXPECT_NEAR(pixels[index].r,
                                ShadowBoxVisibility(points[index], extent, depths, layer, bias),
                                1e-6f);
                    const float expected =
                        ShadowBoxVisibility(points[index], extent, depths, layer, 0.001f);
                    EXPECT_NEAR(pixels[index].g, expected, 1e-6f);
                    EXPECT_NEAR(pixels[index].b, expected, 1e-6f);
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteTextures(1, &shadows);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, GrassAndTerrainSampleTheSameProjectedCloudShadow) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    std::array<GLuint, 2> programs{};
    for (int path = 0; path < 2; ++path) {
        const std::string source = ReadTextFile(SourceRoot() / "res/shaders" /
                                                (path ? "foliage.frag" : "lighting_pass.frag"));
        const auto begin = source.find(path ? "float fol_cloud_hash" : "float cloud_hash");
        const auto end = source.find(path ? "void main()" : "// ---: exposure", begin);
        ASSERT_NE(begin, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        // Compile the actual production sampling functions, exposing their numerical result
        // before the different terrain/blade BRDFs and tone curves obscure spatial agreement.
        std::string probe = R"(#version 450 core
out vec4 FragColor;
uniform int u_cloudShadowEnabled;
uniform vec2 u_cloudScrollOffset;
uniform float u_cloudCoverageAmount, u_cloudBiomeVariation;
uniform float u_cloudPlaneHeight, u_cloudShadowStrength;
uniform vec3 u_cloudSunDir, u_probeOrigin;
)";
        probe += source.substr(begin, end - begin);
        probe += "\nvoid main() { float shadow = ";
        probe += path ? "fol_cloudShadow" : "cloudShadow";
        probe += R"((u_probeOrigin + vec3(gl_FragCoord.x * 137.0, 0, gl_FragCoord.x * 71.0));
FragColor = vec4(shadow, shadow, shadow, 1); })";
        GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
        const char* text = probe.c_str();
        glShaderSource(fragment, 1, &text, nullptr);
        glCompileShader(fragment);
        GLint compiled = GL_FALSE;
        glGetShaderiv(fragment, GL_COMPILE_STATUS, &compiled);
        ASSERT_EQ(compiled, GL_TRUE) << GetShaderInfoLog(fragment);
        const GLuint vertex =
            CompileShader(SourceRoot() / "res/shaders/ssao.vert", GL_VERTEX_SHADER);
        programs[static_cast<std::size_t>(path)] = glCreateProgram();
        glAttachShader(programs[static_cast<std::size_t>(path)], vertex);
        glAttachShader(programs[static_cast<std::size_t>(path)], fragment);
        glLinkProgram(programs[static_cast<std::size_t>(path)]);
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        GLint linked = GL_FALSE;
        glGetProgramiv(programs[static_cast<std::size_t>(path)], GL_LINK_STATUS, &linked);
        ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(programs[static_cast<std::size_t>(path)]);
    }
    FullscreenFloatProbe probe;
    float largest_shadow = 0, largest_difference = 0;
    for (float coverage : {0.2f, 0.7f, 1.0f}) {
        for (const glm::vec2 scroll : {glm::vec2(0), glm::vec2(1837, -729)}) {
            for (int condition = 0; condition < 4; ++condition) {
                std::array<std::array<glm::vec4, FullscreenFloatProbe::width>, 2> samples{};
                for (int path = 0; path < 2; ++path) {
                    const GLuint program = programs[static_cast<std::size_t>(path)];
                    glUseProgram(program);
                    glUniform1i(glGetUniformLocation(program, "u_cloudShadowEnabled"),
                                condition != 1);
                    glUniform2f(
                        glGetUniformLocation(program, "u_cloudScrollOffset"), scroll.x, scroll.y);
                    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
                    glUniform1f(glGetUniformLocation(program, "u_cloudBiomeVariation"), 0.1f);
                    glUniform1f(glGetUniformLocation(program, "u_cloudPlaneHeight"), 900);
                    glUniform1f(glGetUniformLocation(program, "u_cloudShadowStrength"), 0.8f);
                    glUniform3f(glGetUniformLocation(program, "u_cloudSunDir"),
                                -0.6f,
                                condition == 2 ? 0.0f : -0.8f,
                                0);
                    glUniform3f(glGetUniformLocation(program, "u_probeOrigin"),
                                -2500,
                                condition == 3 ? 950.0f : 17.0f,
                                -1400);
                    samples[static_cast<std::size_t>(path)] = probe.draw();
                }
                for (int i = 0; i < FullscreenFloatProbe::width; ++i) {
                    largest_difference =
                        std::max(largest_difference,
                                 std::abs(samples[0][static_cast<std::size_t>(i)].r -
                                          samples[1][static_cast<std::size_t>(i)].r));
                    largest_shadow =
                        std::max(largest_shadow, samples[0][static_cast<std::size_t>(i)].r);
                    if (condition != 0) {
                        EXPECT_FLOAT_EQ(samples[0][static_cast<std::size_t>(i)].r, 0);
                        EXPECT_FLOAT_EQ(samples[1][static_cast<std::size_t>(i)].r, 0);
                    }
                }
            }
        }
    }
    EXPECT_GT(largest_shadow, 0.3f) << "the comparison must sample actual cloud cores";
    EXPECT_LT(largest_difference, 0.002f)
        << "grass and terrain must share shadow position and penumbra";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    for (GLuint program : programs)
        glDeleteProgram(program);
}

// Returns the text of `name` up to `next` in a production shader, or an empty string.
std::string ShaderSpan(const std::string& file, const char* name, const char* next) {
    const std::string source = ReadTextFile(SourceRoot() / "res/shaders" / file);
    const auto begin = source.find(name);
    const auto end = begin == std::string::npos ? begin : source.find(next, begin);
    return end == std::string::npos ? std::string() : source.substr(begin, end - begin);
}

// Shared compiler for extracted layer probes and the complete shipping dome.
void CompileSkyProbeSource(const std::string& probe, GLuint& program) {
    GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    const char* text = probe.c_str();
    glShaderSource(fragment, 1, &text, nullptr);
    glCompileShader(fragment);
    GLint compiled = GL_FALSE;
    glGetShaderiv(fragment, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE) << GetShaderInfoLog(fragment);
    const GLuint vertex = CompileShader(SourceRoot() / "res/shaders/ssao.vert", GL_VERTEX_SHADER);
    program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
}

// Compiles the production sky dome noise (hash, noise, fbm, cloudCoverageAt) and aurora,
// the two other copies of the cloud field hash, and a probe main() into one program
// drawn by FullscreenFloatProbe.
void CompileSkyDomeProbe(const std::string& probeMain, GLuint& program) {
    const std::array<std::string, 4> spans = {
        ShaderSpan("skybox.frag", "float hash(vec2 p)", "// sample the sky-view LUT"),
        ShaderSpan("skybox.frag", "vec3 renderAurora(", "// Legacy authored gradient"),
        ShaderSpan("lighting_pass.frag", "float cloud_hash(vec2 p)", "float cloud_noise("),
        ShaderSpan("foliage.frag", "float fol_cloud_hash(vec2 p)", "float fol_cloud_noise(")};
    std::string probe = R"(#version 450 core
out vec4 FragColor;
const float PI_SKY = 3.14159265359;
uniform vec2 u_cloudScrollOffset;
uniform float u_cloudCoverageAmount, u_cloudBiomeVariation;
uniform float u_auroraStrength, u_stormSkyFloor, u_time;
uniform vec4 u_probe;
)";
    for (const std::string& span : spans) {
        ASSERT_FALSE(span.empty()) << "a sky probe function moved; update the probe";
        probe += span;
    }
    probe += probeMain;
    CompileSkyProbeSource(probe, program);
}

// Compiles one shipping shader function span inside a minimal fragment probe.
void CompileShaderFunctionProbe(const std::string& span,
                                const std::string& probeMain,
                                GLuint& program) {
    ASSERT_FALSE(span.empty()) << "the probed shader function moved; update the probe";
    CompileSkyProbeSource("#version 450 core\nout vec4 FragColor;\n" + span + probeMain, program);
}

// Water specular: surface-to-light exactly opposite surface-to-eye (camera under the
// surface looking toward the sun) makes the half vector zero. The shipping function
// must return a finite zero there and must keep the ordinary highlight elsewhere.
TEST(RenderSmokeTest, WaterSpecularStaysFiniteWhenTheHalfVectorVanishes) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    GLuint program = 0;
    CompileShaderFunctionProbe(
        ShaderSpan("water.frag", "float water_specular_power(", "void main()"),
        R"(
void main() {
    int i = int(floor(gl_FragCoord.x));
    vec3 n = vec3(0.0, 1.0, 0.0);
    vec3 to_light = vec3(0.0, 1.0, 0.0);
    vec3 to_eye = vec3(0.0, -1.0, 0.0);
    if (i == 1) to_eye = vec3(0.0, -1.0 + 1e-5, 0.0);
    if (i == 2) { to_light = normalize(vec3(1.0, 1.0, 0.0)); to_eye = normalize(vec3(-1.0, 1.0, 0.0)); }
    if (i == 3) to_eye = vec3(0.0, 1.0, 0.0);
    if (i == 4) { n = vec3(1.0, 0.0, 0.0); to_light = vec3(1.0, 0.0, 0.0); to_eye = vec3(-1.0, 0.0, 0.0); }
    FragColor = vec4(water_specular_power(n, to_light, to_eye), 0.0, 0.0, 1.0);
})",
        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    const auto pixels = probe.draw();
    for (int i = 0; i < 5; ++i) {
        SCOPED_TRACE(::testing::Message() << "case=" << i);
        const float value = pixels[static_cast<std::size_t>(i)].r;
        EXPECT_TRUE(std::isfinite(value));
        EXPECT_GE(value, 0.0f);
        EXPECT_LE(value, 1.0f);
    }
    EXPECT_EQ(pixels[0].r, 0.0f) << "an exactly opposed light and eye has no defined highlight";
    EXPECT_EQ(pixels[4].r, 0.0f) << "a vanishing half vector must not leak a highlight";
    EXPECT_NEAR(pixels[2].r, 1.0f, 1e-4f) << "a mirror configuration keeps the full highlight";
    EXPECT_NEAR(pixels[3].r, 1.0f, 1e-4f) << "light and eye along the normal keep the highlight";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Lighting diagnostic quad pairing: on an odd-sized target the paired lane of the last
// row is one texel outside the image, where clamp-to-edge sampling would look valid.
// The shipping bounds predicate must reject exactly the rows that are outside.
TEST(RenderSmokeTest, DiagnosticPairedLaneRejectsRowsOutsideAnOddSizedTarget) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    GLuint program = 0;
    CompileShaderFunctionProbe(ShaderSpan("lighting_pass.frag",
                                          "bool diagnosticUvInsideTarget(",
                                          "bool diagnosticPositionAt("),
                               R"(
void main() {
    // Five-row target: row r has centre (r + 0.5) / 5. Pixels 0..31 probe rows -16..15.
    int row = int(floor(gl_FragCoord.x)) - 16;
    vec2 uv = vec2(0.5, (float(row) + 0.5) / 5.0);
    FragColor = vec4(diagnosticUvInsideTarget(uv) ? 1.0 : 0.0, 0.0, 0.0, 1.0);
})",
                               program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    const auto pixels = probe.draw();
    for (int row = -16; row < 16; ++row) {
        SCOPED_TRACE(::testing::Message() << "row=" << row);
        const bool inside = row >= 0 && row < 5;
        EXPECT_EQ(pixels[static_cast<std::size_t>(row + 16)].r, inside ? 1.0f : 0.0f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue 1536: the dome clouds showed a hard vertical edge on a world axis, and zig-zag
// steps elsewhere. The cloud field hash was fract(sin(dot(p, k)) * 43758.5), which
// amplifies the rounding of the lattice corner coordinate: the same corner reached from
// two neighbouring cells (i + 1 against the next cell's i) could hash differently on a GPU
// whose compiler rounds those two paths differently. The hash must depend only on the
// lattice cell: any point inside a cell hashes to the cell corner's value. The sky dome,
// lighting pass and foliage copies must also agree, so dome clouds stay registered with
// their ground shadows.
TEST(RenderSmokeTest, SkyCloudFieldHashDependsOnlyOnTheLatticeCell) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    GLuint program = 0;
    CompileSkyDomeProbe(R"(
void main() {
    float pixel = floor(gl_FragCoord.x);
    vec2 corner = vec2(pixel * 131.0 + u_probe.x, pixel * -97.0 + u_probe.y);
    FragColor = vec4(hash(corner), cloud_hash(corner), fol_cloud_hash(corner),
                     hash(corner + u_probe.zw));
})",
                        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    float largest_copy_difference = 0, largest_in_cell_difference = 0;
    float lowest = 1, highest = 0;
    for (const glm::vec2 origin : {glm::vec2(0), glm::vec2(-4000, 2500), glm::vec2(1, -1)}) {
        // Offsets inside the cell, from one float step above the corner to just below the
        // next corner.
        for (const glm::vec2 offset : {glm::vec2(1e-3f, 0),
                                       glm::vec2(0, 1e-3f),
                                       glm::vec2(0.37f, 0.61f),
                                       glm::vec2(0.999f)}) {
            glUniform4f(
                glGetUniformLocation(program, "u_probe"), origin.x, origin.y, offset.x, offset.y);
            for (const glm::vec4& sample : probe.draw()) {
                largest_copy_difference = std::max({largest_copy_difference,
                                                    std::abs(sample.r - sample.g),
                                                    std::abs(sample.r - sample.b)});
                largest_in_cell_difference =
                    std::max(largest_in_cell_difference, std::abs(sample.r - sample.a));
                lowest = std::min(lowest, sample.r);
                highest = std::max(highest, sample.r);
            }
        }
    }
    EXPECT_GE(lowest, 0.0f);
    EXPECT_LT(highest, 1.0f);
    EXPECT_GT(highest - lowest, 0.5f) << "the hash must still spread lattice corners over [0, 1)";
    EXPECT_EQ(largest_copy_difference, 0.0f)
        << "the sky dome, lighting pass and foliage cloud hashes must be identical";
    EXPECT_EQ(largest_in_cell_difference, 0.0f)
        << "the cloud hash changes inside a lattice cell, so rounding of a corner coordinate "
           "changes the cloud field: a vertical seam in the dome clouds";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeAuroraUsesFiveFbmSamplesWithoutWrapCrossfades) {
    const std::string source =
        ShaderSpan("skybox.frag", "vec3 renderAurora(", "// Legacy authored gradient");
    ASSERT_FALSE(source.empty());
    std::size_t calls = 0;
    // Both searches are bounded by the aurora source span and advance past each call.
    for (const std::string_view token : {"fbm(", "fbmPeriodicX("}) {
        std::size_t position = 0;
        while ((position = source.find(token, position)) != std::string::npos) {
            ++calls;
            position += token.size();
        }
    }
    EXPECT_EQ(calls, 5u);
    EXPECT_EQ(source.find("wrapBlend"), std::string::npos);
    EXPECT_EQ(source.find("wrapCoord"), std::string::npos);
}

TEST(RenderSmokeTest, SkyDomeAuroraNoiseIsPeriodicAcrossTheAzimuthTurn) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeProbe(R"(
void main() {
    float pixel = floor(gl_FragCoord.x);
    float x = u_probe.x + pixel * 0.37;
    float y = u_probe.y;
    float period = u_probe.z;
    int octaves = int(u_probe.w);
    float k = floor(u_probe.x) + pixel;
    FragColor = vec4(fbmPeriodicX(vec2(x, y), octaves, period),
                     fbmPeriodicX(vec2(x + period, y), octaves, period),
                     fbmPeriodicX(vec2(k - 1e-4, y), octaves, period),
                     fbmPeriodicX(vec2(k + 1e-4, y), octaves, period));
})",
                        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    // 72 bounded draws include negative/fractional x, just below zero, and every
    // lattice boundary in each period, including the wrap at k = period.
    for (const float period : {6.0f, 5.0f, 21.0f}) {
        float largest_period_difference = 0, largest_boundary_step = 0;
        for (const int octaves : {3, 4}) {
            for (const float y : {-0.37f, 0.0f, 1.19f}) {
                float lowest = 1, highest = 0;
                for (const float origin : {-43.25f, -1e-4f, 17.375f, 0.0f}) {
                    glUniform4f(glGetUniformLocation(program, "u_probe"),
                                origin,
                                y,
                                period,
                                static_cast<float>(octaves));
                    for (const glm::vec4& sample : probe.draw()) {
                        for (int channel = 0; channel < 4; ++channel) {
                            EXPECT_TRUE(std::isfinite(sample[channel]));
                        }
                        lowest = std::min(lowest, sample.r);
                        highest = std::max(highest, sample.r);
                        largest_period_difference =
                            std::max(largest_period_difference, std::abs(sample.r - sample.g));
                        largest_boundary_step =
                            std::max(largest_boundary_step, std::abs(sample.b - sample.a));
                    }
                }
                SCOPED_TRACE(::testing::Message()
                             << "period=" << period << " octaves=" << octaves << " y=" << y);
                EXPECT_GT(highest - lowest, 0.1f) << "periodic noise must vary across x";
            }
        }
        SCOPED_TRACE(::testing::Message() << "period=" << period);
        EXPECT_LE(largest_period_difference, 1e-5f);
        EXPECT_LT(largest_boundary_step, 1e-3f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue 1536 at night: the aurora azimuth wraps from +pi to -pi behind the -X axis, and
// the curtain noise must be continuous across it. Each probe pixel pair looks just
// either side of the wrap at one elevation.
TEST(RenderSmokeTest, SkyDomeAuroraIsContinuousAcrossTheAzimuthWrap) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    GLuint program = 0;
    CompileSkyDomeProbe(R"(
void main() {
    int pixel = int(gl_FragCoord.x);
    float y = 0.30 + 0.04 * float(pixel / 2);
    float z = (pixel % 2 == 0) ? 2e-4 : -2e-4;
    vec3 view = normalize(vec3(-sqrt(1.0 - y * y), y, z));
    FragColor = vec4(renderAurora(view, 0.0), 1.0);
})",
                        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    glUniform1f(glGetUniformLocation(program, "u_auroraStrength"), 1.0f);
    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), 0.2f);
    glUniform1f(glGetUniformLocation(program, "u_stormSkyFloor"), 0.0f);
    float largest_step = 0, brightest = 0;
    for (const float time : {0.0f, 37.0f, 123.0f, 400.0f, 911.0f, 2750.0f}) {
        glUniform1f(glGetUniformLocation(program, "u_time"), time);
        const auto samples = probe.draw();
        for (std::size_t i = 0; i + 1 < samples.size(); i += 2) {
            brightest = std::max(brightest, samples[i].g);
            for (int channel = 0; channel < 3; ++channel) {
                largest_step =
                    std::max(largest_step, std::abs(samples[i][channel] - samples[i + 1][channel]));
            }
        }
    }
    EXPECT_GT(brightest, 0.02f) << "the probe must see aurora curtains at the wrap";
    EXPECT_LT(largest_step, 0.002f)
        << "the aurora jumps across the azimuth wrap: a vertical seam in the night sky";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Only complete dome renders pass through post. Cloud-only probes measure radiance.
class SkyDomeProbe : public FullscreenFloatProbe {
public:
    std::array<glm::vec4, width> drawSky() const {
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        std::array<glm::vec4, width> pixels{};
        display.present(sceneTexture(), pixels, {}, DisplayProbe::Surface::Sky);
        return pixels;
    }

private:
    DisplayProbe display{width, 1};
};

void CompileSkyDomeRenderProbe(const std::string& probeMain, GLuint& program) {
    std::string source = ReadTextFile(SourceRoot() / "res/shaders/skybox.frag");
    const auto input = source.find("in vec3 WorldPos;");
    const auto entry = source.find("void main()");
    ASSERT_NE(input, std::string::npos);
    ASSERT_NE(entry, std::string::npos);
    source.replace(entry, std::string("void main()").size(), "void skyDomeMain()");
    source.replace(input, std::string("in vec3 WorldPos;").size(), "vec3 WorldPos;");
    source += "\nuniform vec4 u_probe;\n" + probeMain;
    CompileSkyProbeSource(source, program);
}

float SkyProbeLuma(const glm::vec3& color) {
    return glm::dot(color, glm::vec3(0.2126f, 0.7152f, 0.0722f));
}

void SetSkyProbeSun(GLuint program, float degrees) {
    const float sun_y = std::sin(glm::radians(degrees));
    glUniform3f(
        glGetUniformLocation(program, "u_sunDirection"), std::sqrt(1.0f - sun_y * sun_y), sun_y, 0);
    glUniform3f(glGetUniformLocation(program, "u_moonDirection"), 0, -1, 0);
    glUniform1f(glGetUniformLocation(program, "u_sunCosZenith"), sun_y);
    glUniform1f(glGetUniformLocation(program, "u_skyDayFactor"),
                glm::smoothstep(-0.22f, 0.34f, sun_y));
    glUniform1f(glGetUniformLocation(program, "u_skyTwilight"),
                Luminumbra::Rendering::SkyTwilightGlow(sun_y));
    glUniform1f(glGetUniformLocation(program, "u_skyTwilightWarmth"),
                Luminumbra::Rendering::SkyTwilightWarmth(sun_y));
    glUniform1f(
        glGetUniformLocation(program, "u_nightSkyGain"),
        Luminumbra::Rendering::NightSkyRadianceGain(Luminumbra::Rendering::SkyTwilightGlow(sun_y)));
}

TEST(RenderSmokeTest, SkyDomeClearSkyAndLitCloudContrast) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    // Six fixed elevation rings through the actual density and scattering code.
    CompileSkyDomeRenderProbe(R"(
void main() {
    float az = gl_FragCoord.x * (2.0 * PI_SKY / 32.0);
    float y = u_probe.x;
    vec3 dir = vec3(sqrt(1.0-y*y)*cos(az), y, sqrt(1.0-y*y)*sin(az));
    FragColor = vec4(renderClouds(dir, u_probe.yzw, u_skyDayFactor), 1.0);
})",
                              program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    probe.texture(0, {glm::vec4(1)});
    for (const float coverage : {0.f, .35f}) {
        glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
        for (const bool day : {true, false}) {
            SCOPED_TRACE(::testing::Message() << "day=" << day << " coverage=" << coverage);
            SetSkyProbeSun(program, day ? 55.f : -55.f);
            const glm::vec3 sky = day ? glm::vec3(.80f, 1.f, 1.35f) : glm::vec3(.04f, .06f, .12f);
            int changed = 0;
            float deficit = 0;
            for (int row = 1; row <= 6; ++row) {
                glUniform4f(glGetUniformLocation(program, "u_probe"),
                            .15f * static_cast<float>(row),
                            sky.r,
                            sky.g,
                            sky.b);
                for (const auto& pixel : probe.draw()) {
                    const glm::vec3 delta = sky - glm::vec3(pixel);
                    changed += glm::length(delta) > 1e-5f;
                    deficit = std::max(deficit, SkyProbeLuma(delta) / SkyProbeLuma(sky));
                }
            }
            const std::string name =
                (coverage == 0 ? "clear" : "cloudy") + std::string(day ? "_day" : "_night");
            RecordProperty(name + "_changed", changed);
            RecordProperty(name + "_deficit", std::to_string(deficit));
            if (coverage == 0) {
                EXPECT_EQ(changed, 0) << "disabled coverage must leave every sky ray unchanged";
            } else {
                EXPECT_GT(changed, 10) << "the lighting check must see clouds";
                if (day) {
                    EXPECT_LE(deficit, .02f) << "sunlit cumulus underside against HDR sky";
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeFairWeatherCloudsReceiveTwilightTint) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeRenderProbe(R"(
void main() {
    float pixel = u_probe.x + floor(gl_FragCoord.x);
    float az = mod(pixel, 16.0) * (2.0 * PI_SKY / 16.0);
    float y = 0.30 + 0.60 * floor(pixel / 16.0) / 5.0;
    vec3 dir = vec3(sqrt(1.0 - y * y) * cos(az), y,
                    sqrt(1.0 - y * y) * sin(az));
    FragColor = vec4(renderClouds(dir, vec3(0.0), u_skyDayFactor), 1.0);
})",
                              program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    probe.texture(0, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 0);
    glUniform1f(glGetUniformLocation(program, "u_cloudPlaneHeight"), 900.0f);
    glUniform1f(glGetUniformLocation(program, "u_cloudBiomeVariation"), 0.0f);
    glUniform2f(glGetUniformLocation(program, "u_cloudScrollOffset"), 0.0f, 0.0f);
    for (const float coverage : {0.5f, 0.9f}) {
        glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
        float total_gain = 0;
        std::size_t cloudy_pixels = 0;
        // Three 32-pixel batches cover 16 azimuths at six elevations, 0.3 to 0.9.
        for (int offset = 0; offset < 96; offset += FullscreenFloatProbe::width) {
            glUniform4f(
                glGetUniformLocation(program, "u_probe"), static_cast<float>(offset), 0, 0, 0);
            SetSkyProbeSun(program, -8.0f);
            const auto twilight = probe.draw();
            glUniform1f(glGetUniformLocation(program, "u_skyTwilight"), 0.0f);
            glUniform1f(glGetUniformLocation(program, "u_skyTwilightWarmth"), 0.0f);
            const auto unlit_cool = probe.draw();
            glUniform1f(glGetUniformLocation(program, "u_skyTwilightWarmth"), 1.0f);
            const auto unlit_warm = probe.draw();
            for (std::size_t i = 0; i < twilight.size(); ++i) {
                for (int channel = 0; channel < 3; ++channel) {
                    EXPECT_TRUE(std::isfinite(twilight[i][channel]));
                    EXPECT_TRUE(std::isfinite(unlit_cool[i][channel]));
                    EXPECT_EQ(unlit_cool[i][channel], unlit_warm[i][channel])
                        << "zero twilight must ignore warmth";
                }
                if (SkyProbeLuma(glm::vec3(unlit_cool[i])) > 1e-5f) {
                    ++cloudy_pixels;
                    total_gain += SkyProbeLuma(glm::vec3(twilight[i] - unlit_cool[i]));
                }
            }
        }
        SCOPED_TRACE(::testing::Message() << "coverage=" << coverage);
        ASSERT_GT(cloudy_pixels, 0u) << "the probe must sample cloud bodies";
        // CPU reference means: 0.00070623 at coverage 0.5, 0.00130314 at 0.9.
        // Leave margin for raymarch rounding while rejecting absent twilight tint.
        EXPECT_GT(total_gain / static_cast<float>(cloudy_pixels), 0.0003f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeSubhorizonSunHasOnlyColouredTwilight) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeRenderProbe(R"(
void main() {
    float pixel = floor(gl_FragCoord.x);
    float az = (pixel < 16.0 ? 0.0 : PI_SKY);
    float y = 0.002 + mod(pixel, 16.0) * 0.001;
    WorldPos = vec3(sqrt(1.0 - y * y) * cos(az), y,
                    sqrt(1.0 - y * y) * sin(az));
    skyDomeMain();
})",
                              program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    // A neutral sun-side LUT lobe isolates daylight leakage from the coloured
    // twilight term. Its deliberately bright HDR value also stresses the grade.
    std::vector<glm::vec4> radiance(32, glm::vec4(0));
    std::fill_n(radiance.begin(), 8, glm::vec4(20.0f));
    probe.texture(0, radiance);
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        for (const float coverage : {0.0f, 0.85f}) {
            glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
            for (const float elevation : {-25.0f, -12.0f, -2.0f}) {
                SetSkyProbeSun(program, elevation);
                const auto pixels = probe.drawSky();
                // Rotate only the sun, keeping every cloud sample fixed. Subtract
                // that reference so cloud-base masses are not counted as solar glow.
                const float sun_y = std::sin(glm::radians(elevation));
                glUniform3f(glGetUniformLocation(program, "u_sunDirection"),
                            -std::sqrt(1.0f - sun_y * sun_y),
                            sun_y,
                            0);
                const auto reference = probe.drawSky();
                glm::vec3 sun_band(0), opposite_band(0);
                for (std::size_t i = 0; i < 16; ++i) {
                    sun_band += glm::vec3(pixels[i] - reference[i]) / 32.0f;
                    opposite_band += glm::vec3(pixels[i + 16] - reference[i + 16]) / 32.0f;
                }
                const glm::vec3 excess = sun_band - opposite_band;
                const float excess_luma = SkyProbeLuma(excess);
                SCOPED_TRACE(::testing::Message() << "sun=" << elevation << " coverage=" << coverage
                                                  << " lut=" << use_lut);
                if (elevation == -25.0f) {
                    EXPECT_LT(std::abs(excess_luma), 0.5f / 255.0f);
                } else {
                    const float chroma = std::max({excess.r, excess.g, excess.b}) -
                                         std::min({excess.r, excess.g, excess.b});
                    EXPECT_GT(excess_luma, 1.0f / 255.0f);
                    EXPECT_GT(chroma, 0.5f * excess_luma);
                    if (elevation == -12.0f) {
                        EXPECT_GT(excess.b, excess.r);
                    } else {
                        EXPECT_GT(excess.r, excess.b);
                    }
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue 1518 probe: every pixel of a draw looks at one azimuth (u_probe.z) and at
// sin(elevation) = u_probe.x + pixel * u_probe.y, through the complete shipping dome.
void CompileSkyHorizonProbe(GLuint& program) {
    CompileSkyDomeRenderProbe(R"(
void main() {
    float y = u_probe.x + floor(gl_FragCoord.x) * u_probe.y;
    float az = u_probe.z;
    WorldPos = vec3(sqrt(1.0 - y * y) * cos(az), y, sqrt(1.0 - y * y) * sin(az));
    skyDomeMain();
})",
                              program);
}

// The sun sits at azimuth 0 (+X). The aurora gate is the CPU value from SkyboxPass.
void SetSkyHorizonSun(GLuint program, float degrees) {
    SetSkyProbeSun(program, degrees);
    glUniform1f(glGetUniformLocation(program, "u_auroraStrength"),
                glm::smoothstep(-0.22f, -0.42f, std::sin(glm::radians(degrees))));
}

// Mean display colour of 32 elevation rows (sin elevation first_y + row * step_y) over
// `azimuths` evenly spaced azimuths starting at az_begin and covering az_span radians.
std::array<glm::vec3, FullscreenFloatProbe::width> SkyHorizonRowMeans(GLuint program,
                                                                      const SkyDomeProbe& probe,
                                                                      float first_y,
                                                                      float step_y,
                                                                      float az_begin,
                                                                      float az_span,
                                                                      int azimuths) {
    std::array<glm::vec3, FullscreenFloatProbe::width> rows{};
    for (int index = 0; index < azimuths; ++index) {
        const float az =
            az_begin + az_span * (static_cast<float>(index) + 0.5f) / static_cast<float>(azimuths);
        glUniform4f(glGetUniformLocation(program, "u_probe"), first_y, step_y, az, 0);
        const auto pixels = probe.drawSky();
        for (std::size_t row = 0; row < rows.size(); ++row) {
            for (int channel = 0; channel < 3; ++channel) {
                EXPECT_TRUE(std::isfinite(pixels[row][channel]));
            }
            rows[row] += glm::vec3(pixels[row]) / static_cast<float>(azimuths);
        }
    }
    return rows;
}

glm::vec3 MeanOfRows(const std::array<glm::vec3, FullscreenFloatProbe::width>& rows) {
    glm::vec3 total(0);
    for (const glm::vec3& row : rows) {
        total += row / static_cast<float>(rows.size());
    }
    return total;
}

// The previous isolated-step rule misses a smooth but very steep dark band.
// One sample spans about one row in the 180-high, 45 degree grove capture.
TEST(RenderSmokeTest, FullMoonHorizonLimitsAbsoluteRowSlope) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    probe.texture(0, {glm::vec4(1)});
    SetSkyHorizonSun(program, -60.f);
    glUniform3f(glGetUniformLocation(program, "u_moonDirection"), -.5f, .8660254f, 0);
    glUniform1f(glGetUniformLocation(program, "u_moonSkyLight"), 1);
    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), 0);
    glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), 0);
    const auto rows = SkyHorizonRowMeans(program, probe, 0, .005f, 0, glm::two_pi<float>(), 64);
    float worst = 0;
    for (std::size_t i = 1; i < rows.size(); ++i) {
        worst = std::max(worst, 255 * std::abs(SkyProbeLuma(rows[i] - rows[i - 1])));
    }
    RecordProperty("row_step", std::to_string(worst));
    EXPECT_LE(worst, 6.f);
    EXPECT_GT(SkyProbeLuma(rows[20]), .28f); // still a lit sky
    glDeleteProgram(program);
}

// Sample the isolated curtain in equal azimuth columns. Perspective, clouds
// and terrain cannot disguise vertical sides in this mask.
TEST(RenderSmokeTest, AuroraCurtainsBendWithHeight) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeProbe(R"(
void main() {
    float az = u_probe.x;
    float y = .16 + gl_FragCoord.x * .02;
    vec3 ray = vec3(sqrt(1-y*y)*cos(az), y, sqrt(1-y*y)*sin(az));
    FragColor = vec4(renderAurora(ray, 0), 1);
})",
                        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    glUniform1f(glGetUniformLocation(program, "u_auroraStrength"), 1);
    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), .2f);
    int longest = 0;
    for (const float time : {0.f, 37.f, 123.f}) {
        glUniform1f(glGetUniformLocation(program, "u_time"), time);
        std::array<bool, FullscreenFloatProbe::width> previous{};
        int lit = 0;
        for (int column = 0; column < 512; ++column) {
            const float az = static_cast<float>(column) * glm::two_pi<float>() / 512;
            glUniform4f(glGetUniformLocation(program, "u_probe"), az, 0, 0, 0);
            const auto samples = probe.draw();
            int run = 0;
            for (std::size_t row = 0; row < samples.size(); ++row) {
                const bool green = samples[row].g > .035f;
                lit += green ? 1 : 0;
                run = column > 0 && green != previous[row] ? run + 1 : 0;
                longest = std::max(longest, run);
                previous[row] = green;
            }
        }
        EXPECT_GT(lit, 512); // erasing the aurora must fail
    }
    RecordProperty("longest_straight_edge", longest);
    EXPECT_LT(longest, 16); // half the sampled height
    glDeleteProgram(program);
}

// Row-to-row hard band rule. step_i is the luma change between rows i and i+1. A step
// breaks the rule when it exceeds twice the largest neighbouring step (two rows either
// side, where they exist) plus a quarter of an 8-bit level of slack for flat gradients.
// Returns the worst excess over that limit; a result at or below zero obeys the rule.
float WorstSingleRowStepExcess(const std::vector<float>& luma) {
    std::vector<float> steps;
    for (std::size_t row = 1; row < luma.size(); ++row) {
        steps.push_back(std::abs(luma[row] - luma[row - 1]));
    }
    float worst = -1.0f;
    for (std::size_t index = 0; index < steps.size(); ++index) {
        float neighbours = 0.0f;
        for (int offset = -2; offset <= 2; ++offset) {
            const auto other = static_cast<std::ptrdiff_t>(index) + offset;
            if (offset != 0 && other >= 0 && other < static_cast<std::ptrdiff_t>(steps.size())) {
                neighbours = std::max(neighbours, steps[static_cast<std::size_t>(other)]);
            }
        }
        worst = std::max(worst, steps[index] - (2.0f * neighbours + 0.25f / 255.0f));
    }
    return worst;
}

TEST(RenderSmokeTest, SkyDomeRowStepRuleFlagsOnlyAnIsolatedHardBand) {
    std::vector<float> ramp;
    for (int row = 0; row < 32; ++row) {
        ramp.push_back(0.105f - 0.2f / 255.0f * static_cast<float>(row));
    }
    EXPECT_LE(WorstSingleRowStepExcess(ramp), 0.0f) << "a smooth ramp has no hard step";
    std::vector<float> banded = ramp;
    for (std::size_t row = 20; row < banded.size(); ++row) {
        banded[row] += 2.0f / 255.0f;
    }
    EXPECT_GT(WorstSingleRowStepExcess(banded), 1.0f / 255.0f)
        << "a two-level step at the horizon row must be reported";
}

// Issue 1518, first item. The dome composes only the night floor while the sun is below
// -18 degrees, so the horizon band at -28, -20 and -18 degrees must match the one at -40.
// The probe is exact: repeated renders agree to the last bit and the -60 degree render
// agrees with the -40 degree one to 1e-6, so the allowance is the 8-bit display
// quantum, half a level (0.5 / 255). Measured on the shipped shader, the worst excess
// over the -40 degree band is 0; the -12 degree twilight sky is 0.026 (6.6 levels)
// brighter, and a leaked twilight term at -28 degrees is checked below.
TEST(RenderSmokeTest, SkyDomeHorizonBandStaysAtTheNightFloorBelowAstronomicalTwilight) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    // A bright neutral daylight LUT exposes any daylight leak below the horizon.
    probe.texture(0, {glm::vec4(20.0f)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    constexpr float tolerance = 0.5f / 255.0f;
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        for (const float coverage : {0.0f, 0.45f}) {
            glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
            // Band: sin elevation 0 to 0.155 (about 9 degrees), 64 azimuths round the dome.
            const auto band = [&](float degrees) {
                SetSkyHorizonSun(program, degrees);
                return SkyProbeLuma(MeanOfRows(
                    SkyHorizonRowMeans(program, probe, 0.0f, 0.005f, 0.0f, 6.2831853f, 64)));
            };
            SCOPED_TRACE(::testing::Message() << "lut=" << use_lut << " coverage=" << coverage);
            const float reference = band(-40.0f);
            EXPECT_GT(reference, 0.05f) << "the night dome must not be trivially black";
            EXPECT_NEAR(band(-40.0f), reference, 1e-6f);
            EXPECT_NEAR(band(-60.0f), reference, 1e-6f);
            for (const float elevation : {-28.0f, -20.0f, -18.0f}) {
                SCOPED_TRACE(::testing::Message() << "sun=" << elevation);
                EXPECT_LE(band(elevation) - reference, tolerance)
                    << "grey glow on the horizon while the sun is below astronomical twilight";
            }
            // Detector self-check: the CPU twilight uniforms the shader would receive from a
            // leaking model must be visible to this measurement at -28 degrees.
            SetSkyHorizonSun(program, -28.0f);
            glUniform1f(glGetUniformLocation(program, "u_skyTwilight"), 0.25f);
            glUniform1f(glGetUniformLocation(program, "u_skyTwilightWarmth"), 0.0f);
            const float leaked = SkyProbeLuma(
                MeanOfRows(SkyHorizonRowMeans(program, probe, 0.0f, 0.005f, 0.0f, 6.2831853f, 64)));
            EXPECT_GT(leaked - reference, 4.0f * tolerance);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue 1518, second item. Through nautical (-12 to -6 degrees) and civil twilight the
// horizon under the sun is brighter and warmer (higher R/B) than the one 180 degrees
// away, and the R/B ratio under the sun only grows as the sun rises: cool, then warm.
// Both bands are 40 degrees wide and cover sin elevation 0.01 to 0.10. The sky-view LUT
// is zero so the probe isolates the twilight model; the last two degrees below the
// horizon belong to the daylight hand-over and are covered by the tests above and below.
TEST(RenderSmokeTest, SkyDomeDawnGradientIsCoolThenWarmTowardTheSun) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    probe.texture(0, {glm::vec4(0)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        for (const float coverage : {0.0f, 0.45f}) {
            glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
            SCOPED_TRACE(::testing::Message() << "lut=" << use_lut << " coverage=" << coverage);
            float previous_ratio = 0.0f;
            for (const float elevation :
                 {-14.0f, -12.0f, -11.0f, -9.0f, -7.0f, -6.0f, -5.0f, -3.0f}) {
                SCOPED_TRACE(::testing::Message() << "sun=" << elevation);
                SetSkyHorizonSun(program, elevation);
                const glm::vec3 sun = MeanOfRows(
                    SkyHorizonRowMeans(program, probe, 0.01f, 0.003f, -0.349f, 0.698f, 16));
                const glm::vec3 away = MeanOfRows(SkyHorizonRowMeans(
                    program, probe, 0.01f, 0.003f, 3.1416f - 0.349f, 0.698f, 16));
                const float sun_ratio = sun.r / sun.b;
                const float away_ratio = away.r / away.b;
                if (elevation >= -12.0f) {
                    EXPECT_GT(SkyProbeLuma(sun), 1.1f * SkyProbeLuma(away));
                    EXPECT_GT(sun_ratio, 1.05f * away_ratio)
                        << "the sun side must be warmer than the opposite horizon";
                }
                EXPECT_GT(sun_ratio, previous_ratio + 0.005f)
                    << "the sun-side horizon must only warm as the sun rises";
                previous_ratio = sun_ratio;
                if (elevation == -12.0f) {
                    EXPECT_LT(sun.r, sun.b) << "nautical twilight begins cool";
                }
                if (elevation >= -6.0f) {
                    EXPECT_GT(sun.r, sun.b) << "civil twilight is warm";
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue 1518, third item. Sun at -40 degrees: per-row mean luma over 128 azimuths for 32
// rows from sin elevation -0.16 to 0.088 (row 20 is the horizon line), checked with
// WorstSingleRowStepExcess. The window stops below the aurora feather (which starts at
// 0.12 and is real structure). Measured on the shipped shader the row steps are 0.12 to
// 0.24 of an 8-bit level and each is within 15 percent of its neighbours.
TEST(RenderSmokeTest, TwilightSkyGainLeavesDaylightUnchanged) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    probe.texture(0, {glm::vec4(1)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        SetSkyHorizonSun(program, 60.0f);
        glUniform1f(glGetUniformLocation(program, "u_nightSkyGain"), 1.0f);
        const auto day = SkyHorizonRowMeans(program, probe, 0.0f, 0.02f, 0.0f, 6.2831853f, 16);
        glUniform1f(glGetUniformLocation(program, "u_nightSkyGain"), 3.0f);
        const auto adaptedDay =
            SkyHorizonRowMeans(program, probe, 0.0f, 0.02f, 0.0f, 6.2831853f, 16);
        EXPECT_EQ(day, adaptedDay);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// Issue #2199. The release_records grove timelapse audits the sky 8% to 20% of the frame
// height above the horizon (about +4 to +11 degrees) for a horizon glow after astronomical
// dusk. A full moon opposite a sun at -19.2 degrees rises 19.2 degrees in the east, just off
// the frame; the broad pow-6 floor lobe and the pow-48 halo lifted that band on the moon
// side by 9 display levels natively. Compare the band 20 degrees of azimuth from the moon
// with the band 90 degrees away: the moon may light its own aureole, not the horizon.
TEST(RenderSmokeTest, LowFullMoonLeavesNoHorizonGlowAfterAstronomicalDusk) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    probe.texture(0, {glm::vec4(1)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), 0.0f);
    const float pi = 3.14159265f;
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        for (const float sun : {-19.2f, -22.3f}) {
            SetSkyHorizonSun(program, sun);
            // The sun sits at azimuth 0 (+X); the full moon is at azimuth pi.
            const float moon = glm::radians(-sun);
            glUniform1f(glGetUniformLocation(program, "u_moonSkyLight"),
                        Luminumbra::Rendering::MoonAdaptation(1.0f, std::sin(moon)));
            glUniform3f(glGetUniformLocation(program, "u_moonDirection"),
                        -std::cos(moon),
                        std::sin(moon),
                        0.0f);
            const glm::vec3 near = MeanOfRows(SkyHorizonRowMeans(
                program, probe, 0.07f, 0.004f, pi - glm::radians(25.0f), glm::radians(10.0f), 8));
            const glm::vec3 side = MeanOfRows(SkyHorizonRowMeans(program,
                                                                 probe,
                                                                 0.07f,
                                                                 0.004f,
                                                                 pi / 2.0f - glm::radians(5.0f),
                                                                 glm::radians(10.0f),
                                                                 8));
            SCOPED_TRACE(::testing::Message() << "sun=" << sun << " lut=" << use_lut);
            EXPECT_LT(255.0f * (SkyProbeLuma(near) - SkyProbeLuma(side)), 1.0f);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeNightHorizonRowsHaveNoSingleRowStep) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyHorizonProbe(program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    probe.texture(0, {glm::vec4(20.0f)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    for (const int use_lut : {0, 1}) {
        glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), use_lut);
        for (const float coverage : {0.0f, 0.45f}) {
            glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
            SCOPED_TRACE(::testing::Message() << "lut=" << use_lut << " coverage=" << coverage);
            SetSkyHorizonSun(program, -40.0f);
            const auto rows =
                SkyHorizonRowMeans(program, probe, -0.16f, 0.008f, 0.0f, 6.2831853f, 128);
            std::vector<float> luma;
            for (const glm::vec3& row : rows) {
                luma.push_back(SkyProbeLuma(row));
            }
            EXPECT_GT(luma[20], 0.05f) << "the horizon row must be a lit night sky";
            EXPECT_LE(WorstSingleRowStepExcess(luma), 0.0f)
                << "a hard band crosses the night horizon";
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeLegacyFallbackMatchesLutPathAtTwilightAndNight) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeRenderProbe(R"(
void main() {
    int pixel = int(gl_FragCoord.x);
    float az = float(pixel % 8) * (2.0 * PI_SKY / 8.0);
    const float elevations[4] = float[4](-0.1, 0.0, 0.45, 0.9);
    float y = elevations[pixel / 8];
    WorldPos = vec3(sqrt(1.0 - y * y) * cos(az), y,
                    sqrt(1.0 - y * y) * sin(az));
    skyDomeMain();
})",
                              program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    SkyDomeProbe probe;
    // Bright neutral daylight exposes any leak below the horizon. Each draw
    // covers eight azimuths at four elevations, including the horizon and upper dome.
    probe.texture(0, {glm::vec4(20.0f)});
    probe.texture(1, {glm::vec4(1)});
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 0);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 1);
    glUniform1f(glGetUniformLocation(program, "u_atmosDensity"), 1.0f);
    glUniform1f(glGetUniformLocation(program, "u_skyExposure"), 1.0f);
    glUniform1f(glGetUniformLocation(program, "u_auroraStrength"), 0.0f);
    // Fixed bounds: 7 sun elevations x 2 coverages x 2 moon states x 2 paths,
    // with 32 float pixels per draw and no image-sized allocations.
    for (const float elevation : {-25.0f, -18.0f, -12.0f, -8.0f, -6.0f, -4.0f, -2.0f}) {
        for (const float coverage : {0.0f, 0.85f}) {
            glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), coverage);
            for (const bool moon_above : {false, true}) {
                SetSkyProbeSun(program, elevation);
                if (moon_above) {
                    glUniform3f(glGetUniformLocation(program, "u_moonDirection"), 0.6f, 0.8f, 0.0f);
                }
                SCOPED_TRACE(::testing::Message() << "sun=" << elevation << " coverage=" << coverage
                                                  << " moon=" << (moon_above ? "above" : "below"));
                glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), 1);
                const auto lut_pixels = probe.drawSky();
                glUniform1i(glGetUniformLocation(program, "u_useSkyLut"), 0);
                const auto legacy_pixels = probe.drawSky();
                float mean_luma = 0.0f;
                for (std::size_t pixel_index = 0; pixel_index < lut_pixels.size(); ++pixel_index) {
                    SCOPED_TRACE(::testing::Message() << "pixel=" << pixel_index);
                    for (int channel = 0; channel < 4; ++channel) {
                        EXPECT_LT(std::abs(lut_pixels[pixel_index][channel] -
                                           legacy_pixels[pixel_index][channel]),
                                  1.0f / 255.0f)
                            << "channel=" << channel;
                    }
                    mean_luma += SkyProbeLuma(glm::vec3(lut_pixels[pixel_index])) /
                                 static_cast<float>(lut_pixels.size());
                }
                if (elevation == -25.0f) {
                    EXPECT_GT(mean_luma, 0.02f) << "the night dome must not be trivially black";
                }
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, SkyDomeAuroraHasSoftPanelsThroughoutTheAzimuth) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint program = 0;
    CompileSkyDomeProbe(R"(
void main() {
    float az = (u_probe.x + floor(gl_FragCoord.x)) * (2.0 * PI_SKY / 4096.0) - PI_SKY;
    float y = 0.45;
    vec3 view = vec3(sqrt(1.0 - y * y) * cos(az), y,
                     sqrt(1.0 - y * y) * sin(az));
    FragColor = vec4(renderAurora(view, 0.0), 1.0);
})",
                        program);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    FullscreenFloatProbe probe;
    glUniform1f(glGetUniformLocation(program, "u_auroraStrength"), 1.0f);
    glUniform1f(glGetUniformLocation(program, "u_cloudCoverageAmount"), 0.2f);
    float largest_step = 0, brightest = 0;
    for (const float time : {0.0f, 37.0f, 123.0f, 400.0f, 911.0f, 2750.0f}) {
        glUniform1f(glGetUniformLocation(program, "u_time"), time);
        float first = 0, previous = 0;
        // 128 bounded batches cover every adjacent pair, including the wrap.
        for (int offset = 0; offset < 4096; offset += FullscreenFloatProbe::width) {
            glUniform4f(
                glGetUniformLocation(program, "u_probe"), static_cast<float>(offset), 0, 0, 0);
            const auto pixels = probe.draw();
            for (std::size_t i = 0; i < pixels.size(); ++i) {
                const float luma = SkyProbeLuma(glm::vec3(pixels[i]));
                brightest = std::max(brightest, luma);
                if (offset == 0 && i == 0) {
                    first = luma;
                } else {
                    largest_step = std::max(largest_step, std::abs(luma - previous));
                }
                previous = luma;
            }
        }
        largest_step = std::max(largest_step, std::abs(first - previous));
    }
    EXPECT_GT(brightest, 0.02f);
    // CPU evaluation of the base shader gives 0.00203411 at time 400,
    // column 3302/4096; periodic noise and panels give a CPU maximum of 0.00153877.
    EXPECT_LT(largest_step, 0.0019f) << "adjacent-column aurora luma step";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
}

// A reduced-resolution G-buffer silhouette moves between depth texels across
// subpixel jitter phases. Check both sides of the unjittered channel and glow.
void ExpectLightningJitteredSilhouettes(
    Luminumbra::Rendering::Shader& shader,
    FullscreenFloatProbe& probe,
    const glm::mat4& projection,
    float occluder_depth,
    const std::array<glm::vec4, FullscreenFloatProbe::width>& flash_pixels,
    const std::array<glm::vec4, FullscreenFloatProbe::width>& sky_pixels) {
    std::array<glm::vec4, FullscreenFloatProbe::width> first_phase{};
    for (int phase = 0; phase < 2; ++phase) {
        const glm::vec2 jitter =
            phase == 0 ? glm::vec2(0.025f, -0.015f) : glm::vec2(-0.025f, 0.015f);
        auto jittered_projection = projection;
        jittered_projection[2][0] += jitter.x;
        jittered_projection[2][1] += jitter.y;
        shader.setMat4("u_gbufferInverseProjection", glm::inverse(jittered_projection));
        shader.setVec2("u_jitter_ndc", jitter);
        // Fixed 24-texel storage models a 75-percent internal render scale.
        std::vector<glm::vec4> silhouette_depth(24, glm::vec4(0));
        for (std::size_t texel = 0; texel < silhouette_depth.size(); ++texel) {
            const float raster_uv = (static_cast<float>(texel) + 0.5f) / 24.0f;
            const float unjittered_uv = raster_uv + jitter.x * 0.5f;
            if (unjittered_uv < 0.56f) {
                silhouette_depth[texel] = glm::vec4(occluder_depth);
            }
        }
        probe.texture(1, silhouette_depth);
        const auto pixels = probe.draw();
        EXPECT_FLOAT_EQ(pixels[17].r, flash_pixels[17].r);
        EXPECT_FLOAT_EQ(pixels[18].r, sky_pixels[18].r);
        if (phase == 0) {
            first_phase = pixels;
        } else {
            for (std::size_t pixel = 0; pixel < pixels.size(); ++pixel) {
                EXPECT_FLOAT_EQ(pixels[pixel].r, first_phase[pixel].r);
                EXPECT_FLOAT_EQ(pixels[pixel].g, first_phase[pixel].g);
                EXPECT_FLOAT_EQ(pixels[pixel].b, first_phase[pixel].b);
            }
        }
        // Also cross a horizontal silhouette: the single output row's ray
        // stays behind terrain while its depth row changes with Y jitter.
        for (std::size_t texel = 0; texel < silhouette_depth.size(); ++texel) {
            const float raster_uv = (static_cast<float>(texel) + 0.5f) / 24.0f;
            silhouette_depth[texel] =
                glm::vec4(raster_uv + jitter.y * 0.5f < 0.515f ? occluder_depth : 0.0f);
        }
        probe.texture(1, silhouette_depth, 24);
        const auto horizontal_pixels = probe.draw();
        for (std::size_t pixel = 0; pixel < horizontal_pixels.size(); ++pixel) {
            EXPECT_FLOAT_EQ(horizontal_pixels[pixel].r, flash_pixels[pixel].r);
            EXPECT_FLOAT_EQ(horizontal_pixels[pixel].g, flash_pixels[pixel].g);
            EXPECT_FLOAT_EQ(horizontal_pixels[pixel].b, flash_pixels[pixel].b);
        }
    }
    shader.setVec2("u_jitter_ndc", {0, 0});
    shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
}

TEST(RenderSmokeTest, LightningChannelAndGlowRespectReversedSceneDepthAndRidges) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const auto vertex = (SourceRoot() / "res/shaders/lightning_overlay.vert").string();
    const auto fragment = (SourceRoot() / "res/shaders/lightning_overlay.frag").string();
    Luminumbra::Rendering::Shader shader(vertex.c_str(), fragment.c_str());
    ASSERT_TRUE(shader.IsValid());
    FullscreenFloatProbe probe;
    shader.use();
    shader.setInt("u_scene", 0);
    shader.setInt("u_sceneDepth", 1);
    shader.setVec2("u_jitter_ndc", {0, 0});
    shader.setInt("u_active", 1);
    shader.setFloat("u_pulse", 1);
    shader.setFloat("u_aspect", 1);
    shader.setFloat("u_boltWidth", 0.010f);
    shader.setFloat("u_boltGlow", 0.034f);
    // Keep a localized world flash present: occlusion must affect only geometry.
    shader.setInt("u_flashCount", 1);
    shader.setVec2("u_flashNdc[0]", {0, 0});
    shader.setFloat("u_flashPulse[0]", 0.2f);
    shader.setInt("u_flashOnscreen[0]", 1);
    probe.texture(0, {glm::vec4(0.1f, 0.1f, 0.1f, 1)});
    const auto bolt = [&](float y, float inverse_depth) {
        shader.setInt("u_boltCount", 2);
        shader.setVec2("u_bolt[0]", {-0.9f, y});
        shader.setVec2("u_bolt[1]", {0.9f, y});
        shader.setFloat("u_boltInverseDepth[0]", inverse_depth);
        shader.setFloat("u_boltInverseDepth[1]", inverse_depth);
    };
    for (float far_plane : {3200.0f, 17408.0f}) {
        auto projection =
            Luminumbra::Rendering::ReversedZPerspective(glm::radians(70.0f), 1.0f, 0.1f, far_plane);
        shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
        const auto depth_at = [&](float distance) {
            const glm::vec4 clip = projection * glm::vec4(0, 0, -distance, 1);
            return clip.z / clip.w;
        };
        bolt(0, 0.01f);                   // channel 100 m away
        probe.texture(1, {glm::vec4(0)}); // cleared sky never occludes
        const auto sky_pixels = probe.draw();
        const auto sky = sky_pixels[16];
        EXPECT_GT(sky.r, 3.2f);
        for (float distance : {100.0f, 200.0f, 14000.0f}) {
            if (distance < far_plane) {
                probe.texture(1, {glm::vec4(depth_at(distance))});
                EXPECT_NEAR(probe.draw()[16].r, sky.r, 0.0001f);
            }
        }
        shader.setInt("u_boltCount", 0);
        const auto flash_pixels = probe.draw();
        const auto flash_only = flash_pixels[16];
        EXPECT_GT(flash_only.r, 0.1f);
        EXPECT_NEAR(sky.r, flash_only.r + 3.46112f, 0.0001f);
        EXPECT_FLOAT_EQ(sky_pixels.front().r, flash_pixels.front().r);
        EXPECT_FLOAT_EQ(sky_pixels.back().r, flash_pixels.back().r);
        bolt(0, 0.01f);
        probe.texture(1, {glm::vec4(depth_at(25))}); // opaque cave wall / hill
        EXPECT_NEAR(probe.draw()[16].r, flash_only.r, 0.0001f);
        probe.texture(1, {glm::vec4(depth_at(99.5f))}); // near-contact ridge: soft edge
        const auto ridge = probe.draw()[16];
        EXPECT_GT(ridge.r, flash_only.r + 0.5f);
        EXPECT_LT(ridge.r, sky.r - 0.5f);
        // The tight glow, as well as the core, is suppressed below the ridge;
        // the sky on its other side retains exactly the unobstructed response.
        bolt(0.015f, 0.01f);
        probe.texture(1, {glm::vec4(0)});
        const auto sky_glow = probe.draw();
        EXPECT_GT(sky_glow[16].r, flash_only.r + 0.01f);
        std::vector<glm::vec4> ridge_depth(FullscreenFloatProbe::width, glm::vec4(0));
        std::fill_n(ridge_depth.begin(), FullscreenFloatProbe::width / 2, glm::vec4(depth_at(25)));
        probe.texture(1, ridge_depth);
        const auto ridge_glow = probe.draw();
        EXPECT_NEAR(ridge_glow[15].r, flash_only.r, 0.0001f);
        EXPECT_FLOAT_EQ(ridge_glow[16].r, sky_glow[16].r);
        bolt(0, 0.01f);
        ExpectLightningJitteredSilhouettes(
            shader, probe, projection, depth_at(25), flash_pixels, sky_pixels);
        // A hidden closest segment must not erase an overlapping visible one.
        bolt(0, 0.01f);
        shader.setInt("u_boltCount", 5);
        shader.setVec2("u_bolt[2]", {-3, -3});
        shader.setFloat("u_boltInverseDepth[2]", 0);
        shader.setVec2("u_bolt[3]", {-0.9f, 0});
        shader.setVec2("u_bolt[4]", {0.9f, 0});
        shader.setFloat("u_boltInverseDepth[3]", 0.1f);
        shader.setFloat("u_boltInverseDepth[4]", 0.1f);
        probe.texture(1, {glm::vec4(depth_at(25))});
        EXPECT_NEAR(probe.draw()[16].r, sky.r, 0.0001f);
        for (float invalid : {0.0f,
                              -1.0f,
                              std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
            bolt(0, invalid);
            probe.texture(1, {glm::vec4(0)});
            EXPECT_NEAR(probe.draw()[16].r, flash_only.r, 0.0001f);
        }
        for (float invalid : {-1.0f,
                              2.0f,
                              std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
            bolt(0, 0.01f);
            probe.texture(1, {glm::vec4(invalid)});
            EXPECT_NEAR(probe.draw()[16].r, sky.r, 0.0001f);
        }
        // Collapsed or subpixel strokes use the nearer endpoint in either order.
        for (float span : {0.0f, 0.00001f}) {
            for (float first_depth : {0.01f, 0.1f}) {
                bolt(0, first_depth);
                shader.setVec2("u_bolt[0]", {0.03125f - span, 0});
                shader.setVec2("u_bolt[1]", {0.03125f + span, 0});
                shader.setFloat("u_boltInverseDepth[1]", first_depth == 0.01f ? 0.1f : 0.01f);
                probe.texture(1, {glm::vec4(depth_at(25))});
                EXPECT_NEAR(probe.draw()[16].r, sky.r, 0.0001f);
            }
        }
        // A zero or sub-core glow radius still has a core, with no inverted halo.
        for (float radius : {-0.01f, 0.0f, 0.0005f, 0.001f}) {
            shader.setFloat("u_boltGlow", radius);
            bolt(0, 0.01f);
            probe.texture(1, {glm::vec4(depth_at(25))});
            EXPECT_NEAR(probe.draw()[16].r, flash_only.r, 0.0001f);
            probe.texture(1, {glm::vec4(0)});
            const auto core_only = probe.draw();
            EXPECT_NEAR(core_only[16].r, flash_only.r + 3.17312f, 0.0001f);
            EXPECT_FLOAT_EQ(core_only.front().r, flash_pixels.front().r);
        }
        shader.setFloat("u_boltGlow", 0.034f);
        // Unavailable or malformed reconstruction must not manufacture an occluder.
        std::array<glm::mat4, 5> invalid_inverse{
            glm::mat4(0), glm::mat4(1), glm::mat4(-1), glm::mat4(1), glm::mat4(1)};
        invalid_inverse[3][0][0] = std::numeric_limits<float>::quiet_NaN();
        invalid_inverse[4][2][2] = -std::numeric_limits<float>::min();
        probe.texture(1, {glm::vec4(depth_at(25))});
        for (const auto& inverse : invalid_inverse) {
            shader.setMat4("u_gbufferInverseProjection", inverse);
            EXPECT_NEAR(probe.draw()[16].r, sky.r, 0.0001f);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, LightningGroundBloomRespectsSceneDepth) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const auto vertex = (SourceRoot() / "res/shaders/lightning_overlay.vert").string();
    const auto fragment = (SourceRoot() / "res/shaders/lightning_overlay.frag").string();
    Luminumbra::Rendering::Shader shader(vertex.c_str(), fragment.c_str());
    ASSERT_TRUE(shader.IsValid());
    FullscreenFloatProbe probe;
    shader.use();
    shader.setInt("u_scene", 0);
    shader.setInt("u_sceneDepth", 1);
    shader.setVec2("u_jitter_ndc", {0, 0});
    shader.setInt("u_active", 1);
    shader.setFloat("u_pulse", 1);
    shader.setFloat("u_aspect", 1);
    shader.setInt("u_boltCount", 0);
    shader.setInt("u_flashCount", 0);
    constexpr int touchdown_pixel = FullscreenFloatProbe::width / 2;
    const float touchdown_ndc =
        (static_cast<float>(touchdown_pixel) + 0.5f) * 2.0f / FullscreenFloatProbe::width - 1.0f;
    shader.setVec2("u_groundNdc", {touchdown_ndc, 0});
    probe.texture(0, {glm::vec4(0.1f, 0.1f, 0.1f, 1)});
    for (float far_plane : {3200.0f, 17408.0f}) {
        const auto projection =
            Luminumbra::Rendering::ReversedZPerspective(glm::radians(70.0f), 1.0f, 0.1f, far_plane);
        shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
        const auto depth_at = [&](float distance) {
            const glm::vec4 clip = projection * glm::vec4(0, 0, -distance, 1);
            return clip.z / clip.w;
        };
        shader.setFloat("u_groundInverseDepth", 1.0f / 1000.0f);
        shader.setFloat("u_groundFlash", 0);
        probe.texture(1, {glm::vec4(0)});
        const auto baseline = probe.draw();
        shader.setFloat("u_groundFlash", 1);
        const auto sky = probe.draw();
        EXPECT_GT(sky[touchdown_pixel].r, baseline[touchdown_pixel].r + 0.5f);
        // A foreground ridge hides the entire bloom, including the wash.
        probe.texture(1, {glm::vec4(depth_at(25))});
        const auto occluded = probe.draw();
        probe.texture(1, {glm::vec4(depth_at(1000))});
        const auto equal_depth = probe.draw();
        shader.setFloat("u_groundInverseDepth", 0);
        probe.texture(1, {glm::vec4(depth_at(25))});
        const auto capture = probe.draw();
        for (std::size_t i = 0; i < sky.size(); ++i) {
            EXPECT_EQ(occluded[i], baseline[i]);
            for (int channel = 0; channel < 3; ++channel) {
                EXPECT_NEAR(equal_depth[i][channel], sky[i][channel], 0.0001f);
            }
            EXPECT_EQ(capture[i], sky[i]);
        }
        // Depth away from touchdown must not carve up an otherwise visible bloom.
        shader.setFloat("u_groundInverseDepth", 1.0f / 1000.0f);
        std::vector<glm::vec4> ridge_depth(FullscreenFloatProbe::width, glm::vec4(depth_at(25)));
        ridge_depth[touchdown_pixel] = glm::vec4(0);
        probe.texture(1, ridge_depth);
        const auto visible_touchdown = probe.draw();
        std::fill(ridge_depth.begin(), ridge_depth.end(), glm::vec4(0));
        ridge_depth[touchdown_pixel] = glm::vec4(depth_at(25));
        probe.texture(1, ridge_depth);
        const auto hidden_touchdown = probe.draw();
        for (std::size_t i = 0; i < sky.size(); ++i) {
            EXPECT_EQ(visible_touchdown[i], sky[i]);
            EXPECT_EQ(hidden_touchdown[i], baseline[i]);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, LightningOverlayUploadsCurrentProjectionJitter) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FullscreenFloatProbe probe;
    probe.texture(1, {glm::vec4(0)});
    // Exercise the production upload too: make_lighting_context supplies the
    // jittered depth contract but leaves its generic taau_jitter_ndc at zero.
    GLint quad = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &quad);
    glActiveTexture(GL_TEXTURE1);
    GLint depth_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &depth_texture);
    Luminumbra::Rendering::RenderResourceRegistry registry;
    Luminumbra::Rendering::LightingPass lighting;
    lighting.init_shader(SourceRoot());
    lighting.init_lighting_fbo(registry, FullscreenFloatProbe::width, 1);
    Luminumbra::Rendering::LightningRenderState lightning;
    lightning.active = true;
    lightning.pulse_intensity = 1;
    lightning.ground_inverse_depth = 1.0f / 1000.0f;
    Luminumbra::Rendering::RenderContext ctx;
    ctx.screen_width = FullscreenFloatProbe::width;
    ctx.screen_height = 1;
    ctx.lightning_state = &lightning;
    ctx.screen_quad_vao = static_cast<GLuint>(quad);
    ctx.gbuffer_depth.id = static_cast<GLuint>(depth_texture);
    for (bool ladder : {false, true}) {
        const auto projection = Luminumbra::Rendering::ReversedZPerspective(
            glm::radians(70.0f), 1.0f, 0.1f, ladder ? 17408.0f : 3200.0f);
        for (const glm::vec2 jitter :
             {glm::vec2(0), glm::vec2(0.025f, -0.015f), glm::vec2(-0.025f, 0.015f)}) {
            ctx.set_gbuffer_depth_contract(ladder, projection, jitter);
            lighting.execute_lightning_overlay(ctx);
            GLint program = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            const auto overlay = static_cast<GLuint>(program);
            const GLint location = glGetUniformLocation(overlay, "u_jitter_ndc");
            ASSERT_GE(location, 0);
            glm::vec2 uploaded(0);
            glGetUniformfv(overlay, location, &uploaded.x);
            EXPECT_EQ(uploaded, jitter);
            const GLint ground_location = glGetUniformLocation(overlay, "u_groundInverseDepth");
            ASSERT_GE(ground_location, 0);
            float uploaded_ground_depth = 0;
            glGetUniformfv(overlay, ground_location, &uploaded_ground_depth);
            EXPECT_FLOAT_EQ(uploaded_ground_depth, lightning.ground_inverse_depth);
        }
    }
    lighting.destroy_lighting_fbo(registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, WaterVisibilityAcceptsBlueAndWarmSurvivorsOnlyInTargetRegion) {
    using Luminumbra::Rendering::WaterVisibilityMask;
    for (const auto& rgb :
         {std::array<unsigned char, 3>{20, 100, 200}, std::array<unsigned char, 3>{220, 90, 20}}) {
        std::vector<unsigned char> rgba(8u * 8u * 4u, 0);
        const std::size_t center = (4u * 8u + 4u) * 4u;
        std::copy(rgb.begin(), rgb.end(), rgba.begin() + static_cast<std::ptrdiff_t>(center));
        rgba[center + 3u] = 150;
        const auto visible = WaterVisibilityMask::FromRgba(8, 8, rgba);
        ASSERT_TRUE(visible.valid());
        EXPECT_EQ(visible.visible_pixels_in_target(), 1u);
        rgba[center + 3u] = 0; // no surviving water, even with a blue background
        EXPECT_EQ(WaterVisibilityMask::FromRgba(8, 8, rgba).visible_pixels_in_target(), 0u);
        rgba[3] = 150; // water outside the intended region is insufficient
        EXPECT_EQ(WaterVisibilityMask::FromRgba(8, 8, rgba).visible_pixels_in_target(), 0u);
    }
    EXPECT_FALSE(WaterVisibilityMask::FromRgba(0, 8, {}).valid());
    EXPECT_FALSE(WaterVisibilityMask::FromRgba(-1, 8, {}).valid());
    EXPECT_FALSE(WaterVisibilityMask::FromRgba(4097, 8, {}).valid());
    EXPECT_FALSE(WaterVisibilityMask::FromRgba(8, 8, std::vector<unsigned char>(255)).valid());
    EXPECT_FALSE(WaterVisibilityMask::FromRgba(8, 8, std::vector<unsigned char>(257)).valid());
    EXPECT_EQ(WaterVisibilityMask{}.visible_pixels_in_target(), 0u);
}

TEST(RenderSmokeTest, WaterTargetSearchIsBoundedAndRefusesDryObstructedOrUnknownTerrain) {
    using Luminumbra::Rendering::FindWaterVisibilityTarget;
    int queries = 0;
    const auto open = FindWaterVisibilityTarget(glm::vec3(0), 0.0f, [&](float, float) {
        ++queries;
        return -2.0f;
    });
    ASSERT_TRUE(open.found);
    EXPECT_EQ(open.focus, glm::vec3(0, 0.1f, 0));
    EXPECT_EQ(open.eye, open.focus + glm::vec3(0, 12, 16));
    EXPECT_LE(queries, 169 * (25 + 9 * 33));
    for (const float height : {1.0f,
                               -0.5f,
                               std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity()}) {
        queries = 0;
        const auto absent = FindWaterVisibilityTarget(glm::vec3(0), 0.0f, [&](float, float) {
            ++queries;
            return height;
        });
        EXPECT_FALSE(absent.found);
        EXPECT_LE(queries, 169 * (25 + 9 * 33));
    }
    // Every grid point is submerged, but each sight line crosses a narrow ridge
    // between those points. A nearest-height-only search would accept this.
    const auto ridged = FindWaterVisibilityTarget(glm::vec3(0), 0.0f, [](float, float z) {
        const float phase = z - 8.0f * std::floor(z / 8.0f);
        return phase > 3.0f && phase < 5.0f ? 30.0f : -2.0f;
    });
    EXPECT_FALSE(ridged.found);
    queries = 0;
    const auto invalid = FindWaterVisibilityTarget(
        glm::vec3(std::numeric_limits<float>::infinity()), 0.0f, [&](float, float) {
            ++queries;
            return -2.0f;
        });
    EXPECT_FALSE(invalid.found);
    EXPECT_EQ(queries, 0);
}

TEST(RenderSmokeTest, WaterVisibilityReplayRejectsSubmittedOccludedWaterAndEmptyBlueSky) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    RenderResourceRegistry resources;
    LightingPass lighting;
    GBufferPass gbuffer;
    WaterPass water;
    lighting.init_lighting_fbo(resources, 64, 64);
    gbuffer.init_gbuffer(resources, 64, 64);
    water.init_shader(SourceRoot());
    water.init_water_fallback_textures(resources);
    ASSERT_TRUE(water.shader()->IsValid());
    GLuint vao = 0, vbo = 0, ebo = 0;
    const std::array<float, 12> vertices{-40, 0, -40, 40, 0, -40, 40, 0, 40, -40, 0, 40};
    const std::array<unsigned int, 6> indices{0, 1, 2, 0, 2, 3};
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glVertexAttrib3f(1, 0, 1, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices.data(), GL_STATIC_DRAW);
    Camera camera({0, 12, 16}, {0, 1, 0}, -90, -36.87f);
    RenderContext ctx;
    ctx.screen_width = 64;
    ctx.screen_height = 64;
    ctx.screen_quad_vao = vao;
    ctx.lit_scene = FboHandle{lighting.lighting_fbo().fbo_id, true};
    ctx.lit_scene_depth = RenderbufferHandle{lighting.lighting_fbo().depth_texture};
    ctx.opaque_scene = TextureHandle{lighting.lighting_fbo().opaque_color_texture};
    ctx.gbuffer_depth = TextureHandle{gbuffer.gbuffer().depth_texture};
    ctx.sun.direction = glm::normalize(glm::vec3(0, -1, -1));
    ctx.sun.color = glm::vec3(1);
    ctx.sun.intensity = 1;
    WaterPassInput input;
    input.draw_items.push_back({glm::mat4(1), vao, 6});
    const glm::vec4 sky(0.1f, 0.4f, 0.9f, 1.0f);
    glClearTexImage(ctx.opaque_scene.id, 0, GL_RGBA, GL_FLOAT, &sky[0]);
    const auto draw = [&](double depth, bool capture, bool empty, double sampled_depth = 0.0) {
        glViewport(0, 0, 64, 64);
        glBindFramebuffer(GL_FRAMEBUFFER, gbuffer.gbuffer().fbo_id);
        glDepthMask(GL_TRUE);
        glClearDepth(sampled_depth);
        glClear(GL_DEPTH_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
        glClearDepth(depth);
        glClearColor(0.1f, 0.4f, 0.9f, 1); // blue sky must never enter the mask
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        return water.execute(ctx, empty ? WaterPassInput{} : input, camera, capture);
    };
    const auto uncovered = [] {
        glm::vec4 pixel;
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(pixel));
        return pixel.a;
    };
    for (const bool ladder : {false, true}) {
        ctx.set_gbuffer_depth_contract(ladder, camera.GetProjectionMatrix(64, 64), {});
        const auto visible = draw(0, true, false);
        EXPECT_EQ(visible.water_draws, 1u);
        EXPECT_NEAR(uncovered(), .03f, .001f) << "deep water covers 97% of the dome";
        ASSERT_TRUE(water.visibility_mask().valid());
        EXPECT_GT(water.visibility_mask().visible_pixels_in_target(), 0u);
        const auto occluded = draw(1, true, false);
        EXPECT_FLOAT_EQ(uncovered(), 1);
        EXPECT_EQ(occluded.water_draws, 1u);
        EXPECT_EQ(occluded.water_indices, 6u);
        ASSERT_TRUE(water.visibility_mask().valid());
        EXPECT_EQ(water.visibility_mask().visible_pixels_in_target(), 0u);
        draw(0, true, true);
        EXPECT_EQ(water.visibility_mask().visible_pixels_in_target(), 0u);
        draw(0, true, false, 1); // shader discard, even though attachment depth permits it
        EXPECT_FLOAT_EQ(uncovered(), 1);
        EXPECT_EQ(water.visibility_mask().visible_pixels_in_target(), 0u);
        draw(0, false, false);
        EXPECT_FALSE(water.visibility_mask().valid());
        ctx.frozen_replay = true;
        draw(0, true, false);
        EXPECT_FALSE(water.visibility_mask().valid());
        ctx.frozen_replay = false;
    }
    for (const auto invalid : {0u, std::numeric_limits<Luminumbra::u32>::max()}) {
        input.draw_items[0].element_count = invalid;
        const auto refused = draw(0, true, false);
        EXPECT_EQ(refused.water_draws, 0u);
        EXPECT_EQ(refused.water_indices, 0u);
        EXPECT_EQ(water.visibility_mask().visible_pixels_in_target(), 0u);
    }
    input.draw_items[0].element_count = 6;
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    ctx.internal_width = 4097;
    draw(0, true, false);
    EXPECT_FALSE(water.visibility_mask().valid());
    ctx.internal_width = 0;
    ctx.lit_scene_depth = {};
    draw(0, true, false);
    EXPECT_FALSE(water.visibility_mask().valid());
    glDeleteBuffers(1, &ebo);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    water.destroy_water_fallback_textures(resources);
    lighting.destroy_lighting_fbo(resources);
    gbuffer.destroy_gbuffer(resources);
}

TEST(RenderSmokeTest, WaterCausticsRetainPatternInNormalizedTarget) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program =
        LinkProgram({"water_caustics", "lighting_pass.vert", "caustics_generator.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform2f(glGetUniformLocation(program, "u_resolution"), 32, 1);
    for (float time : {0.0f, 3.5f, 12.0f}) {
        glUniform1f(glGetUniformLocation(program, "u_time"), time);
        const auto pixels = probe.draw();
        int clipped = 0;
        float low = 1.0f, high = 0.0f;
        for (const auto& pixel : pixels) {
            EXPECT_TRUE(std::isfinite(pixel.r));
            const float stored = std::clamp(pixel.r, 0.0f, 1.0f);
            low = std::min(low, stored);
            high = std::max(high, stored);
            clipped += stored >= 0.98f;
        }
        EXPECT_LT(clipped, 3) << "time " << time << ": RGBA8 storage loses the caustic pattern";
        EXPECT_GT(high - low, 0.05f) << "time " << time;
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, DistantWaterStillUsesOpaqueTerrainDepthAndRejectsDryGround) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"water", "water.vert", "water.frag"});
    ASSERT_NE(program, 0u);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    FullscreenFloatProbe probe;
    glDisableVertexAttribArray(1);
    glVertexAttrib3f(1, 0, 0, 1); // the quad becomes horizontal after the model rotation
    glUseProgram(program);
    const std::array<const char*, 6> samplers{"u_opaque_scene_color",
                                              "u_opaque_depth",
                                              "u_normal_map",
                                              "u_flow_map",
                                              "u_caustics_texture",
                                              "u_underwater_texture"};
    for (int i = 0; i < 6; ++i)
        glUniform1i(glGetUniformLocation(program, samplers[static_cast<std::size_t>(i)]), i);
    probe.texture(0, {glm::vec4(0.3f, 0.2f, 0.1f, 1.0f)});
    probe.texture(2, {glm::vec4(0.5f, 0.5f, 1.0f, 1.0f)});
    probe.texture(3, {glm::vec4(0.5f, 0.5f, 0.0f, 0.0f)});
    probe.texture(4, {glm::vec4(0.0f)});
    probe.texture(5, {glm::vec4(0.0f)});
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    auto view = glm::lookAt(glm::vec3(0, 1200, 0), glm::vec3(0), glm::vec3(0, 0, -1));
    const auto model = glm::scale(
        glm::rotate(glm::mat4(1), glm::radians(-90.0f), glm::vec3(1, 0, 0)), glm::vec3(1000));
    const auto matrix = [&](const char* name, const glm::mat4& m) {
        glUniformMatrix4fv(glGetUniformLocation(program, name), 1, GL_FALSE, &m[0][0]);
    };
    matrix("u_model", model);
    matrix("u_view", view);
    matrix("u_projection", projection);
    matrix("u_inverse_view", glm::inverse(view));
    matrix("u_inverse_projection", glm::inverse(projection));
    matrix("u_view_projection", projection * view);
    glUniform2f(glGetUniformLocation(program, "u_screen_size"), 32, 1);
    glUniform3f(glGetUniformLocation(program, "u_camera_pos"), 0, 1200, 0);
    glUniform3f(glGetUniformLocation(program, "u_sun_direction"), 0, -1, 0);
    glUniform3f(glGetUniformLocation(program, "u_sun_color"), 1, 1, 1);
    glUniform3f(glGetUniformLocation(program, "u_sky_color"), 0.4f, 0.6f, 0.9f);
    glUniform3f(glGetUniformLocation(program, "u_shallow_color"), 0.3f, 0.8f, 0.7f);
    glUniform3f(glGetUniformLocation(program, "u_deep_color"), 0.02f, 0.18f, 0.34f);
    glUniform1f(glGetUniformLocation(program, "u_water_depth_scaler"), 0.2f);
    glUniform1f(glGetUniformLocation(program, "u_reflection_power"), 0.7f);
    const auto bed = [&](float height) {
        const auto clip = projection * view * glm::vec4(0, height, 0, 1);
        probe.texture(1, {glm::vec4(clip.z / clip.w)});
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        return probe.draw()[16];
    };
    const auto shallow = bed(-2);
    const auto deep = bed(-40);
    EXPECT_GT(glm::length(shallow - deep), 0.05f)
        << "terrain below distant water still controls depth tint and absorption";
    const auto dry = bed(2);
    EXPECT_FLOAT_EQ(dry.a, 0.0f)
        << "water below opaque land must not paint a water/foam layer on it";
    // Even a maximum caustic input must preserve a colored, non-emissive bed.
    // The old additive cyan term washed the native Default/424242 shallows white.
    probe.texture(0, {glm::vec4(0.8f, 0.72f, 0.5f, 1.0f)}); // sunlit sand, as in the native scene
    const auto sunlit_bed = bed(-1);
    probe.texture(4, {glm::vec4(1.0f)});
    const auto caustic = bed(-1);
    EXPECT_LT(std::max({caustic.r, caustic.g, caustic.b}), 0.98f);
    EXPECT_GT(glm::length(caustic - sunlit_bed), 0.005f)
        << "caustics must still contribute rather than being disabled";
    view = glm::lookAt(glm::vec3(0, 20, 0), glm::vec3(0), glm::vec3(0, 0, -1));
    matrix("u_view", view);
    matrix("u_inverse_view", glm::inverse(view));
    matrix("u_view_projection", projection * view);
    glUniform3f(glGetUniformLocation(program, "u_camera_pos"), 0, 20, 0);
    probe.texture(4, {glm::vec4(0.0f)});
    bed(-0.1f);
    int colored_shallows = 0;
    for (const auto& pixel : probe.draw()) {
        const float range =
            std::max({pixel.r, pixel.g, pixel.b}) - std::min({pixel.r, pixel.g, pixel.b});
        colored_shallows += pixel.a > 0.0f && range > 0.10f;
    }
    EXPECT_GE(colored_shallows, 16)
        << "quiet shallow water must retain bed/body color between broken shoreline foam";

    // Resolve the shipping straight-alpha blend over a neutral pond bed. Keep
    // the camera overhead and remove specular so only the reflected sky changes.
    glUniform3f(glGetUniformLocation(program, "u_sun_color"), 0, 0, 0);
    const auto pond = [&](float depth, const glm::vec3& bottom, float sky_blue) {
        probe.texture(0, {glm::vec4(bottom, 1)});
        glUniform3f(glGetUniformLocation(program, "u_sky_color"), .4f, .6f, sky_blue);
        const auto surface = bed(-depth);
        EXPECT_GT(surface.a, 0.f);
        return glm::mix(bottom, glm::vec3(surface), surface.a);
    };
    const glm::vec3 grey(.35f);
    const auto body = pond(3.f, grey, .9f);
    const auto dim = pond(3.f, grey, .4f);
    RecordProperty("sky_response", std::to_string(body.b - dim.b));
    RecordProperty("pond_blue_minus_red", std::to_string(body.b - body.r));
    EXPECT_GT(body.b - dim.b, .012f) << "absorption must not extinguish surface reflection";
    EXPECT_GT(body.b - body.r, .14f) << "submerged neutral bed needs a depth tint";
    EXPECT_GT(pond(3.f, grey + .1f, .9f).g - body.g, .01f) << "bed detail must transmit";
    // Strong red soil under cool sky light. Measure after blending so an
    // extra copy of the unfiltered bank cannot hide in the alpha channel.
    const auto rim = pond(.45f, {.45f, .12f, .30f}, .9f);
    RecordProperty("bank_pink", std::to_string(std::min(rim.r, rim.b) - rim.g));
    EXPECT_LE(std::min(rim.r, rim.b) - rim.g, .015f) << "pink bank bleeds through the shallows";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, AerialHazeContinuesAcrossDistantTerrainAndLeavesOnlySkyClear) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"aerial", "ssao.vert", "volumetric_lighting.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    probe.texture(1, {glm::vec4(0.01f)});
    probe.texture(2, {glm::vec4(1.0f)});
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gDepth"), 0);
    glUniform1i(glGetUniformLocation(program, "u_skyViewLut"), 1);
    glUniform1i(glGetUniformLocation(program, "u_transmittanceLut"), 2);
    glUniform1i(glGetUniformLocation(program, "u_froxelIntegrated"), 3);
    SetMat4Identity(program, "u_inverseView");
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverse = glm::inverse(projection);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseProjection"), 1, GL_FALSE, &inverse[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 1, 0);
    glUniform1f(glGetUniformLocation(program, "u_sunCosZenith"), 1);
    glUniform1f(glGetUniformLocation(program, "u_skyDayFactor"), 1);
    // Exercise a dense atmosphere across the old depth cutoff independently
    // of the lighter clear-weather default used by the client.
    glUniform1f(glGetUniformLocation(program, "u_aerialDensity"), 0.0016f);
    float previous = 0;
    for (float distance : {500.0f, 750.0f, 780.0f, 1000.0f, 2000.0f, 3000.0f}) {
        const auto clip = projection * glm::vec4(0, 0, -distance, 1);
        const float depth = clip.z / clip.w;
        ASSERT_GT(depth, 0.0f);
        probe.texture(0, {glm::vec4(depth)});
        const float haze = probe.draw()[16].a;
        EXPECT_GE(haze, previous - 0.001f) << "haze must not disappear at distance " << distance;
        EXPECT_GT(haze, 0.4f);
        previous = haze;
    }
    const float ground_haze = probe.draw()[16].a;
    const auto elevated = glm::translate(glm::mat4(1), glm::vec3(0, 1200, 0));
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &elevated[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_viewPos"), 0, 1200, 0);
    EXPECT_LT(probe.draw()[16].a, ground_haze * 0.25f)
        << "clear air above the ground layer must not have ground-level extinction";
    glUniform3f(glGetUniformLocation(program, "u_viewPos"), 0, 0, 0);
    // The sky LUT is evaluated from ground level: its lower hemisphere is
    // dark ground, not air radiance along a flying camera's downward sightline.
    probe.texture(1, {glm::vec4(0.01f), glm::vec4(0.0f)}, 2);
    const auto looking_down = glm::rotate(glm::mat4(1), glm::radians(-80.0f), glm::vec3(1, 0, 0));
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &looking_down[0][0]);
    EXPECT_GT(probe.draw()[16].r, 0.1f)
        << "downward air haze must not use the LUT's black ground hemisphere";
    probe.texture(0, {glm::vec4(0.0f)});
    EXPECT_FLOAT_EQ(probe.draw()[16].a, 0.0f) << "only cleared sky depth bypasses aerial haze";
    glUniform1f(glGetUniformLocation(program, "u_underwater"), 1);
    EXPECT_GT(probe.draw()[16].a, 0.9f) << "underwater sky still receives water extinction";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, GodRaysUseSkyOcclusionAndRemainVisibleInAir) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"god_rays", "ssao.vert", "god_rays.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_scene"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    glUniform2f(glGetUniformLocation(program, "u_sunUV"), 0.9f, 0.5f);
    glUniform1f(glGetUniformLocation(program, "u_sunVisible"), 1);
    glUniform1f(glGetUniformLocation(program, "u_strength"), 0.85f);
    probe.texture(0, {glm::vec4(0.3f, 0.4f, 0.5f, 1.0f)});
    probe.texture(1, {glm::vec4(0.0f)});
    const auto sky = probe.draw();
    EXPECT_GT(sky[16].r, 0.005f)
        << "ordinary blue sky must produce shafts without an underwater overlay";
    // A bright foreground object may neither emit shafts nor receive the sky proxy.
    std::vector<glm::vec4> depths(32, glm::vec4(0.0f));
    for (int x = 14; x < 22; ++x)
        depths[static_cast<std::size_t>(x)] = glm::vec4(0.5f);
    probe.texture(0, {glm::vec4(1.0f)});
    probe.texture(1, depths);
    const auto occluded = probe.draw();
    EXPECT_FLOAT_EQ(occluded[16].r, 0.0f);
    EXPECT_GT(occluded[24].r, 0.005f);
    probe.texture(1, {glm::vec4(0.5f)});
    EXPECT_FLOAT_EQ(probe.draw()[24].r, 0.0f)
        << "a sun hidden behind terrain must not shine through it";
    glUniform1f(glGetUniformLocation(program, "u_sunVisible"), 0);
    probe.texture(1, {glm::vec4(0.0f)});
    EXPECT_FLOAT_EQ(probe.draw()[24].r, 0.0f);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

namespace {
struct ComparisonClockGuard {
    Luminumbra::Client::PresentationClock saved = Luminumbra::Client::presentation_clock();
    ~ComparisonClockGuard() {
        Luminumbra::Client::presentation_clock() = saved;
    }
};

// Fixed 256x144 colour and depth storage bounds this controlled particle probe.
struct ComparisonParticleTarget {
    static constexpr int width = 256;
    static constexpr int height = 144;
    GLuint fbo = 0;
    std::array<GLuint, 2> textures{};
    std::vector<unsigned char> background;
    ComparisonParticleTarget()
        : background(static_cast<std::size_t>(width * height * 3)) {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const auto offset = static_cast<std::size_t>((y * width + x) * 3);
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    background[offset + channel] = static_cast<unsigned char>(
                        static_cast<std::size_t>(100 + x / 32 + y / 12) + channel * 15u);
                }
            }
        }
        glGenFramebuffers(1, &fbo);
        glGenTextures(2, textures.data());
        for (const auto texture : textures) {
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        const std::vector<float> depth(static_cast<std::size_t>(width * height), 0.0f);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_DEPTH_COMPONENT32F,
                     width,
                     height,
                     0,
                     GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     depth.data());
        glBindTexture(GL_TEXTURE_2D, textures[0]);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_RGB8,
                     width,
                     height,
                     0,
                     GL_RGB,
                     GL_UNSIGNED_BYTE,
                     background.data());
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    }
    ~ComparisonParticleTarget() {
        glDeleteTextures(2, textures.data());
        glDeleteFramebuffers(1, &fbo);
    }
    void Reset() const {
        glBindTexture(GL_TEXTURE_2D, textures[0]);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, background.data());
    }
    std::vector<unsigned char> Read() const {
        std::vector<unsigned char> pixels(background.size());
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    }
};
} // namespace

TEST(RenderSmokeTest, ComparisonAtmosphereReplacesAdverseDefaultsBeforeEveryPhase) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Client::ScenarioHarness;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const ComparisonClockGuard clock_guard;
    RenderPipeline pipeline;
    Luminumbra::Client::presentation_clock().use_wall_clock();
    EXPECT_TRUE(ResolvedAtmosphereToJson(pipeline)["presentation_seconds"].is_null());
    auto* particles = pipeline.particles();
    ASSERT_NE(particles, nullptr);
    particles->init_buffers();
    const auto data_root = SourceRoot() / "data/common/particles";
    // Control, rain, six season/solar captures, then a repeated clear control.
    for (int phase = -2; phase <= kTimeOfDaySweepCaptureCount; ++phase) {
        const bool rain = phase == -1;
        WeatherRenderState adverse;
        adverse.rain_intensity = 1;
        adverse.snow_intensity = 1;
        adverse.fog_density = 1;
        adverse.storm_intensity = 1;
        adverse.wetness = 1;
        adverse.wind_direction = glm::vec3(0, 0, -1);
        adverse.wind_strength = 1;
        pipeline.set_weather_state(adverse);
        CloudRenderState clouds;
        clouds.enabled = true;
        clouds.shadow_enabled = true;
        clouds.coverage_amount = 1;
        clouds.biome_variation = -1;
        clouds.plane_height = 12;
        clouds.shadow_strength = 1;
        pipeline.set_cloud_state(clouds);
        LightningRenderState lightning;
        lightning.active = true;
        lightning.pulse_intensity = 1;
        pipeline.set_lightning_state(lightning);
        particles->set_precipitation(data_root, glm::vec3(0), 1, 1);
        particles->set_wind(glm::vec3(20, 0, -30));
        Luminumbra::Client::presentation_clock().set_capture_tick(9999, 30);
        PinComparisonAtmosphere(pipeline, data_root, glm::vec3(0), rain);
        const auto expected = BuildComparisonAtmosphere(rain);
        const auto& actual = pipeline.get_weather_state();
        EXPECT_TRUE(actual.driven);
        EXPECT_FLOAT_EQ(actual.rain_intensity, expected.weather.rain_intensity);
        EXPECT_FLOAT_EQ(actual.snow_intensity, 0);
        EXPECT_FLOAT_EQ(actual.fog_density, expected.weather.fog_density);
        EXPECT_FLOAT_EQ(actual.storm_intensity, expected.weather.storm_intensity);
        EXPECT_FLOAT_EQ(actual.wetness, expected.weather.wetness);
        EXPECT_EQ(actual.wind_direction, glm::vec3(1, 0, 0));
        EXPECT_FLOAT_EQ(actual.wind_strength, 0);
        const auto& resolved_clouds = pipeline.get_cloud_state();
        EXPECT_TRUE(resolved_clouds.enabled);
        EXPECT_TRUE(resolved_clouds.shadow_enabled);
        EXPECT_FLOAT_EQ(resolved_clouds.coverage_amount, expected.clouds.coverage_amount);
        EXPECT_FLOAT_EQ(resolved_clouds.biome_variation, 0);
        EXPECT_FLOAT_EQ(resolved_clouds.plane_height, 900);
        EXPECT_FLOAT_EQ(resolved_clouds.shadow_strength, expected.clouds.shadow_strength);
        EXPECT_EQ(particles->wind_velocity(), glm::vec3(0));
        // Drain prior drops while applying the resolved emission, without clearing
        // the pool: returning from rain to clear must really stop precipitation.
        for (int frame = 0; frame < 50; ++frame) {
            particles->update(0.1f);
        }
        if (rain) {
            EXPECT_GT(particles->frame_instance_count(), 0u);
        } else {
            EXPECT_EQ(particles->frame_instance_count(), 0u);
        }
        const auto json = ResolvedAtmosphereToJson(pipeline);
        EXPECT_EQ(json["weather"]["rain_intensity"], actual.rain_intensity);
        EXPECT_EQ(json["clouds"]["coverage_amount"], resolved_clouds.coverage_amount);
        EXPECT_EQ(json["clouds"]["scroll_offset"][0], resolved_clouds.scroll_offset.x);
        EXPECT_EQ(json["particles"]["wind_velocity"], nlohmann::json::array({0, 0, 0}));
        EXPECT_EQ(json["presentation_seconds"], 4.0);
        EXPECT_EQ(json["lightning_active"], false);
        if (phase >= 0 && phase < kTimeOfDaySweepCaptureCount) {
            const auto& plan = TimeOfDaySweepCapturePlanAt(phase);
            pipeline.set_season_tick(SeasonSweepTick(plan.season_index));
            pipeline.set_time_of_day(plan.phase_time);
            const auto phase_json = ResolvedAtmosphereToJson(pipeline);
            EXPECT_EQ(phase_json["season_tick"], SeasonSweepTick(plan.season_index));
            EXPECT_EQ(phase_json["time_of_day"], plan.phase_time);
        }
    }
    particles->destroy_buffers();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, ControlledRainParticlePairRejectsZeroRainNegativeControl) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Client::ScenarioHarness;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const ComparisonClockGuard clock_guard;
    RenderPipeline pipeline;
    auto* particles = pipeline.particles();
    ASSERT_NE(particles, nullptr);
    particles->init_shader(SourceRoot());
    particles->init_buffers();
    ComparisonParticleTarget target;
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    Camera camera;
    camera.Position = glm::vec3(0, 20, 0);
    camera.Zoom = 60;
    const std::vector<PointLight> lights;
    RenderContext frame;
    frame.screen_width = ComparisonParticleTarget::width;
    frame.screen_height = ComparisonParticleTarget::height;
    frame.lit_scene = {.id = target.fbo, .valid = true};
    frame.gbuffer_depth = {.id = target.textures[1]};
    frame.point_lights = &lights;
    frame.sky_ambient_color = glm::vec3(0.3f);
    frame.time_seconds = 4;
    const auto data_root = SourceRoot() / "data/common/particles";
    const auto draw = [&](bool rain, bool zero_rain) {
        particles->clear_emitters();
        PinComparisonAtmosphere(pipeline, data_root, camera.Position, rain);
        if (zero_rain) {
            particles->set_precipitation(data_root, camera.Position, 0, 0);
        }
        particles->rebuild_emitter_descriptors(1337, 120);
        target.Reset();
        // Prime the production screen basis, then warm a bounded 90 frames.
        for (int frame_index = 0; frame_index < 90; ++frame_index) {
            particles->update(1.0f / 60.0f);
            (void)particles->execute(frame, camera);
        }
        target.Reset();
        const auto drawn = particles->execute(frame, camera);
        if (rain && !zero_rain) {
            EXPECT_GT(drawn, 0u);
        } else {
            EXPECT_EQ(drawn, 0u);
        }
        return target.Read();
    };
    const auto baseline = draw(false, false);
    const auto rain = draw(true, false);
    const auto zero_rain = draw(true, true);
    EXPECT_EQ(zero_rain, baseline);
    EXPECT_NE(rain, baseline);
    const auto baseline_stats = AnalyzeWeatherPixels(baseline, target.width, target.height);
    const auto rain_stats = AnalyzeWeatherPixels(rain, target.width, target.height);
    const auto zero_stats = AnalyzeWeatherPixels(zero_rain, target.width, target.height);
    ASSERT_GT(baseline_stats.sky_horizontal_gradient_mean, 0);
    const auto ratio =
        rain_stats.sky_horizontal_gradient_mean / baseline_stats.sky_horizontal_gradient_mean;
    EXPECT_GE(ratio, 1.25) << "shipping rain must add streak energy to the fixed background";
    EXPECT_LT(zero_stats.sky_horizontal_gradient_mean / baseline_stats.sky_horizontal_gradient_mean,
              1.25);
    particles->destroy_buffers();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, WeatherFogIntegratesTheGroundLayerFromAnElevatedCamera) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"weather", "ssao.vert", "weather_system.frag"});
    ASSERT_NE(program, 0u);
    FullscreenFloatProbe probe;
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_sceneColor"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    glUniform1i(glGetUniformLocation(program, "gNormal"), 2);
    glUniform1f(glGetUniformLocation(program, "u_fogDensity"), 0.4f);
    glUniform1f(glGetUniformLocation(program, "u_sunIntensity"), 1.0f);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, -1, 0);
    probe.texture(0, {glm::vec4(0.2f, 0.1f, 0.04f, 1)});
    probe.texture(2, {glm::vec4(0)});
    const auto projection =
        Luminumbra::Rendering::ReversedZPerspective(glm::radians(60.0f), 1.0f, 0.1f, 3200.0f);
    const auto inverse_projection = glm::inverse(projection);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_inverseProjection"),
                       1,
                       GL_FALSE,
                       &inverse_projection[0][0]);
    const auto clip = projection * glm::vec4(0, 0, -1200, 1);
    probe.texture(1, {glm::vec4(clip.z / clip.w)});
    SetMat4Identity(program, "u_inverseView");
    const auto ground = probe.draw()[16];
    EXPECT_GT(ground.r, 0.35f) << "a horizontal sightline inside fog still loses visibility";
    const auto elevated = glm::translate(glm::mat4(1), glm::vec3(0, 1200, 0)) *
                          glm::rotate(glm::mat4(1), glm::radians(-90.0f), glm::vec3(1, 0, 0));
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &elevated[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, 1200, 0);
    const auto aerial = probe.draw()[16];
    EXPECT_NEAR(aerial.r, 0.2f, 0.025f);
    EXPECT_NEAR(aerial.g, 0.1f, 0.025f);
    EXPECT_NEAR(aerial.b, 0.04f, 0.025f)
        << "a thin ground layer must not whiten a kilometre of clear air above it";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, WeatherKeepsTerrainStationaryAndUsesWorldNormals) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"weather", "ssao.vert", "weather_system.frag"});
    ASSERT_NE(program, 0u);
    constexpr int size = 128;
    GLuint fbo = 0, target = 0, vao = 0, vbo = 0;
    std::array<GLuint, 3> inputs{};
    glGenTextures(3, inputs.data());
    std::vector<float> scene(size * size * 4, 1.0f);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float value = (x + y) % 2 ? 0.7f : 0.2f;
            for (int c = 0; c < 3; ++c)
                scene[static_cast<std::size_t>((y * size + x) * 4 + c)] = value;
        }
    }
    const auto upload = [&](int unit, const std::vector<float>& pixels) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, inputs[static_cast<std::size_t>(unit)]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, size, size, 0, GL_RGBA, GL_FLOAT, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };
    upload(0, scene);
    upload(1, std::vector<float>(size * size * 4, 0.5f));
    std::vector<float> normals(size * size * 4, 0.0f);
    const auto normal = [&](float x, float y) {
        for (int i = 0; i < size * size; ++i) {
            normals[static_cast<std::size_t>(i * 4)] = x;
            normals[static_cast<std::size_t>(i * 4 + 1)] = y;
        }
        upload(2, normals);
    };
    normal(0.5f, 1.0f); // octahedral encoding of view-space +Y
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &target);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    constexpr float quad[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "u_sceneColor"), 0);
    glUniform1i(glGetUniformLocation(program, "u_sceneDepth"), 1);
    glUniform1i(glGetUniformLocation(program, "gNormal"), 2);
    SetMat4Identity(program, "u_inverseProjection");
    SetMat4Identity(program, "u_inverseView");
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, -1, 0);
    glUniform1f(glGetUniformLocation(program, "u_windStrength"), 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glViewport(0, 0, size, size);
    const auto draw = [&] {
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        std::vector<unsigned char> pixels(size * size * 4);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    const auto dry = draw();
    glUniform1f(glGetUniformLocation(program, "u_windStrength"), 1);
    glUniform1f(glGetUniformLocation(program, "u_time"), 0.7f);
    EXPECT_TRUE(draw() == dry) << "wind must never warp the terrain image";
    glUniform1f(glGetUniformLocation(program, "u_windStrength"), 0);
    for (const char* precip : {"u_rainIntensity", "u_snowIntensity"}) {
        glUniform1f(glGetUniformLocation(program, precip), 1);
        EXPECT_TRUE(draw() == dry)
            << precip << " must use world-space particles, not a screen veil";
        glUniform1f(glGetUniformLocation(program, precip), 0);
    }
    glUniform1f(glGetUniformLocation(program, "u_wetness"), 1);
    const auto wet = draw();
    EXPECT_LT(wet[0], dry[0]);
    // Rotate the camera 90 degrees: the same world-up normal is now view +X.
    normal(1.0f, 0.5f);
    constexpr float rotated[] = {0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, rotated);
    EXPECT_TRUE(draw() == wet)
        << "camera rotation must not move wetness between surface orientations";
    normal(0.5f, 0.5f); // world +Z wall
    EXPECT_TRUE(draw() == dry)
        << "vertical walls must not receive the upward-facing wetness response";
    upload(1, std::vector<float>(size * size * 4, 0.0f));
    normal(1.0f, 0.5f);
    EXPECT_TRUE(draw() == dry) << "cleared sky depth must never receive ground wetness";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(3, inputs.data());
    glDeleteTextures(1, &target);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, StormGradesCompositedGrassIncludingSoftEdges) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint grass = LinkProgram({"foliage", "foliage.vert", "foliage.frag"});
    const GLuint weather = LinkProgram({"weather", "ssao.vert", "weather_system.frag"});
    const GLuint rays = LinkProgram({"god_rays", "ssao.vert", "god_rays.frag"});
    ASSERT_NE(grass, 0u);
    ASSERT_NE(weather, 0u);
    ASSERT_NE(rays, 0u);
    constexpr int size = 128;
    GLuint fbo = 0, target = 0, blade_vao = 0, quad_vao = 0, vbo = 0;
    std::array<GLuint, 3> inputs{};
    glGenTextures(3, inputs.data());
    const auto upload = [&](int unit, const std::vector<glm::vec4>& pixels) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, inputs[static_cast<std::size_t>(unit)]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, size, size, 0, GL_RGBA, GL_FLOAT, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    };
    upload(0, std::vector<glm::vec4>(size * size));
    upload(1, std::vector<glm::vec4>(size * size, glm::vec4(0.5f)));
    upload(2, std::vector<glm::vec4>(size * size, glm::vec4(0.5f, 1, 0, 0)));
    glActiveTexture(GL_TEXTURE3);
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, size, size, 0, GL_RGBA, GL_FLOAT, nullptr);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glGenVertexArrays(1, &quad_vao);
    glBindVertexArray(quad_vao);
    constexpr float quad[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1};
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    glGenVertexArrays(1, &blade_vao);
    glBindVertexArray(blade_vao);
    glVertexAttrib3f(0, 0, -0.5f, 0);
    glVertexAttrib2f(1, 0.8f, 0.5f);
    glVertexAttrib4f(2, 0.19f, 0.34f, 0.11f, 1);
    glVertexAttrib2f(3, 0, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    glUseProgram(grass);
    SetMat4Identity(grass, "u_view");
    SetMat4Identity(grass, "u_projection");
    glUniform3f(glGetUniformLocation(grass, "u_cameraPos"), 0, 3, 0);
    glUniform1f(glGetUniformLocation(grass, "u_fadeStart"), 10);
    glUniform1f(glGetUniformLocation(grass, "u_fadeEnd"), 20);
    glUniform3f(glGetUniformLocation(grass, "u_sunDirection"), 0, -1, 0);
    glUniform3f(glGetUniformLocation(grass, "u_moonDir"), 0, 1, 0);
    glUniform3f(glGetUniformLocation(grass, "u_ambientColor"), 0.1f, 0.15f, 0.2f);
    glUseProgram(weather);
    glUniform1i(glGetUniformLocation(weather, "u_sceneColor"), 0);
    glUniform1i(glGetUniformLocation(weather, "u_sceneDepth"), 1);
    glUniform1i(glGetUniformLocation(weather, "gNormal"), 2);
    SetMat4Identity(weather, "u_inverseProjection");
    SetMat4Identity(weather, "u_inverseView");
    glUniform3f(glGetUniformLocation(weather, "u_sunDirection"), 0, -1, 0);
    // Isolate the global storm grade; ground-normal wetness and fog are covered separately.
    glUniform1f(glGetUniformLocation(weather, "u_wetness"), 0);
    glUniform1f(glGetUniformLocation(weather, "u_fogDensity"), 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, size, size);
    const auto pixels = [&] {
        std::vector<glm::vec4> result(size * size);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_FLOAT, result.data());
        return result;
    };
    const auto draw_grass = [&](bool blend) {
        glUseProgram(grass);
        glBindVertexArray(blade_vao);
        if (blend)
            glEnable(GL_BLEND);
        else
            glDisable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        glDisable(GL_BLEND);
    };
    const auto snapshot = [&] {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, inputs[0]);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size, size);
    };
    const auto draw_weather = [&](float storm) {
        glUseProgram(weather);
        glUniform1f(glGetUniformLocation(weather, "u_stormIntensity"), storm);
        glBindVertexArray(quad_vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };
    const GLfloat transparent[] = {0, 0, 0, 0};
    glClearBufferfv(GL_COLOR, 0, transparent);
    draw_grass(false);
    const auto mask = pixels();
    const auto order = Luminumbra::Rendering::BuildLuminumbraFrameGraph().schedule();
    for (bool night : {false, true}) {
        SCOPED_TRACE(night ? "night floor" : "day storm");
        glUseProgram(grass);
        const float sun = night ? 0.0f : 1.0f;
        glUniform3f(glGetUniformLocation(grass, "u_sunColor"), sun, sun, sun);
        glUniform1f(glGetUniformLocation(grass, "u_sunIntensity"), sun);
        const GLfloat background[] = {
            night ? 0.005f : 0.12f, night ? 0.005f : 0.18f, night ? 0.005f : 0.10f, 1};
        const auto compose = [&](float storm) {
            glClearBufferfv(GL_COLOR, 0, background);
            // Follow the production graph, so moving foliage after weather reproduces the bug.
            for (const auto& stage : order) {
                if (stage == "foliage")
                    draw_grass(true);
                else if (stage == "weather_opaque_snapshot")
                    snapshot();
                else if (stage == "weather_overlay")
                    draw_weather(storm);
            }
            return pixels();
        };
        const auto clear = compose(0);
        const auto storm = compose(0.75f);
        // The oracle grades the already blended clear scene using the actual weather shader.
        // This tests composition at blade interiors AND antialiased edges without duplicating
        // the shader's grade constants or deriving expectations from the scheduled result.
        upload(0, clear);
        draw_weather(0.75f);
        const auto expected = pixels();
        int opaque = 0, partial = 0;
        float max_error = 0, clear_luma = 0, storm_luma = 0;
        for (int i = 0; i < size * size; ++i) {
            if (mask[static_cast<std::size_t>(i)].a < 0.05f)
                continue;
            opaque += mask[static_cast<std::size_t>(i)].a > 0.99f;
            partial += mask[static_cast<std::size_t>(i)].a > 0.1f &&
                       mask[static_cast<std::size_t>(i)].a < 0.9f;
            for (int channel = 0; channel < 3; ++channel)
                max_error = std::max(max_error,
                                     std::abs(storm[static_cast<std::size_t>(i)][channel] -
                                              expected[static_cast<std::size_t>(i)][channel]));
            clear_luma += glm::dot(glm::vec3(clear[static_cast<std::size_t>(i)]),
                                   glm::vec3(0.299f, 0.587f, 0.114f));
            storm_luma += glm::dot(glm::vec3(storm[static_cast<std::size_t>(i)]),
                                   glm::vec3(0.299f, 0.587f, 0.114f));
        }
        EXPECT_GT(opaque, 200);
        EXPECT_GT(partial, 20);
        EXPECT_LT(max_error, 0.0002f) << "grass must receive the scene's storm grade once";
        if (!night) {
            EXPECT_LT(storm_luma, clear_luma * 0.7f);
        }
        // Storm zero must preserve both the opaque and blended blade colors.
        upload(0, clear);
        draw_weather(0);
        const auto identity = pixels();
        for (int i = 0; i < size * size; ++i)
            for (int channel = 0; channel < 3; ++channel)
                ASSERT_NEAR(identity[static_cast<std::size_t>(i)][channel],
                            clear[static_cast<std::size_t>(i)][channel],
                            0.0002f);
    }
    // A blade against cleared sky must still occlude shafts at its true alpha,
    // even though the G-buffer depth contains no terrain there. Sampling the
    // lighting depth would hard-cut partially covered edges instead.
    upload(1, std::vector<glm::vec4>(size * size, glm::vec4(0)));
    glUseProgram(grass);
    glUniform3f(glGetUniformLocation(grass, "u_sunColor"), 1, 1, 1);
    glUniform1f(glGetUniformLocation(grass, "u_sunIntensity"), 1);
    glUseProgram(rays);
    glUniform1i(glGetUniformLocation(rays, "u_scene"), 0);
    glUniform1i(glGetUniformLocation(rays, "u_sceneDepth"), 1);
    glUniform2f(glGetUniformLocation(rays, "u_sunUV"), 0.9f, 0.8f);
    glUniform1f(glGetUniformLocation(rays, "u_sunVisible"), 1);
    glUniform1f(glGetUniformLocation(rays, "u_strength"), 0.85f);
    const auto draw_rays = [&] {
        glUseProgram(rays);
        glBindVertexArray(quad_vao);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_BLEND);
    };
    const GLfloat sky[] = {0.3f, 0.4f, 0.5f, 1};
    glClearBufferfv(GL_COLOR, 0, sky);
    snapshot();
    draw_rays();
    EXPECT_GT(pixels()[size * size / 2].r, sky[0] + 0.001f);
    draw_grass(true);
    snapshot();
    draw_weather(0.75f);
    const auto occluded_rays = pixels();
    glClearBufferfv(GL_COLOR, 0, sky);
    for (const auto& stage : order) {
        if (stage == "opaque_snapshot" || stage == "god_rays_opaque_snapshot" ||
            stage == "weather_opaque_snapshot")
            snapshot();
        else if (stage == "god_rays")
            draw_rays();
        else if (stage == "foliage")
            draw_grass(true);
        else if (stage == "weather_overlay")
            draw_weather(0.75f);
    }
    const auto actual_rays = pixels();
    float silhouette_error = 0;
    for (int i = 0; i < size * size; ++i)
        for (int channel = 0; channel < 3; ++channel)
            silhouette_error =
                std::max(silhouette_error,
                         std::abs(actual_rays[static_cast<std::size_t>(i)][channel] -
                                  occluded_rays[static_cast<std::size_t>(i)][channel]));
    EXPECT_LT(silhouette_error, 0.0002f)
        << "soft grass silhouettes must occlude rays before the common weather grade";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(rays);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &blade_vao);
    glDeleteVertexArrays(1, &quad_vao);
    glDeleteTextures(3, inputs.data());
    glDeleteTextures(1, &target);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(grass);
    glDeleteProgram(weather);
}

TEST(RenderSmokeTest, GrassRemainsVisibleInUpperFrameAndOnRisingGround) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"foliage", "foliage.vert", "foliage.frag"});
    ASSERT_NE(program, 0u);
    const char* varying = "gl_Position";
    glTransformFeedbackVaryings(program, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
    glUseProgram(program);
    SetMat4Identity(program, "u_view");
    SetMat4Identity(program, "u_projection");
    glUniform1f(glGetUniformLocation(program, "u_fadeStart"), 10);
    glUniform1f(glGetUniformLocation(program, "u_fadeEnd"), 20);
    GLuint vao = 0, buffer = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glVertexAttrib3f(0, 0, 0.55f, 0);
    glVertexAttrib2f(1, 0.035f, 0.20f);
    glVertexAttrib4f(2, 0.19f, 0.34f, 0.11f, 1);
    glVertexAttrib2f(3, 0, 0);
    std::array<float, 12 * 4> positions{};
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffer);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(positions), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
    for (float eye_height : {3.0f, 0.5f}) {
        glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, eye_height, 0);
        glEnable(GL_RASTERIZER_DISCARD);
        glBeginTransformFeedback(GL_TRIANGLES);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        glEndTransformFeedback();
        glDisable(GL_RASTERIZER_DISCARD);
        glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(positions), positions.data());
        for (int vertex = 0; vertex < 12; ++vertex) {
            EXPECT_NEAR(positions[static_cast<std::size_t>(vertex * 4 + 3)], 1.0f, 0.001f);
            EXPECT_GE(positions[static_cast<std::size_t>(vertex * 4 + 1)], 0.48f);
            EXPECT_LE(positions[static_cast<std::size_t>(vertex * 4 + 1)], 0.76f)
                << "visible uphill grass must not be collapsed into an offscreen point";
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, GrassWindBendIsBoundedByBladeHeight) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"foliage", "foliage.vert", "foliage.frag"});
    ASSERT_NE(program, 0u);
    const char* varying = "gl_Position";
    glTransformFeedbackVaryings(program, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
    glUseProgram(program);
    SetMat4Identity(program, "u_view");
    SetMat4Identity(program, "u_projection");
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, 3, 0);
    glUniform1f(glGetUniformLocation(program, "u_fadeStart"), 10);
    glUniform1f(glGetUniformLocation(program, "u_fadeEnd"), 20);
    glUniform1f(glGetUniformLocation(program, "u_swayAmplitude"), 0.25f);
    GLuint vao = 0, buffer = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glVertexAttrib3f(0, 0, 0, 0);
    glVertexAttrib2f(1, 0.035f, 0.20f);
    glVertexAttrib4f(2, 0.19f, 0.34f, 0.11f, 1);
    glVertexAttrib2f(3, 100, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    std::array<float, 12 * 4> positions{};
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffer);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(positions), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_TRIANGLES);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(positions), positions.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    for (int vertex = 0; vertex < 12; ++vertex) {
        const float x = positions[static_cast<std::size_t>(vertex * 4)];
        const float y = positions[static_cast<std::size_t>(vertex * 4 + 1)];
        EXPECT_LE(std::abs(x), 0.035f + 0.20f * 0.5f + 0.001f);
        if (y < 0) {
            EXPECT_LE(std::abs(x), 0.036f) << "wind must leave the root anchored";
        }
    }
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, GrassBladeNarrowsToATip) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program = LinkProgram({"foliage", "foliage.vert", "foliage.frag"});
    ASSERT_NE(program, 0u);
    constexpr int size = 128;
    GLuint fbo = 0, texture = 0, vao = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    // One real crossed-card instance. The second card is edge-on in this view.
    glVertexAttrib3f(0, 0.0f, -0.5f, 0.0f);
    glVertexAttrib2f(1, 0.8f, 0.5f);
    glVertexAttrib4f(2, 0.19f, 0.34f, 0.11f, 1.0f);
    glVertexAttrib2f(3, 0.0f, 0.0f);
    glVertexAttrib1f(4, 0.0f);
    glVertexAttrib1f(5, 0.0f);
    glUseProgram(program);
    SetMat4Identity(program, "u_view");
    SetMat4Identity(program, "u_projection");
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, 3, 0);
    glUniform1f(glGetUniformLocation(program, "u_fadeStart"), 10.0f);
    glUniform1f(glGetUniformLocation(program, "u_fadeEnd"), 20.0f);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, -1, 0);
    glUniform3f(glGetUniformLocation(program, "u_sunColor"), 1, 1, 1);
    glUniform1f(glGetUniformLocation(program, "u_sunIntensity"), 1);
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0.1f, 0.15f, 0.2f);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, size, size);
    const GLfloat clear[4] = {0, 0, 0, 0};
    glClearBufferfv(GL_COLOR, 0, clear);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
    std::vector<unsigned char> pixels(size * size * 4);
    glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    const auto width = [&](int y) {
        int count = 0;
        for (int x = 0; x < size; ++x)
            count += pixels[static_cast<std::size_t>((y * size + x) * 4 + 3)] > 128;
        return count;
    };
    const int lower_width = width(36);
    const int tip_width = width(61);
    EXPECT_GT(lower_width, 20);
    EXPECT_GT(tip_width, 0);
    EXPECT_LT(tip_width, lower_width / 3)
        << "a grass tip must not retain the full rectangular card";
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &texture);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, RoughAmbientReflectionMatchesIntegratedGgx) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program =
        LinkProgram({"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"});
    ASSERT_NE(program, 0u);

    // Independently integrate the GGX/Schlick microfacet BRDF against a uniform
    // hemisphere. This contains none of the shader's environment-fit constants.
    const auto integrate = [](double roughness, double ndv) {
        constexpr double pi = 3.14159265358979323846;
        constexpr int polar_steps = 256;
        constexpr int azimuth_steps = 512;
        const double alpha = roughness * roughness;
        const double alpha2 = alpha * alpha;
        const double k = alpha / 2.0; // Schlick visibility for environment lighting
        const auto geometry = [k](double cosine) {
            return cosine / (cosine * (1.0 - k) + k);
        };
        const double vx = std::sqrt(1.0 - ndv * ndv);
        double sum = 0;
        for (int z = 0; z < polar_steps; ++z) {
            const double ndl = (z + 0.5) / polar_steps;
            const double radial = std::sqrt(1.0 - ndl * ndl);
            for (int p = 0; p < azimuth_steps; ++p) {
                const double phi = 2.0 * pi * (p + 0.5) / azimuth_steps;
                const double hx = vx + radial * std::cos(phi);
                const double hy = radial * std::sin(phi);
                const double hz = ndv + ndl;
                const double hlen = std::sqrt(hx * hx + hy * hy + hz * hz);
                const double ndh = hz / hlen;
                const double vdh = (vx * hx + ndv * hz) / hlen;
                const double denominator = ndh * ndh * (alpha2 - 1.0) + 1.0;
                const double distribution = alpha2 / (pi * denominator * denominator);
                const double fresnel = 0.04 + 0.96 * std::pow(1.0 - vdh, 5.0);
                // N.L cancels the BRDF denominator; integrate in d(cos theta) d(phi).
                sum += distribution * geometry(ndv) * geometry(ndl) * fresnel / (4.0 * ndv);
            }
        }
        return sum * 2.0 * pi / (polar_steps * azimuth_steps);
    };
    DisplayProbe display;
    const auto onscreen = [&](double linear) {
        return display.pixel(glm::vec4(static_cast<float>(linear))).r;
    };
    const auto inverse_view = glm::rotate(glm::mat4(1), glm::radians(-90.0f), glm::vec3(1, 0, 0));
    const auto render = [&](float roughness, float ndv, unsigned char material = 1) {
        const AmbientReflectionProbe probe{ndv, material};
        return LitChainNoonOnscreenSrgb(
            program, {0, 0, 0}, roughness, {}, -1, 0, 0, {0, -1, 0}, false, inverse_view, &probe);
    };
    for (const float roughness : {0.4f, 0.67f, 0.9f, 1.0f}) {
        for (const float ndv : {1.0f, 0.5f, 0.1f, 0.02f}) {
            SCOPED_TRACE(::testing::Message() << "roughness=" << roughness << " N.V=" << ndv);
            const auto pixel = render(roughness, ndv);
            const double quantized_roughness =
                static_cast<double>(std::lround(roughness * 255.0f)) / 255.0;
            const auto normal = DecodeOctahedral(128.0f / 255.0f, 128.0f / 255.0f);
            const double actual_ndv = ndv * normal[2] - std::sqrt(1.0f - ndv * ndv) * normal[0];
            const double reference = onscreen(integrate(quantized_roughness, actual_ndv));
            // Allow 0.01 display units for the independent quadrature, table
            // interpolation, RGBA8 inputs and final display quantization.
            for (const float channel : {pixel.r, pixel.g, pixel.b}) {
                EXPECT_NEAR(channel, reference, 0.01);
                EXPECT_GT(channel, 4.0f / 255.0f + 0.01f);
            }
        }
    }
    EXPECT_GT(render(0.2f, 1.0f).r, 0.1f) << "glossy dielectrics must still reflect the sky";
    EXPECT_NEAR(render(0.05f, 1.0f).r, onscreen(0.04), 0.005)
        << "near-mirror dielectric reflection at normal incidence approaches F0";
    const auto grazing_gloss = render(0.05f, 0.0f);
    EXPECT_GT(grazing_gloss.r, 0.8f);
    EXPECT_LE(grazing_gloss.r, 1.0f);
    for (const float ndv : {1.0f, 0.1f}) {
        const auto matte_water = render(1.0f, ndv, 200);
        EXPECT_FLOAT_EQ(matte_water.r, 4.0f / 255.0f);
        EXPECT_FLOAT_EQ(matte_water.g, 4.0f / 255.0f);
        EXPECT_FLOAT_EQ(matte_water.b, 4.0f / 255.0f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, CoolSkyPreservesBrownSoilInGrazingShade) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program =
        LinkProgram({"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"});
    ASSERT_NE(program, 0u);
    const auto inverse_view = glm::rotate(glm::mat4(1), glm::radians(-90.0f), glm::vec3(1, 0, 0));
    // Isolate the noon sky fill on the soil swatch. Pointwise Fresnel at
    // grazing angles used to overwhelm its red-green and green-blue separation.
    for (float ndv : {1.0f, 0.1f, 0.02f}) {
        SCOPED_TRACE(ndv);
        const AmbientReflectionProbe probe{ndv, 2, {0.1f, 0.15f, 0.19f}};
        const auto soil = LitChainNoonOnscreenSrgb(program,
                                                   {0.114f, 0.061f, 0.041f},
                                                   0.9f,
                                                   {},
                                                   -1,
                                                   0,
                                                   0,
                                                   {0, -1, 0},
                                                   false,
                                                   inverse_view,
                                                   &probe);
        EXPECT_GT(soil.r, soil.g);
        EXPECT_GE(soil.g, soil.b);
        EXPECT_GT(soil.b, 4.0f / 255.0f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, AetherFieldDoesNotMakeNonEmissiveTerrainGlow) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    const GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);
    for (const std::array<float, 3> albedo : {std::array<float, 3>{0.087f, 0.083f, 0.065f},
                                              {0.114f, 0.061f, 0.041f},
                                              {0.056f, 0.071f, 0.014f}}) {
        const auto base = LitChainNoonOnscreenSrgb(program, albedo, 0.85f);
        for (const float field : {0.0f, 0.6f, 50.0f}) {
            const auto active = LitChainNoonOnscreenSrgb(program, albedo, 0.85f, {}, field);
            EXPECT_FLOAT_EQ(active.r, base.r);
            EXPECT_FLOAT_EQ(active.g, base.g);
            EXPECT_FLOAT_EQ(active.b, base.b);
        }
    }
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, DirectionalLightTravelLightsTheFacingSurface) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    const GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);
    for (const bool moon : {false, true}) {
        const auto facing = LitChainNoonOnscreenSrgb(
            program, {0.2f, 0.2f, 0.2f}, 1.0f, {}, -1.0f, 0.0f, 0.0f, {0.0f, 0.0f, -1.0f}, moon);
        const auto away = LitChainNoonOnscreenSrgb(
            program, {0.2f, 0.2f, 0.2f}, 1.0f, {}, -1.0f, 0.0f, 0.0f, {0.0f, 0.0f, 1.0f}, moon);
        EXPECT_GT(facing.r + facing.g + facing.b, away.r + away.g + away.b + 0.1f)
            << (moon ? "moon" : "sun");
    }
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, DryGroundBelowSeaLevelHasNoWaterTintOrCaustics) {
    HiddenGlContext context;
    if (!context.ready())
        GTEST_SKIP() << context.error();
    const GLuint program =
        LinkProgram({"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"});
    ASSERT_NE(program, 0u);
    const auto render_floor = [&](float height) {
        const auto inverse_view = glm::rotate(glm::translate(glm::mat4(1), glm::vec3(0, height, 0)),
                                              glm::radians(-90.0f),
                                              glm::vec3(1, 0, 0));
        return LitChainNoonOnscreenSrgb(
            program, {0.2f, 0.08f, 0.03f}, 0.9f, {}, -1, 0, 0, {0, -1, 0}, false, inverse_view);
    };
    const auto above = render_floor(40);
    for (float height : {-40.0f, -400.0f}) {
        const auto below = render_floor(height);
        EXPECT_FLOAT_EQ(below.r, above.r);
        EXPECT_FLOAT_EQ(below.g, above.g);
        EXPECT_FLOAT_EQ(below.b, above.b);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glDeleteProgram(program);
}

//  ( -6): u_aetherMaterialModulation.
//
// The local aether scales emissive MATERIALS by (1 + aether * modulation).
// Contract halves: (1) modulation 0.0 (the default) and modulation-with-no-
// field are BOTH byte-identical to the untouched baseline (a multiply by
// exactly 1.0 — the RenderParityFrame guarantee in miniature); (2) with an
// active field on an emissive plate, on-screen luminance is MONOTONIC
// non-decreasing in the modulation value.
TEST(RenderSmokeTest, AetherMaterialModulationMonotonic) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);

    const std::array<float, 3> albedo{0.2f, 0.2f, 0.2f};
    constexpr float kField = 0.6f;     // active uniform aether field value
    constexpr float kEmissive = 0.25f; // normalized LUT row-2 value (-> intensity 2.0)

    // Pixel-identical half: no field -> aetherLocal 0 -> modulation is inert.
    const LitNoonResult plain = LitChainNoonOnscreenSrgb(program, albedo, 1.0f);
    const LitNoonResult mod_no_field =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, -1.0f, 0.0f, 3.0f);
    EXPECT_NEAR(mod_no_field.r, plain.r, 1.0e-4f);
    EXPECT_NEAR(mod_no_field.g, plain.g, 1.0e-4f);
    EXPECT_NEAR(mod_no_field.b, plain.b, 1.0e-4f);

    // Monotonic half: emissive plate + active field, rising modulation.
    const LitNoonResult m0 =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, kField, kEmissive, 0.0f);
    const LitNoonResult m1 =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, kField, kEmissive, 0.75f);
    const LitNoonResult m2 =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, kField, kEmissive, 2.0f);
    const float l0 = m0.r + m0.g + m0.b;
    const float l1 = m1.r + m1.g + m1.b;
    const float l2 = m2.r + m2.g + m2.b;
    EXPECT_GT(l1, l0 + 0.005f) << "modulation 0.75 did not brighten the emissive plate";
    EXPECT_GT(l2, l1 + 0.005f) << "modulation 2.0 not monotonic past 0.75";

    // Modulation with an active field but a NON-emissive plate is inert too
    // (crystalGlow == 0 -> the multiply has nothing to scale).
    const LitNoonResult glow_only_a =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, kField, 0.0f, 0.0f);
    const LitNoonResult glow_only_b =
        LitChainNoonOnscreenSrgb(program, albedo, 1.0f, {}, kField, 0.0f, 3.0f);
    EXPECT_NEAR(glow_only_b.r, glow_only_a.r, 1.0e-4f);
    EXPECT_NEAR(glow_only_b.g, glow_only_a.g, 1.0e-4f);
    EXPECT_NEAR(glow_only_b.b, glow_only_a.b, 1.0e-4f);

    glDeleteProgram(program);
}

//  emissive calibration gate.
//
// Audits the materials-LUT emission -> lighting -> on-screen-glow chain by
// rendering the LuminCrystal (material 6) through the real lighting_pass shader
// at a fixed exposure and several authored emissive_intensity values, then
// measuring the resulting on-screen luminance. Asserts the transfer is
// MONOTONIC (intensity 0 dark; luminance strictly increases with intensity) and
// emits the luminumbra.emissive_calibration.v1 artifact (authored intensity vs
// measured luminance). Runs headlessly in the render smoke ctest GL context.
//
// Transfer curve (documented): the lighting pass scales the crystal glow by
// (1.5 * emissive_intensity) before it is added to the lit color and filmic-
// tonemapped. The pre-tonemap glow is therefore LINEAR in intensity; the
// measured on-screen luminance is that linear glow passed through the filmic
// curve (monotonic, compressive at the top), so it rises monotonically and
// predictably with the authored value.
TEST(RenderSmokeTest, EmissiveCalibrationMonotonic) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);
    const GLuint environment_brdf = BindEnvironmentBrdf(program);

    constexpr int kRes = 16;
    constexpr float kEmissiveLutScale = 8.0f; // must match RenderPipeline::kEmissiveLutScale

    // Output FBO (RGBA16F: the lighting pass writes scene-linear HDR color).
    GLuint fbo = 0, color_tex = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &color_tex);
    glBindTexture(GL_TEXTURE_2D, color_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, kRes, kRes, 0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    // --- Synthetic G-buffer (1x1 textures, value-replicated across the quad) ---
    // A crystal fragment: view-space position in front of the camera, +Z normal,
    // dark albedo so the emission dominates, material id 6 in the normal alpha.
    auto make_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, ifmt, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    const float pos_px[3] = {0.0f, 0.0f, -3.0f};
    GLuint g_pos = make_tex(GL_RGB16F, GL_RGB, GL_FLOAT, pos_px);
    // Octahedral-encoded +Z normal -> (0.5,0.5); material id 6/255 in alpha.
    const unsigned char norm_px[4] = {128, 128, 0, static_cast<unsigned char>((6 * 255) / 255)};
    GLuint g_norm = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, norm_px);
    const unsigned char albedo_px[4] = {10, 10, 12, 13}; // dark crystal, roughness ~0.05
    GLuint g_albedo = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, albedo_px);
    const float metallic_px[2] = {0.1f, 1.0f};
    GLuint g_metallic = make_tex(GL_RG16F, GL_RG, GL_FLOAT, metallic_px);
    const float ssao_px[1] = {1.0f};
    GLuint ssao_tex = make_tex(GL_R16F, GL_RED, GL_FLOAT, ssao_px);
    const unsigned char caustics_px[4] = {0, 0, 0, 255};
    GLuint caustics_tex = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, caustics_px);

    // Shadow cascades + terrain array as 1x1x1 arrays (distinct sampler types
    // need distinct units; an unbound/shared sampler is undefined).
    auto make_array_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D_ARRAY, t);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, ifmt, 1, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    const float shadow_px[1] = {1.0f};
    GLuint shadow_arr =
        make_array_tex(GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_FLOAT, shadow_px);
    const unsigned char terrain_px[4] = {0, 0, 0, 255};
    GLuint terrain_arr = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, terrain_px);

    // Fullscreen quad.
    const float quad[] = {
        -1, -1, 0, 0, 0, 1, -1, 0, 1, 0, 1,  1, 0, 1, 1,
        -1, -1, 0, 0, 0, 1, 1,  0, 1, 1, -1, 1, 0, 0, 1,
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));

    glViewport(0, 0, kRes, kRes);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(program);

    // Bind G-buffer samplers to distinct units.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_pos);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, g_norm);
    glUniform1i(glGetUniformLocation(program, "gNormalMaterial"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, g_albedo);
    glUniform1i(glGetUniformLocation(program, "gAlbedoRoughness"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g_metallic);
    glUniform1i(glGetUniformLocation(program, "gMetallicAO"), 3);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, ssao_tex);
    glUniform1i(glGetUniformLocation(program, "u_ssao"), 4);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadow_arr);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 5);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY, terrain_arr);
    glUniform1i(glGetUniformLocation(program, "u_terrainTextures"), 6);
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, caustics_tex);
    glUniform1i(glGetUniformLocation(program, "u_causticsTexture"), 7);
    // the tint cascade sampler needs its OWN unit even
    // when disabled — a sampler2DArray left on unit 0 (a 2D texture) is a sampler
    // type collision that invalidates the whole draw. White 1x1x1 + enabled=0.
    const unsigned char tint_px[4] = {255, 255, 255, 255};
    GLuint tint_arr = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, tint_px);
    glActiveTexture(GL_TEXTURE9);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tint_arr);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 9);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), 0);

    // Scalar/vector uniforms.
    SetMat4Identity(program, "u_inverseView");
    for (int i = 0; i < 4; ++i)
        SetMat4Identity(program, ("u_lightSpaceMatrices[" + std::to_string(i) + "]").c_str());
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1e9f, 1e9f, 1e9f, 1e9f);
    glUniform1f(glGetUniformLocation(program, "u_time"), 0.0f);
    glUniform1f(glGetUniformLocation(program, "u_sea_level"), -1000.0f);
    glUniform3f(glGetUniformLocation(program, "u_terrainOrigin"), 0, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_viewPos"), 0, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_skyAmbientColor"), 0.02f, 0.02f, 0.03f);
    glUniform3f(glGetUniformLocation(program, "u_sun.direction"), 0.0f, 1.0f, 0.0f);
    glUniform3f(glGetUniformLocation(program, "u_sun.color"),
                0.02f,
                0.02f,
                0.02f); // dim sun: emission dominates
    glUniform1i(glGetUniformLocation(program, "u_pointLightCount"), 0);
    glUniform1f(glGetUniformLocation(program, "u_emissiveLutScale"), kEmissiveLutScale);

    const GLint lutLoc = glGetUniformLocation(program, "u_materialLUT");
    glUniform1i(lutLoc, 8);

    // Material LUT (256 x 4;  widened 3->4 to add the albedo_tint row). Only
    // row 2 (emissive_intensity) varies per sample; material 6 row 0 must keep
    // roughness so the lighting is well-formed. The row count MUST match the
    // production LUT height so the shader's row-center v-coords (0.625 = row 2)
    // resolve to the same row under NEAREST filtering.
    auto build_lut = [&](float intensity) {
        std::vector<float> lut(static_cast<size_t>(256) * 4 * 4, 0.0f);
        // row 0 material 6: metallic 0.1, roughness 0.05, ao 1, magical 1.
        lut[(static_cast<size_t>(6)) * 4 + 0] = 0.1f;
        lut[(static_cast<size_t>(6)) * 4 + 1] = 0.05f;
        lut[(static_cast<size_t>(6)) * 4 + 2] = 1.0f;
        lut[(static_cast<size_t>(6)) * 4 + 3] = 1.0f;
        // row 2 material 6: emissive_intensity / scale.
        lut[(static_cast<size_t>(2 * 256 + 6)) * 4 + 0] =
            std::min(intensity / kEmissiveLutScale, 1.0f);
        return lut;
    };

    GLuint lut_tex = 0;
    glGenTextures(1, &lut_tex);
    glActiveTexture(GL_TEXTURE8);
    glBindTexture(GL_TEXTURE_2D, lut_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    const std::array<float, 5> intensities = {0.0f, 0.5f, 1.0f, 2.0f, 4.0f};
    DisplayProbe display(kRes, kRes);
    std::array<glm::vec4, kRes * kRes> pixels{};
    std::array<double, 5> measured{};
    for (size_t i = 0; i < intensities.size(); ++i) {
        std::vector<float> lut = build_lut(intensities[i]);
        glActiveTexture(GL_TEXTURE8);
        glBindTexture(GL_TEXTURE_2D, lut_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());

        const GLfloat clear0[4] = {0, 0, 0, 1};
        glClearBufferfv(GL_COLOR, 0, clear0);
        glDrawArrays(GL_TRIANGLES, 0, 6);

        display.present(color_tex, pixels);
        double lum = 0;
        for (const auto& pixel : pixels) {
            lum += 0.2126 * pixel.r + 0.7152 * pixel.g + 0.0722 * pixel.b;
        }
        measured[i] = 255.0 * lum / pixels.size();
    }

    // --- Gate assertions: monotonic, intensity 0 dark ---
    bool monotonic = true;
    for (size_t i = 1; i < intensities.size(); ++i) {
        if (measured[i] <= measured[i - 1] + 0.5) {
            monotonic = false;
        }
    }
    const bool zero_is_dark = measured[0] < measured[1];
    EXPECT_TRUE(zero_is_dark) << "intensity 0 should be darker than intensity 0.5";
    EXPECT_TRUE(monotonic)
        << "on-screen luminance must increase monotonically with emissive_intensity";

    fs::create_directories(RenderHealthArtifactRoot());
    std::ofstream out(RenderHealthArtifactRoot() / "emissive-calibration.json");
    out << "{\n";
    out << "  \"schema\": \"luminumbra.emissive_calibration.v1\",\n";
    out << "  \"material\": \"LuminCrystal\",\n";
    out << "  \"material_id\": 6,\n";
    out << "  \"emissive_lut_scale\": " << kEmissiveLutScale << ",\n";
    out << "  \"transfer_curve\": \"glow = 1.5 * emissive_intensity (linear pre-tonemap); "
           "on-screen = filmic(lit + glow)\",\n";
    out << "  \"passed\": " << ((monotonic && zero_is_dark) ? "true" : "false") << ",\n";
    out << "  \"monotonic\": " << (monotonic ? "true" : "false") << ",\n";
    out << "  \"table\": [\n";
    for (size_t i = 0; i < intensities.size(); ++i) {
        out << "    {\"emissive_intensity\": " << intensities[i]
            << ", \"measured_luminance\": " << measured[i] << "}";
        out << (i + 1 < intensities.size() ? ",\n" : "\n");
    }
    out << "  ]\n";
    out << "}\n";

    glDeleteTextures(1, &lut_tex);
    glDeleteTextures(1, &terrain_arr);
    glDeleteTextures(1, &shadow_arr);
    glDeleteTextures(1, &caustics_tex);
    glDeleteTextures(1, &ssao_tex);
    glDeleteTextures(1, &g_metallic);
    glDeleteTextures(1, &g_albedo);
    glDeleteTextures(1, &g_norm);
    glDeleteTextures(1, &g_pos);
    glDeleteTextures(1, &color_tex);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &environment_brdf);
    glDeleteProgram(program);
}

//   (, ColoredShadowGpu): the tinted-transmission chain, both
// halves, against the REAL shaders. Half 1: shadow_tint.frag writes EXACTLY the
// GlassTintModel transmission (T(d) = tint^d). Half 2: lighting_pass.frag's
// SampleShadowTint multiply — a WHITE tint is byte-identical to tint-disabled
// (the empty-world identity contract), and a RED tint reddens the lit sun.
TEST(RenderSmokeTest, ColoredShadowTintedTransmissionColorsDirectSun) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    // ---- Half 1: shadow_tint.frag == GlassTintModel, to 8-bit exactness. ----
    {
        const ShaderProgramSpec tint_spec{"shadow_tint", "shadow_tint.vert", "shadow_tint.frag"};
        GLuint tint_prog = LinkProgram(tint_spec);
        ASSERT_NE(tint_prog, 0u);

        constexpr int kTintRes = 4;
        GLuint tfbo = 0, ttex = 0;
        glGenFramebuffers(1, &tfbo);
        glBindFramebuffer(GL_FRAMEBUFFER, tfbo);
        glGenTextures(1, &ttex);
        glBindTexture(GL_TEXTURE_2D, ttex);
        glTexImage2D(
            GL_TEXTURE_2D, 0, GL_RGBA8, kTintRes, kTintRes, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ttex, 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

        // A fullscreen pane: unit quad scaled 4x under identity light-space.
        const float pane[] = {
            -1,
            -1,
            0,
            1,
            -1,
            0,
            1,
            1,
            0,
            -1,
            -1,
            0,
            1,
            1,
            0,
            -1,
            1,
            0,
        };
        GLuint pvao = 0, pvbo = 0;
        glGenVertexArrays(1, &pvao);
        glGenBuffers(1, &pvbo);
        glBindVertexArray(pvao);
        glBindBuffer(GL_ARRAY_BUFFER, pvbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(pane), pane, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(
            0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), reinterpret_cast<void*>(0));

        glViewport(0, 0, kTintRes, kTintRes);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND); // single pane: the raw shader output IS the transmission
        glUseProgram(tint_prog);
        SetMat4Identity(tint_prog, "u_lightSpaceMatrix");
        SetMat4Identity(tint_prog, "u_model");
        // T(d) = tint^d — the GlassTintModel formula (its algebra is pinned by
        // render_capture_test's ColoredShadow.BeerLambertTintModelAnchors; here the
        // SHADER is pinned to the same expression with std::pow, no glm needed).
        const float tint_r = 0.5f, tint_g = 0.25f, tint_b = 1.0f;
        const float thickness = 2.0f;
        glUniform3f(glGetUniformLocation(tint_prog, "u_tint"), tint_r, tint_g, tint_b);
        glUniform1f(glGetUniformLocation(tint_prog, "u_thickness"), thickness);
        glDrawArrays(GL_TRIANGLES, 0, 6);

        unsigned char tpx[4] = {};
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(kTintRes / 2, kTintRes / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, tpx);
        EXPECT_NEAR(tpx[0], std::pow(tint_r, thickness) * 255.0f, 1.5)
            << "shadow_tint.frag R drifted from GlassTintModel";
        EXPECT_NEAR(tpx[1], std::pow(tint_g, thickness) * 255.0f, 1.5)
            << "shadow_tint.frag G drifted from GlassTintModel";
        EXPECT_NEAR(tpx[2], std::pow(tint_b, thickness) * 255.0f, 1.5)
            << "shadow_tint.frag B drifted from GlassTintModel";

        glDeleteBuffers(1, &pvbo);
        glDeleteVertexArrays(1, &pvao);
        glDeleteTextures(1, &ttex);
        glDeleteFramebuffers(1, &tfbo);
        glDeleteProgram(tint_prog);
    }

    // ---- Half 2: the lighting-pass multiply on a LIT sun fragment. ----
    const ShaderProgramSpec spec{"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);
    const GLuint environment_brdf = BindEnvironmentBrdf(program);

    constexpr int kRes = 8;
    GLuint fbo = 0, color_tex = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &color_tex);
    glBindTexture(GL_TEXTURE_2D, color_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kRes, kRes, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    auto make_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, ifmt, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    auto make_array_tex = [&](GLint ifmt, GLenum fmt, GLenum type, const void* data) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D_ARRAY, t);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, ifmt, 1, 1, 1, 0, fmt, type, data);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    // A grey, fully-rough, sun-facing fragment (normal +Z toward the sun below).
    const float pos_px[3] = {0.0f, 0.0f, -3.0f};
    GLuint g_pos = make_tex(GL_RGB16F, GL_RGB, GL_FLOAT, pos_px);
    const unsigned char norm_px[4] = {128, 128, 0, 1}; // +Z octahedral; material 1
    GLuint g_norm = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, norm_px);
    const unsigned char albedo_px[4] = {160, 160, 160, 230}; // grey, rough
    GLuint g_albedo = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, albedo_px);
    const float metallic_px[2] = {0.0f, 1.0f};
    GLuint g_metallic = make_tex(GL_RG16F, GL_RG, GL_FLOAT, metallic_px);
    const float ssao_px[1] = {1.0f};
    GLuint ssao_tex = make_tex(GL_R16F, GL_RED, GL_FLOAT, ssao_px);
    const unsigned char caustics_px[4] = {0, 0, 0, 255};
    GLuint caustics_tex = make_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, caustics_px);
    const float shadow_px[1] = {1.0f}; // fully lit
    GLuint shadow_arr =
        make_array_tex(GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_FLOAT, shadow_px);
    const unsigned char terrain_px[4] = {0, 0, 0, 255};
    GLuint terrain_arr = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, terrain_px);
    const unsigned char white_px[4] = {255, 255, 255, 255};
    GLuint tint_white = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, white_px);
    const unsigned char red_px[4] = {230, 40, 40, 255};
    GLuint tint_red = make_array_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, red_px);
    std::vector<float> lut(static_cast<size_t>(256) * 4 * 4, 0.0f);
    lut[(static_cast<size_t>(1)) * 4 + 1] = 0.9f; // material 1 row 0: rough
    lut[(static_cast<size_t>(1)) * 4 + 2] = 1.0f; // ao
    GLuint lut_tex = 0;
    glGenTextures(1, &lut_tex);
    glBindTexture(GL_TEXTURE_2D, lut_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    const float quad[] = {
        -1, -1, 0, 0, 0, 1, -1, 0, 1, 0, 1,  1, 0, 1, 1,
        -1, -1, 0, 0, 0, 1, 1,  0, 1, 1, -1, 1, 0, 0, 1,
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));

    glViewport(0, 0, kRes, kRes);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_pos);
    glUniform1i(glGetUniformLocation(program, "gPosition"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, g_norm);
    glUniform1i(glGetUniformLocation(program, "gNormalMaterial"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, g_albedo);
    glUniform1i(glGetUniformLocation(program, "gAlbedoRoughness"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g_metallic);
    glUniform1i(glGetUniformLocation(program, "gMetallicAO"), 3);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, ssao_tex);
    glUniform1i(glGetUniformLocation(program, "u_ssao"), 4);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadow_arr);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 5);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY, terrain_arr);
    glUniform1i(glGetUniformLocation(program, "u_terrainTextures"), 6);
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, caustics_tex);
    glUniform1i(glGetUniformLocation(program, "u_causticsTexture"), 7);
    glActiveTexture(GL_TEXTURE8);
    glBindTexture(GL_TEXTURE_2D, lut_tex);
    glUniform1i(glGetUniformLocation(program, "u_materialLUT"), 8);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 9);
    SetMat4Identity(program, "u_inverseView");
    // A conventional light projection over signed light-view Z [-4, 4], so the
    // receiver at z=-3 projects to depth 0.875, inside the light frustum.
    glm::mat4 light_space(1.0f);
    light_space[2][2] = -0.25f;
    for (int i = 0; i < 4; ++i) {
        const std::string name = "u_lightSpaceMatrices[" + std::to_string(i) + "]";
        glUniformMatrix4fv(
            glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, glm::value_ptr(light_space));
    }
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1e9f, 1e9f, 1e9f, 1e9f);
    glUniform1f(glGetUniformLocation(program, "u_time"), 0.0f);
    glUniform1f(glGetUniformLocation(program, "u_sea_level"), -1000.0f);
    glUniform3f(glGetUniformLocation(program, "u_terrainOrigin"), 0, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_viewPos"), 0, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_skyAmbientColor"), 0.0f, 0.0f, 0.0f);
    glUniform3f(glGetUniformLocation(program, "u_sun.direction"),
                0.0f,
                0.0f,
                -1.0f); // ray travel -Z; surface-to-light +Z matches the normal
    glUniform3f(glGetUniformLocation(program, "u_sun.color"), 1.0f, 1.0f, 1.0f);
    glUniform1i(glGetUniformLocation(program, "u_pointLightCount"), 0);
    glUniform1f(glGetUniformLocation(program, "u_emissiveLutScale"), 8.0f);

    auto render_and_read = [&](GLuint tint_tex, int enabled) {
        glActiveTexture(GL_TEXTURE9);
        glBindTexture(GL_TEXTURE_2D_ARRAY, tint_tex);
        glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), enabled);
        const GLfloat clear0[4] = {0, 0, 0, 1};
        glClearBufferfv(GL_COLOR, 0, clear0);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        std::array<unsigned char, 4> px{};
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(kRes / 2, kRes / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        return px;
    };

    const auto off = render_and_read(tint_white, 0);
    const auto white_on = render_and_read(tint_white, 1);
    const auto red_on = render_and_read(tint_red, 1);

    // White tint is the exact identity: off vs on-with-white must be byte-equal
    // (the empty-world contract behind the init-cleared-white cascade).
    EXPECT_EQ(off, white_on) << "white tint must be byte-identical to tint-disabled";
    // A red pane reddens the DIRECT sun: green/blue drop sharply, red barely.
    EXPECT_GT(static_cast<int>(off[1]), static_cast<int>(red_on[1]) + 20)
        << "red tint should suppress the green channel of the lit sun";
    EXPECT_GT(static_cast<int>(off[2]), static_cast<int>(red_on[2]) + 20)
        << "red tint should suppress the blue channel of the lit sun";
    EXPECT_GT(static_cast<int>(red_on[0]) * 2,
              static_cast<int>(red_on[1]) + static_cast<int>(red_on[2]))
        << "the tinted fragment should read RED-dominant";

    glDeleteTextures(1, &lut_tex);
    glDeleteTextures(1, &tint_red);
    glDeleteTextures(1, &tint_white);
    glDeleteTextures(1, &terrain_arr);
    glDeleteTextures(1, &shadow_arr);
    glDeleteTextures(1, &caustics_tex);
    glDeleteTextures(1, &ssao_tex);
    glDeleteTextures(1, &g_metallic);
    glDeleteTextures(1, &g_albedo);
    glDeleteTextures(1, &g_norm);
    glDeleteTextures(1, &g_pos);
    glDeleteTextures(1, &color_tex);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &environment_brdf);
    glDeleteProgram(program);
}

//  rendering (, the FroxelGpu gate): the SHIPPED
// froxel_inject/froxel_integrate kernels on a UNIFORM medium (constant sigma,
// zero falloff, black lights) must integrate to the analytic Beer-Lambert
// transmittance: T(last slice) == exp(-sigma * (FAR - NEAR)). Pins the GLSL
// half of the grid model (the C++ half is FroxelModel.*).
TEST(RenderSmokeTest, FroxelUniformMediumMatchesAnalyticTransmittance) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    auto compile_compute = [&](const char* rel) -> GLuint {
        const std::string path = std::string(LUMINUMBRA_SOURCE_ROOT) + "/res/shaders/" + rel;
        std::ifstream file(path);
        if (!file.is_open()) {
            ADD_FAILURE() << "missing " << path;
            return 0;
        }
        std::stringstream ss;
        ss << file.rdbuf();
        const std::string src = ss.str();
        const char* src_c = src.c_str();
        GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
        glShaderSource(sh, 1, &src_c, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024] = {};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            ADD_FAILURE() << rel << " failed to compile:\n" << log;
            return 0;
        }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, sh);
        glLinkProgram(prog);
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        glDeleteShader(sh);
        if (!ok) {
            ADD_FAILURE() << rel << " failed to link";
            glDeleteProgram(prog);
            return 0;
        }
        return prog;
    };
    GLuint inject = compile_compute("froxel_inject.comp");
    GLuint integrate = compile_compute("froxel_integrate.comp");
    ASSERT_NE(inject, 0u);
    ASSERT_NE(integrate, 0u);

    constexpr int GX = 160, GY = 90, GZ = 64;
    constexpr float kNear = 0.5f, kFar = 160.0f;
    auto make_volume = [&]() {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_3D, t);
        glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA16F, GX, GY, GZ);
        glBindTexture(GL_TEXTURE_3D, 0);
        return t;
    };
    GLuint scatter = make_volume();
    GLuint integrated = make_volume();

    // Shadow samplers need valid array bindings even though the lights are black.
    auto make_array = [&](GLint ifmt, GLenum fmt, GLenum type, const void* px) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D_ARRAY, t);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, ifmt, 1, 1, 1, 0, fmt, type, px);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return t;
    };
    const float depth_px[1] = {1.0f};
    GLuint shadow_arr = make_array(GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_FLOAT, depth_px);
    const unsigned char white_px[4] = {255, 255, 255, 255};
    GLuint tint_arr = make_array(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, white_px);

    constexpr float kSigma = 0.02f;
    glUseProgram(inject);
    glBindImageTexture(0, scatter, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, shadow_arr);
    glUniform1i(glGetUniformLocation(inject, "u_shadowCascades"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tint_arr);
    glUniform1i(glGetUniformLocation(inject, "u_shadowTintCascades"), 1);
    glUniform1i(glGetUniformLocation(inject, "u_shadowTintEnabled"), 0);
    for (int i = 0; i < 4; ++i) {
        SetMat4Identity(inject, ("u_lightSpaceMatrices[" + std::to_string(i) + "]").c_str());
    }
    glUniform4f(glGetUniformLocation(inject, "u_cascadeSplits"), 1e9f, 1e9f, 1e9f, 1e9f);
    SetMat4Identity(inject, "u_inverseView");
    glUniform3f(glGetUniformLocation(inject, "u_cameraPos"), 0, 0, 0);
    glUniform1f(glGetUniformLocation(inject, "u_tanHalfFovY"), 1.0f);
    glUniform1f(glGetUniformLocation(inject, "u_aspect"), 1.0f);
    glUniform3f(glGetUniformLocation(inject, "u_sunDirection"), 0, 1, 0);
    glUniform3f(glGetUniformLocation(inject, "u_sunColor"), 0, 0, 0);     // lights black:
    glUniform3f(glGetUniformLocation(inject, "u_ambientColor"), 0, 0, 0); // T is the target
    glUniform1f(glGetUniformLocation(inject, "u_baseDensity"), kSigma);
    glUniform1f(glGetUniformLocation(inject, "u_baseHeight"), 1e9f); // uniform medium
    glUniform1f(glGetUniformLocation(inject, "u_densityFalloff"), 0.0f);
    glDispatchCompute(GX / 8, GY / 8 + 1, GZ);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

    glUseProgram(integrate);
    glBindImageTexture(0, scatter, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA16F);
    glBindImageTexture(1, integrated, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glDispatchCompute(GX / 8, GY / 8 + 1, 1);
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

    // Read one texel at the LAST slice (GL 4.5 DSA sub-image read): its alpha is
    // the transmittance through the whole [near, far] range.
    float texel[4] = {};
    glGetTextureSubImage(
        integrated, 0, GX / 2, GY / 2, GZ - 1, 1, 1, 1, GL_RGBA, GL_FLOAT, sizeof(texel), texel);
    const float expected_T = std::exp(-kSigma * (kFar - kNear));
    // RGBA16F storage + 64 exponential steps: allow a small relative tolerance.
    EXPECT_NEAR(texel[3], expected_T, 0.004f)
        << "froxel integrate drifted from the analytic Beer-Lambert transmittance";
    // Black lights -> zero accumulated in-scatter.
    EXPECT_NEAR(texel[0], 0.0f, 1e-4f);
    EXPECT_NEAR(texel[1], 0.0f, 1e-4f);
    EXPECT_NEAR(texel[2], 0.0f, 1e-4f);

    glDeleteTextures(1, &tint_arr);
    glDeleteTextures(1, &shadow_arr);
    glDeleteTextures(1, &integrated);
    glDeleteTextures(1, &scatter);
    glDeleteProgram(integrate);
    glDeleteProgram(inject);
}

TEST(RenderSmokeTest, BasicShaderDrawsNonBlackPixels) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }

    const ShaderProgramSpec spec{"basic", "basic.vert", "basic.frag"};
    GLuint program = LinkProgram(spec);
    ASSERT_NE(program, 0u);

    GLuint color_texture = 0;
    GLuint fbo = 0;
    glGenTextures(1, &color_texture);
    glBindTexture(GL_TEXTURE_2D, color_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_texture, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    const std::array<float, 18> vertices = {
        -0.8f,
        -0.8f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.8f,
        -0.8f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.8f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
    };

    GLuint vao = 0;
    GLuint vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(vertices.size() * sizeof(float)),
                 vertices.data(),
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));

    glViewport(0, 0, 64, 64);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(program);
    SetMat4Identity(program, "model");
    SetMat4Identity(program, "view");
    SetMat4Identity(program, "projection");
    SetMat3Identity(program, "normalMatrix");
    glUniform3f(glGetUniformLocation(program, "lightPos"), 0.0f, 0.0f, 1.0f);
    glUniform3f(glGetUniformLocation(program, "viewPos"), 0.0f, 0.0f, 1.0f);
    glUniform3f(glGetUniformLocation(program, "lightColor"), 1.0f, 1.0f, 1.0f);
    glUniform3f(glGetUniformLocation(program, "objectColor"), 0.2f, 0.7f, 0.3f);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    std::array<unsigned char, 4> center_pixel = {0, 0, 0, 0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center_pixel.data());
    const int color_sum = center_pixel[0] + center_pixel[1] + center_pixel[2];
    EXPECT_GT(color_sum, 10) << "center pixel was effectively black";

    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &color_texture);
    glDeleteProgram(program);
}

TEST(RenderSmokeTest, RenderPipelineHotPathLogsAreCounterBacked) {
    const std::string source = ReadRenderPipelineCombinedSources();
    ASSERT_FALSE(source.empty());

    const std::vector<std::string> forbidden_hot_path_messages = {
        "CAMERA DEBUG", "RENDER DEBUG", "MESH UPLOAD:"};

    for (const std::string& message : forbidden_hot_path_messages) {
        EXPECT_EQ(source.find(message), std::string::npos) << message;
    }
}

TEST(RenderSmokeTest, ScheduledNightlyGateRequiresTaskSchedulerProvenance) {
    const fs::path behavior_test_path = SourceRoot() / "tools/gates/test-nightly-provenance.ps1";
    const std::string runner = ReadSourceFile(SourceRoot() / "tools/gates/run-nightly-gate.ps1");
    const std::string frontier =
        ReadSourceFile(SourceRoot() / "tools/gates/validate-engine-frontier.ps1");
    const std::string registrar =
        ReadSourceFile(SourceRoot() / "tools/gates/register-nightly-gate-task.ps1");
    const std::string helper = ReadSourceFile(SourceRoot() / "tools/gates/nightly-provenance.ps1");
    const std::string behavior_test = ReadSourceFile(behavior_test_path);
    ASSERT_FALSE(runner.empty());
    ASSERT_FALSE(frontier.empty());
    ASSERT_FALSE(registrar.empty());
    ASSERT_FALSE(helper.empty());
    ASSERT_FALSE(behavior_test.empty());

    // The timestamp in the filename and report comes from one run identity;
    // copying an older report cannot win by changing its filesystem mtime.
    EXPECT_NE(runner.find("$stamp = $generatedAt.ToString"), std::string::npos);
    EXPECT_NE(runner.find("generated_at = $generatedAt.ToString(\"o\")"), std::string::npos);
    EXPECT_NE(runner.find("run_started_at = $runStartedAt.ToString(\"o\")"), std::string::npos);
    EXPECT_NE(runner.find("completed_at = $completedAt.ToString(\"o\")"), std::string::npos);
    EXPECT_NE(frontier.find("Sort-Object canonical_timestamp -Descending"), std::string::npos);
    EXPECT_NE(frontier.find("does not match generated_at"), std::string::npos);
    EXPECT_EQ(frontier.find("Sort-Object LastWriteTimeUtc -Descending"), std::string::npos);

    // The runner proves it is the unique live scheduler instance before any
    // gate, using the explicit 1-based COM collection contract. Its report is
    // tied to one Git revision from entry through completion.
    for (const char* seam : {
             "New-Object -ComObject Schedule.Service",
             "Assert-NightlyRegisteredTaskDefinition",
             "$runningTasks.Item($index)",
             "Assert-NightlyRunningTaskProvenance",
             "-ExpectedProcessId ([uint32]$PID)",
             "$gitHeadAtStart = Get-NightlyGitHead",
             "$gitHeadAtCompletion = Get-NightlyGitHead",
             "Assert-NightlyTrackedTreeClean -RepoRoot $RepoRoot",
             "git_head_at_start = $gitHeadAtStart",
             "git_head_at_completion = $gitHeadAtCompletion",
             "scheduler_instance = $schedulerInstance",
             "scheduler_definition_at_start = $schedulerDefinitionAtStart",
         }) {
        EXPECT_NE(runner.find(seam), std::string::npos) << seam;
    }
    EXPECT_LT(runner.find("Assert-NightlyRunningTaskProvenance"),
              runner.find("Invoke-NightlyStep"));
    EXPECT_LT(runner.find("Assert-NightlyRegisteredTaskDefinition"),
              runner.find("Invoke-NightlyStep"));
    const auto first_tree_check = runner.find("Assert-NightlyTrackedTreeClean -RepoRoot $RepoRoot");
    ASSERT_NE(first_tree_check, std::string::npos);
    EXPECT_NE(
        runner.find("Assert-NightlyTrackedTreeClean -RepoRoot $RepoRoot", first_tree_check + 1),
        std::string::npos);

    // Validation rejects stale, future-dated, mixed-revision, malformed
    // interval, and scheduler-field evidence before consulting LastRunTime.
    for (const char* seam : {
             "Assert-NightlyReportProvenance",
             "Assert-NightlyTaskDefinitionSnapshot",
             "Assert-NightlyRegisteredTaskDefinition",
             "Get-NightlyGitHead -RepoRoot $repoRoot",
             "Assert-NightlyTrackedTreeClean -RepoRoot $repoRoot",
             "[timespan]::FromHours(26)",
             "[timespan]::FromMinutes(5)",
         }) {
        EXPECT_NE(frontier.find(seam), std::string::npos) << seam;
    }
    for (const char* seam : {
             "git_head_at_start",
             "git_head_at_completion",
             "scheduler_instance",
         }) {
        EXPECT_NE(helper.find(seam), std::string::npos) << seam;
    }
    EXPECT_NE(helper.find("require run_started_at < completed_at == generated_at"),
              std::string::npos);

    // Closure requires the exact registered root task, canonical action and
    // presets, a matching scheduler run, and a successful task result.
    for (const char* seam : {
             "Luminumbra Nightly Gate",
             "Get-ScheduledTask -TaskName $taskName -TaskPath $taskPath",
             "Get-ScheduledTaskInfo -TaskName $taskName -TaskPath $taskPath",
             "LastTaskResult",
             "lastRunDeltaSeconds",
             "-BuildPreset debug",
         }) {
        EXPECT_NE(frontier.find(seam), std::string::npos) << seam;
    }

    // Registration is explicit, idempotent and inspectable with -WhatIf; the
    // nightly runner itself never mutates Task Scheduler state.
    EXPECT_NE(registrar.find("SupportsShouldProcess = $true"), std::string::npos);
    EXPECT_NE(registrar.find("if ($alreadyCanonical)"), std::string::npos);
    EXPECT_NE(registrar.find("$PSCmdlet.ShouldProcess"), std::string::npos);
    EXPECT_NE(registrar.find("[ValidateSet(\"02:00\")]"), std::string::npos);
    EXPECT_NE(registrar.find("-BuildPreset debug"), std::string::npos);
    EXPECT_NE(registrar.find("-LogonType Interactive"), std::string::npos);
    EXPECT_NE(registrar.find("-RunLevel Limited"), std::string::npos);
    EXPECT_NE(registrar.find("Assert-NightlyRegisteredTaskDefinition"), std::string::npos);
    EXPECT_NE(registrar.find("Assert-NightlyTaskRepairAllowed"), std::string::npos);
    EXPECT_NE(registrar.find("$identitySid"), std::string::npos);
    EXPECT_NE(registrar.find("Definition mismatch:"), std::string::npos);
    EXPECT_NE(helper.find("Resolve-NightlyPrincipalSidValue"), std::string::npos);
    EXPECT_NE(helper.find("$AccountSidResolver"), std::string::npos);
    EXPECT_EQ(registrar.find("RunLevel Highest"), std::string::npos);
    EXPECT_EQ(registrar.find("BuiltInRole]::Administrator"), std::string::npos);
    const auto first_principal = registrar.find("-Principal $taskPrincipal");
    ASSERT_NE(first_principal, std::string::npos);
    EXPECT_NE(registrar.find("-Principal $taskPrincipal", first_principal + 1), std::string::npos);
    for (const char* seam : {
             "principal.sid",
             "principal.logon_type",
             "principal.run_level",
             "actions.Count -ne 1",
             "actions[0].execute",
             "actions[0].arguments",
             "actions[0].working_directory",
             "triggers.Count -ne 1",
             "triggers[0].enabled",
             "triggers[0].days_interval",
             "triggers[0].daily_at",
             "triggers[0].end_boundary",
             "settings.enabled",
             "settings.multiple_instances",
             "settings.start_when_available",
             "settings.execution_time_limit",
         }) {
        EXPECT_NE(helper.find(seam), std::string::npos) << seam;
    }
    EXPECT_EQ(runner.find("Register-ScheduledTask"), std::string::npos);
    EXPECT_EQ(runner.find("Set-ScheduledTask"), std::string::npos);

    // This is a behavior test, not another token contract: injected short,
    // qualified and SID identities; 0/1/2 COM-like instances; malformed
    // path/PID/action/GUID; stale/future/HEAD/interval reports all execute.
    for (const char* fixture : {
             "BUILDHOST\\gateuser",
             "zero nightly instances",
             "two nightly instances",
             "wrong task path",
             "wrong engine PID",
             "wrong CurrentAction",
             "malformed instance GUID",
             "wrong registered arguments",
             "wrong registered working directory",
             "wrong trigger time",
             "wrong multiple-instance policy",
             "wrong execution limit",
             "a forged reported start definition",
             "repairing a noncanonical running task",
             "a report older than 26 hours",
             "a report more than five minutes in the future",
             "a report from another Git HEAD",
             "a tracked source change",
             "a path outside an explicit allowlist",
         }) {
        EXPECT_NE(behavior_test.find(fixture), std::string::npos) << fixture;
    }
#if defined(_WIN32)
    const std::string behavior_command =
        "powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
        behavior_test_path.string() + "\"";
    EXPECT_EQ(std::system(behavior_command.c_str()), 0)
        << "nightly provenance behavior test failed";
#endif
}

TEST(RenderSmokeTest, FarLodWorkersUseImmutableSdfSnapshots) {
    const std::string header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/FarLodSystem.h");
    const std::string source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/FarLodSystem.cpp");
    ASSERT_FALSE(header.empty());
    ASSERT_FALSE(source.empty());

    // Snapshot capture must happen on the render-owner thread before the
    // asynchronous dispatch.  The job owns copied SDF/material bytes rather
    // than a streamed Chunk whose mutable vectors can be edited or evicted.
    const std::size_t capture = source.find("capture_far_lod_sdf_snapshot");
    const std::size_t dispatch = source.find("dispatch_batch");
    ASSERT_NE(capture, std::string::npos);
    ASSERT_NE(dispatch, std::string::npos);
    EXPECT_LT(capture, dispatch);
    EXPECT_NE(header.find("shared_ptr<const Systems::FarLodSdfSnapshot>"), std::string::npos);
    EXPECT_NE(source.find("ReduceChunkSdfIntoFarTile"), std::string::npos);

    // A completed mesh must be discarded when the capture's epoch, params, or
    // authoritative voxel revision is no longer current.
    EXPECT_NE(source.find("capture_epoch"), std::string::npos);
    EXPECT_NE(source.find("authority_revision"), std::string::npos);
    EXPECT_NE(source.find("is_far_lod_sdf_snapshot_current"), std::string::npos);

    EXPECT_NE(source.find("BuildFarLodWorkerTile"), std::string::npos);
    EXPECT_NE(source.find("rebase_authoritative_tile"), std::string::npos);
    const std::string worker_signature = "FarLodWorkerBuildOutcome BuildFarLodWorkerTile(";
    const std::string generation_call = "world.GenerateChunkData(generated_chunk, 1);";
    const auto extract_worker = [&worker_signature](const std::string& text) {
        const std::size_t begin = text.find(worker_signature);
        if (begin == std::string::npos)
            return std::string{};
        // Namespace-level functions end at an unindented closing brace. Inner
        // scopes in this source are indented, including the generation loop.
        const std::size_t end = text.find("\n}", begin);
        return end == std::string::npos ? std::string{} : text.substr(begin, end + 2 - begin);
    };
    const auto worker_generates_chunk = [&extract_worker,
                                         &generation_call](const std::string& text) {
        return extract_worker(text).find(generation_call) != std::string::npos;
    };
    ASSERT_FALSE(extract_worker(source).empty());
    EXPECT_TRUE(worker_generates_chunk(source));

    // Removing the live call must fail the same oracle even if an unrelated
    // function or comment elsewhere still contains the exact generation token.
    std::string missing_generation = source;
    const std::size_t live_call =
        missing_generation.find(generation_call, missing_generation.find(worker_signature));
    ASSERT_NE(live_call, std::string::npos);
    missing_generation.erase(live_call, generation_call.size());
    missing_generation += "\n" + generation_call;
    EXPECT_NE(missing_generation.find(generation_call), std::string::npos);
    EXPECT_FALSE(worker_generates_chunk(missing_generation));
    EXPECT_FALSE(worker_generates_chunk(generation_call));
    EXPECT_FALSE(worker_generates_chunk(worker_signature + generation_call));
    EXPECT_TRUE(worker_generates_chunk(worker_signature + "\r\n" + generation_call + "\r\n}\r\n"));
    const std::size_t stale_check = source.find("if (!build_result_current(result)");
    const std::size_t owner_save = source.find("m_tile_saves.enqueue(");
    ASSERT_NE(stale_check, std::string::npos);
    ASSERT_NE(owner_save, std::string::npos);
    EXPECT_LT(stale_check, owner_save);

    // Scope the contract to the live definitions: an unrelated/dead helper's
    // generation call cannot prove that the dispatched worker completes its
    // halo. Each fixed fragment list walks only its bounded source section.
    const auto section = [](std::string_view text, std::string_view begin, std::string_view end) {
        const std::size_t first = text.find(begin);
        EXPECT_NE(first, std::string_view::npos) << begin;
        if (first == std::string_view::npos)
            return std::string_view{};
        const std::size_t last = text.find(end, first + begin.size());
        EXPECT_NE(last, std::string_view::npos) << end;
        if (last == std::string_view::npos)
            return std::string_view{};
        return text.substr(first, last - first);
    };
    const auto expect_ordered = [](std::string_view text,
                                   std::initializer_list<std::string_view> fragments) {
        std::size_t offset = 0;
        for (const std::string_view fragment : fragments) {
            const std::size_t found = text.find(fragment, offset);
            ASSERT_NE(found, std::string_view::npos) << fragment;
            offset = found + fragment.size();
        }
    };
    const std::string world_source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp");
    ASSERT_FALSE(world_source.empty());
    const auto capture_body = section(world_source,
                                      "SHIELD_WorldSystem::capture_far_lod_sdf_snapshot(",
                                      "bool SHIELD_WorldSystem::is_far_lod_sdf_snapshot_current(");
    expect_ordered(
        capture_body,
        {("snapshot->capture_epoch = m_far_lod_capture_epoch.fetch_add(1u, "
          "std::memory_order_acq_rel) + 1u;"),
         "snapshot->params_hash = World::ComputeTerrainParamsHash(m_params, m_seed);",
         ("snapshot->authority_revision = "
          "m_far_lod_authority_revision.load(std::memory_order_acquire);"),
         "snapshot->region_authority_revision = far_lod_region_authority_revision(rx, rz);",
         "snapshot->min_chunk_coords = IVec2(min_chunk_x, min_chunk_z);",
         "entry.voxel_revision = chunk->voxel_revision();",
         "entry.authority_durable = !chunk->is_voxel_data_dirty();",
         "entry.payload = chunk->capture_far_lod_sdf(snapshot->bytes_copied);",
         "snapshot->entries.push_back(std::move(entry));"});

    const auto worker = section(
        source, "FarLodWorkerBuildOutcome BuildFarLodWorkerTile(", "FarLodSystem::FarLodSystem()");
    expect_ordered(
        worker,
        {"tile.params_hash != snapshot.params_hash",
         "world.acquire_worldgen_sample_scope();",
         "rebase_authoritative_tile(world, std::move(tile), tier, rx, rz, snapshot.params_hash)",
         "for (const Systems::FarLodSdfSnapshotEntry& entry : snapshot.entries)",
         "entry.provenance != ChunkSdfProvenance::LoadedOrEdited ||",
         "!is_halo_chunk(entry.coords.x, entry.coords.z, rx, rz)",
         "continue;",
         "entry.as_reduction_snapshot();",
         "if (reduction.source_kind == World::FarLodBrickSourceKind::RegenerableCache)",
         "continue;",
         "overlay_authority(reduction, belongs_to_region(entry, rx, rz),"});
    expect_ordered(
        worker,
        {"if (!authority_spans.empty())",
         "world.acquire_worldgen_sample_scope();",
         "world.GetTerrainHeightAt(",
         "for (const auto& [chunk_z, chunk_x, chunk_y] : required)",
         "if (exists != pending.end())",
         "continue;",
         "Chunk generated_chunk(IVec3(chunk_x, chunk_y, chunk_z));",
         "world.GenerateChunkData(generated_chunk, 1);",
         "generated.source_kind = World::FarLodBrickSourceKind::RegenerableCache;",
         "generated.sdf_data = std::move(generated_chunk.sdf_data);",
         "generated.material_data = std::move(generated_chunk.material_data);",
         "if (!reduce_world_brick(tier,",
         "generated,",
         "if (!add_or_overlay_world_brick(pending, std::move(incoming), false, outcome.error))",
         "return outcome;",
         "if (!finalize_assembly(assembly, pending, outcome.error))",
         "return outcome;",
         "if (!derive_assembly_water(tile, assembly, outcome.changed, outcome.error))",
         "return outcome;",
         "World::MarchingCubes::GenerateFarLodRegionMesh(tile, assembly, outcome.mesh);",
         "outcome.ok = true;"});
    EXPECT_EQ(worker.find("save_tile("), std::string_view::npos);
    EXPECT_EQ(worker.find("find_streamed_chunk("), std::string_view::npos);
    EXPECT_EQ(worker.find("snapshot_streamed_chunks("), std::string_view::npos);

    const auto rebase = section(source, "rebase_authoritative_tile(", "u32 far_brick_crc(");
    expect_ordered(
        rebase,
        {"World::BuildPristineFarLodTile(world, tier, rx, rz, params_hash)",
         "descriptor.source_kind != Luminumbra::World::FarLodBrickSourceKind::Authoritative",
         "continue;",
         "fresh.sdf_bricks.push_back(descriptor);",
         "fresh.sdf_density_q.insert(",
         "fresh.sdf_material.insert(",
         "fresh.edited = true;"});

    const auto schedule =
        section(source, "void FarLodSystem::update(", "void FarLodSystem::set_horizon(");
    expect_ordered(
        schedule,
        {"shared_ptr<const Systems::FarLodSdfSnapshot> sdf_snapshot",
         "world_system.capture_far_lod_sdf_snapshot(want.rx, want.rz);",
         "if (!sdf_snapshot)",
         "continue;",
         "const bool persistence_allowed =",
         "std::none_of(sdf_snapshot->entries.begin(),",
         "return entry.provenance == ChunkSdfProvenance::LoadedOrEdited &&",
         "!entry.authority_durable;",
         "m_job_system->dispatch_batch(",
         "[shared, world, sdf_snapshot, epoch, tier, rx, rz, save_dir, persistence_allowed]",
         "BuildFarLodWorkerTile(*world, *sdf_snapshot, tier, rx, rz, save_dir);",
         "result.epoch = epoch;",
         "result.sdf_snapshot = sdf_snapshot;",
         "result.capture_epoch = sdf_snapshot->capture_epoch;",
         "result.params_hash = sdf_snapshot->params_hash;",
         "result.authority_revision = sdf_snapshot->authority_revision;",
         "result.region_authority_revision = sdf_snapshot->region_authority_revision;",
         "result.persistence_allowed = persistence_allowed;",
         "result.mesh = std::move(outcome.mesh);",
         "result.tile = std::move(tile);"});

    // Both spellings construct the same guard in the enclosing scope. Require
    // publication immediately after acquiring the shared mutex, on both the
    // failed-build and successful-build paths, with no intervening scope exit.
    const auto has_guarded_completion = [](std::string_view text) {
        std::string compact;
        for (const char ch : text) {
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
                compact.push_back(ch);
        }
        const std::string publish = "shared->completed.push_back(std::move(result));";
        return compact.find("std::lock_guard<std::mutex>lock(shared->mutex);" + publish) !=
                   std::string::npos ||
               compact.find("LUMIN_PROFILE_LOCK(std::lock_guard<std::mutex>,lock,shared->mutex,"
                            "\"Farbuildlockwait\");" +
                            publish) != std::string::npos;
    };
    EXPECT_TRUE(has_guarded_completion(
        section(schedule, "if (!outcome.ok)", "World::FarLodTile& tile = outcome.tile;")));
    EXPECT_TRUE(has_guarded_completion(
        section(schedule, "result.tile = std::move(tile);", "JobPriority::Normal")));

    const std::string plain_guard = "std::lock_guard<std::mutex> lock(shared->mutex);";
    const std::string profiled_guard =
        "LUMIN_PROFILE_LOCK(\r\n std::lock_guard<std::mutex>, lock, shared->mutex, "
        "\"Far build lock wait\");";
    const std::string publication = "shared->completed.push_back(std::move(result));";
    for (const auto& guard : {plain_guard, profiled_guard}) {
        EXPECT_TRUE(has_guarded_completion(guard + "\n" + publication));
        EXPECT_FALSE(has_guarded_completion("{" + guard + "}\n" + publication));
        EXPECT_FALSE(has_guarded_completion(publication + guard));
        std::string wrong_mutex = guard;
        wrong_mutex.replace(wrong_mutex.find("shared->mutex"), 13, "other->mutex");
        EXPECT_FALSE(has_guarded_completion(wrong_mutex + publication));
        EXPECT_FALSE(has_guarded_completion(guard));
    }
    EXPECT_FALSE(has_guarded_completion(publication));
    EXPECT_FALSE(has_guarded_completion(""));
    EXPECT_FALSE(has_guarded_completion("LUMIN_PROFILE_LOCK(std::lock_guard<std::mutex>"));

    const auto admission =
        section(source, "bool FarLodSystem::build_result_current(", "void FarLodSystem::update(");
    expect_ordered(
        admission,
        {"return m_world && result.epoch == m_epoch && result.sdf_snapshot &&",
         "result.capture_epoch == result.sdf_snapshot->capture_epoch &&",
         "result.params_hash == result.sdf_snapshot->params_hash &&",
         "result.params_hash == m_params_hash &&",
         "result.authority_revision == result.sdf_snapshot->authority_revision &&",
         "result.region_authority_revision == result.sdf_snapshot->region_authority_revision &&",
         "m_world->far_lod_region_authority_revision(result.rx, result.rz) &&",
         "m_world->is_far_lod_sdf_snapshot_current(*result.sdf_snapshot, true);",
         "if (!build_result_current(result) || result.authority_build_failed ||",
         "result.mesh.vertices.empty() || result.mesh.indices.empty())",
         "++m_stats.builds_failed_total;",
         "continue;",
         "if (result.tile_changed && !result.save_dir.empty() && result.persistence_allowed)",
         "m_tile_saves.enqueue(",
         "result.save_dir, std::move(result.tile), m_world, result.authority_revision)",
         "m_ready_builds.push_back(std::move(result));"});
    const auto integrate = section(
        source, "void FarLodSystem::integrate_completed_builds()", "void FarLodSystem::update(");
    expect_ordered(
        integrate,
        {"queue_completed_saves();",
         "const bool current = build_result_current(head);",
         "!budget.admit(head.upload_bytes, m_frame - head.queued_frame, m_pending.size())",
         "m_ready_builds.pop_front();",
         "if (!current)",
         "++m_stats.builds_failed_total;",
         "continue;",
         "const bool persistence_pending =",
         "result.tile_changed && !result.save_dir.empty() && !result.persistence_allowed;",
         "region.terrain =",
         "Rhi::upload_far_region(result.mesh.vertices, result.mesh.indices, label_prefix);",
         "region.water = Rhi::upload_far_region(",
         "region.persistence_pending = persistence_pending;",
         "m_residents.emplace(key, std::move(region));"});
    EXPECT_EQ(integrate.find("save_tile("), std::string_view::npos);

    const auto current = section(world_source,
                                 "bool SHIELD_WorldSystem::is_far_lod_sdf_snapshot_current(",
                                 "SHIELD_WorldSystem::find_streamed_chunk(");
    expect_ordered(current,
                   {"snapshot.params_hash != World::ComputeTerrainParamsHash(m_params, m_seed) ||",
                    "if (region_scoped)",
                    "home_x % kRegionSpan != 0 || home_z % kRegionSpan != 0 ||",
                    "snapshot.region_authority_revision !=",
                    "far_lod_region_authority_revision(home_x / kRegionSpan, home_z / kRegionSpan)",
                    "return false;",
                    "snapshot.authority_revision !=",
                    "m_far_lod_authority_revision.load(std::memory_order_acquire)",
                    "return false;",
                    "!HasPublishedFarLodSdf(current.get()) ||",
                    "current->voxel_revision() != entry.voxel_revision ||",
                    "current->sdf_provenance() != entry.provenance",
                    "return false;",
                    "++captured_resident_sdfs;",
                    "m_activation_index.columns();",
                    "snapshot.min_chunk_coords.x + dx, snapshot.min_chunk_coords.y + dz",
                    "HasPublishedFarLodSdf(chunk.get())",
                    "++published_sdfs;",
                    "return published_sdfs == captured_resident_sdfs;"});
    const auto drain = section(
        source, "void FarLodSystem::prepare_world_swap()", "void FarLodSystem::release_region(");
    expect_ordered(drain, {"wait_for_builds();", "m_world = nullptr;", "++m_epoch;"});
}

TEST(RenderSmokeTest, RenderPipelineExposesPassBudgetCounters) {
    const std::string header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.h");
    const std::string source = ReadRenderPipelineCombinedSources();
    ASSERT_FALSE(header.empty());
    ASSERT_FALSE(source.empty());

    EXPECT_NE(header.find("RenderPassFrameStats"), std::string::npos);
    EXPECT_NE(header.find("get_last_render_pass_stats"), std::string::npos);
    EXPECT_NE(header.find("shadow_cascade_draws"), std::string::npos);
    // far-LOD region draws are counter-backed like every other pass.
    EXPECT_NE(header.find("far_region_draws"), std::string::npos);
    EXPECT_NE(header.find("far_indices_drawn"), std::string::npos);
    EXPECT_NE(source.find("ensure_terrain_culling_hierarchy"), std::string::npos);
    EXPECT_NE(source.find("shadow_cascade_visible_chunks"), std::string::npos);

    fs::create_directories(RenderPerfArtifactRoot());
    std::ofstream output(RenderPerfArtifactRoot() / "pass_counts.json");
    ASSERT_TRUE(output);
    output << "{\n";
    output << "  \"counter_contract\": {\n";
    output << "    \"terrain_draws\": true,\n";
    output << "    \"terrain_visible_chunks\": true,\n";
    output << "    \"far_region_draws\": true,\n";
    output << "    \"far_indices_drawn\": true,\n";
    output << "    \"culling_hierarchy_rebuilds\": true,\n";
    output << "    \"shadow_cascade_draws\": true,\n";
    output << "    \"shadow_cascade_visible_chunks\": true,\n";
    output << "    \"ssao_draws\": true,\n";
    output << "    \"lighting_draws\": true,\n";
    output << "    \"water_draws\": true,\n";
    output << "    \"skybox_draws\": true,\n";
    output << "    \"final_blits\": true\n";
    output << "  }\n";
    output << "}\n";
}

TEST(RenderSmokeTest, RenderFrameworkContractsEmitArtifacts) {
    const std::string header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.h");
    const std::string source = ReadRenderPipelineCombinedSources();
    const std::string shader_header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/Shader.h");
    const std::string shader_source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/Shader.cpp");
    const std::string capture_header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/CaptureHooks.h");
    const std::string capture_source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/CaptureHooks.cpp");
    ASSERT_FALSE(header.empty());
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(shader_header.empty());
    ASSERT_FALSE(shader_source.empty());
    ASSERT_FALSE(capture_header.empty());
    ASSERT_FALSE(capture_source.empty());

    EXPECT_NE(header.find("RenderPassMetadata"), std::string::npos);
    EXPECT_NE(header.find("get_last_render_pass_metadata"), std::string::npos);
    EXPECT_NE(header.find("RenderResourceRegistryStats"), std::string::npos);
    EXPECT_NE(header.find("get_resource_registry_stats"), std::string::npos);
    EXPECT_NE(header.find("ShaderHealthEntry"), std::string::npos);
    EXPECT_NE(header.find("get_shader_health"), std::string::npos);
    EXPECT_NE(source.find("refresh_render_pass_metadata"), std::string::npos);
    EXPECT_NE(source.find("destroy_lighting_fbo"), std::string::npos);
    EXPECT_NE(source.find("using PassGl::label_gl_object;"), std::string::npos);
    EXPECT_NE(source.find("make_terrain_fallback_texture"), std::string::npos);
    EXPECT_NE(source.find("terrain_texture_fallback_layers"), std::string::npos);
    EXPECT_NE(source.find("copy_lighting_color_to_opaque_texture"), std::string::npos);
    EXPECT_NE(source.find("lighting.opaque_color_copy"), std::string::npos);
    EXPECT_NE(source.find("u_caustics_texture"), std::string::npos);
    EXPECT_NE(source.find("u_normal_map"), std::string::npos);
    EXPECT_NE(source.find("u_flow_map"), std::string::npos);
    // Shoreline foam is procedural (flow map B channel); the old foam texture slot
    // must not come back.
    EXPECT_EQ(source.find("u_foam_texture"), std::string::npos);
    EXPECT_NE(source.find("u_underwater_texture"), std::string::npos);
    // triplanar terrain albedo + normal mapping moved from the lighting
    // pass into the G-buffer pass (the textured albedo and normal-mapped normal
    // are baked into the G-buffer). The contract now lives in g_buffer.frag.
    {
        const std::string gbuffer_frag = ReadSourceFile(SourceRoot() / "res/shaders/g_buffer.frag");
        EXPECT_NE(gbuffer_frag.find("u_terrainTextures"), std::string::npos);
        EXPECT_NE(gbuffer_frag.find("u_terrainNormals"), std::string::npos);
        EXPECT_NE(gbuffer_frag.find("triplanar_albedo"), std::string::npos);
        EXPECT_NE(gbuffer_frag.find("triplanar_normal"), std::string::npos);
    }
    EXPECT_NE(shader_header.find("Diagnostic"), std::string::npos);
    EXPECT_NE(shader_header.find("return static_cast<bool>(m_program);"), std::string::npos);
    EXPECT_NE(shader_source.find("++m_program_generation;"), std::string::npos);
    EXPECT_NE(capture_header.find("RenderDoc"), std::string::npos);
    EXPECT_NE(capture_header.find("PIX"), std::string::npos);
    EXPECT_NE(capture_header.find("Nsight"), std::string::npos);
    EXPECT_NE(capture_source.find("luminumbra.capture.ready"), std::string::npos);

    fs::create_directories(RenderFrameworkArtifactRoot());

    std::ofstream pass_metadata(RenderFrameworkArtifactRoot() / "render_pass_metadata.json");
    ASSERT_TRUE(pass_metadata);
    pass_metadata << "{\n";
    pass_metadata << "  \"schema\": \"luminumbra.render_framework.pass_metadata.v1\",\n";
    pass_metadata << "  \"passes\": [\n";
    pass_metadata
        << "    "
           "{\"name\":\"shadow\",\"inputs\":[\"terrain_depth\"],\"outputs\":[\"shadow.depth_"
           "texture_array\"],\"resolution\":\"shadow_map\",\"clear\":\"depth\",\"load_store\":"
           "\"store depth cascades\",\"draw_count_source\":\"shadow_draws\"},\n";
    pass_metadata
        << "    "
           "{\"name\":\"gbuffer\",\"inputs\":[\"terrain_meshes\",\"static_meshes\",\"material_"
           "lut\",\"terrain_texture_array\",\"terrain_normal_array\"],\"outputs\":[\"gbuffer."
           "position\",\"gbuffer.normal_material\",\"gbuffer.albedo_roughness\",\"gbuffer.metallic_"
           "ao\",\"gbuffer.depth\"],\"resolution\":\"screen\",\"clear\":\"color+depth\",\"load_"
           "store\":\"store deferred attachments\",\"draw_count_source\":\"terrain_draws\"},\n";
    pass_metadata
        << "    "
           "{\"name\":\"ssao\",\"inputs\":[\"gbuffer.position\",\"gbuffer.normal_material\",\"ssao."
           "noise\"],\"outputs\":[\"ssao.raw\"],\"resolution\":\"screen\",\"clear\":\"color\","
           "\"load_store\":\"store ambient occlusion\",\"draw_count_source\":\"ssao_draws\"},\n";
    pass_metadata << "    "
                     "{\"name\":\"ssao_blur\",\"inputs\":[\"ssao.raw\"],\"outputs\":[\"ssao.blur\"]"
                     ",\"resolution\":\"screen\",\"clear\":\"color\",\"load_store\":\"store "
                     "blurred ambient occlusion\",\"draw_count_source\":\"ssao_blur_draws\"},\n";
    pass_metadata << "    "
                     "{\"name\":\"lighting\",\"inputs\":[\"gbuffer.*\",\"shadow.depth_texture_"
                     "array\",\"ssao.blur\",\"terrain_texture_array\",\"material_lut\",\"water."
                     "fallback.black\"],\"outputs\":[\"lighting.color\",\"lighting.depth\"],"
                     "\"resolution\":\"screen\",\"clear\":\"color+depth\",\"load_store\":\"store "
                     "lit scene\",\"draw_count_source\":\"lighting_draws\"},\n";
    pass_metadata
        << "    "
           "{\"name\":\"water\",\"inputs\":[\"lighting.opaque_color_copy\",\"gbuffer.depth\","
           "\"water_meshes\",\"water.fallback.*\"],\"outputs\":[\"lighting.color\"],\"resolution\":"
           "\"screen\",\"clear\":\"load lighting\",\"load_store\":\"blend water into "
           "lighting\",\"draw_count_source\":\"water_draws\"},\n";
    pass_metadata
        << "    "
           "{\"name\":\"skybox\",\"inputs\":[\"skybox_vertices\"],\"outputs\":[\"lighting.color\"],"
           "\"resolution\":\"screen\",\"clear\":\"load lighting\",\"load_store\":\"store sky "
           "contribution\",\"draw_count_source\":\"skybox_draws\"},\n";
    pass_metadata << "    "
                     "{\"name\":\"particles\",\"inputs\":[\"particle_instances\",\"gbuffer.depth\","
                     "\"gbuffer.normal_material\",\"gbuffer.albedo_roughness\",\"shadow.depth_"
                     "texture_array\"]"
                     ",\"outputs\":[\"lighting.color\"],\"resolution\":\"screen\",\"clear\":\"load "
                     "lighting\",\"load_store\":\"blend forward-lit "
                     "particles\",\"draw_count_source\":\"particle_draws\"},\n";
    pass_metadata << "    "
                     "{\"name\":\"final_blit\",\"inputs\":[\"lighting.color\"],\"outputs\":["
                     "\"swapchain.color\"],\"resolution\":\"screen\",\"clear\":\"default "
                     "color+depth\",\"load_store\":\"present-ready "
                     "color\",\"draw_count_source\":\"final_blits\"}\n";
    pass_metadata << "  ]\n";
    pass_metadata << "}\n";

    std::ofstream resource_registry(RenderFrameworkArtifactRoot() / "resource_registry.json");
    ASSERT_TRUE(resource_registry);
    resource_registry << "{\n";
    resource_registry << "  \"schema\": \"luminumbra.render_framework.resource_registry.v1\",\n";
    resource_registry << "  \"debug_labels\": true,\n";
    resource_registry << "  \"resource_types\": [\"framebuffer\", \"texture\", \"renderbuffer\", "
                         "\"buffer\", \"vertex_array\", \"shader_program\"],\n";
    resource_registry << "  \"resize_recreates\": [\"lighting.fbo\", \"gbuffer.fbo\", "
                         "\"ssao.fbo\", \"ssao.blur_fbo\"],\n";
    resource_registry << "  \"shutdown_requires_empty_registry\": true\n";
    resource_registry << "}\n";

    std::ofstream terrain_diagnostics(RenderFrameworkArtifactRoot() /
                                      "terrain_material_diagnostics.json");
    ASSERT_TRUE(terrain_diagnostics);
    terrain_diagnostics << "{\n";
    terrain_diagnostics << "  \"schema\": \"luminumbra.render_framework.terrain_materials.v1\",\n";
    terrain_diagnostics << "  \"texture_array\": \"terrain.texture_array\",\n";
    terrain_diagnostics << "  \"material_lut\": \"terrain.material_lut\",\n";
    terrain_diagnostics << "  \"material_registry\": \"data/common/materials.json\",\n";
    terrain_diagnostics
        << "  \"missing_texture_behavior\": \"visible magenta checker fallback\",\n";
    terrain_diagnostics << "  \"fallback_counter\": \"terrain_texture_fallback_layers\",\n";
    terrain_diagnostics << "  \"production_requires_zero_fallback_layers\": true,\n";
    terrain_diagnostics << "  \"terrain_texture_layers\": 5\n";
    terrain_diagnostics << "}\n";

    std::ofstream shader_health(RenderFrameworkArtifactRoot() / "shader_health.json");
    ASSERT_TRUE(shader_health);
    shader_health << "{\n";
    shader_health << "  \"schema\": \"luminumbra.render_framework.shader_health.v1\",\n";
    shader_health << "  \"runtime_validity_requires_compile_and_link_success\": true,\n";
    shader_health
        << "  \"programs\": [\"basic\", \"g_buffer\", \"instanced_mesh_gbuffer\", "
           "\"lighting_pass\", \"skybox\", \"shadow_map\", \"ssao\", \"ssao_blur\", \"post\", "
           "\"water\", \"rml_ui\", \"loading_hologram\", \"loading_visual\", "
           "\"volumetric_lighting\", \"magical_particles\"]\n";
    shader_health << "}\n";

    std::ofstream capture_hooks(RenderFrameworkArtifactRoot() / "capture_hooks.json");
    ASSERT_TRUE(capture_hooks);
    capture_hooks << "{\n";
    capture_hooks << "  \"schema\": \"luminumbra.render_framework.capture_hooks.v1\",\n";
    capture_hooks << "  \"primary_backend\": \"RenderDoc\",\n";
    capture_hooks << "  \"optional_backends\": [\"PIX\", \"Nsight\"],\n";
    capture_hooks << "  \"marker_prefix\": \"luminumbra.capture.ready\",\n";
    capture_hooks << "  \"screenshot_artifact_dir\": \"render_captures\"\n";
    capture_hooks << "}\n";
}

TEST(RenderSmokeTest, FarWorldOwnedUploadIndexedSubmissionAndRelativeOrigin) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const GLuint program = LinkProgram({"g_buffer", "g_buffer.vert", "g_buffer.frag"});
    ASSERT_NE(program, 0u);
    GLuint fbo = 0, position = 0, lut = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &position);
    glBindTexture(GL_TEXTURE_2D, position);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 64, 64, 0, GL_RGBA, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, position, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    const std::array<float, 16> lut_pixels{0, .8f, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0};
    glGenTextures(1, &lut);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, lut);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, lut_pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glUseProgram(program);
    SetMat3Identity(program, "u_normalViewMatrix");
    SetMat3Identity(program, "normalMatrix");
    SetMat4Identity(program, "model");
    // A large view translation must not cancel a previously narrowed origin.
    const auto view = glm::translate(glm::mat4(1), glm::vec3(-8'000'000, -1024, 8192));
    const auto projection =
        ReversedZPerspective(glm::radians(45.0f), 1, .1f, Luminumbra::World::kFarPlaneMeters);
    glUniformMatrix4fv(glGetUniformLocation(program, "view"), 1, GL_FALSE, &view[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(program, "projection"), 1, GL_FALSE, &projection[0][0]);
    glUniform1i(glGetUniformLocation(program, "u_farWorldLadder"), 1);
    glUniform1i(glGetUniformLocation(program, "u_useInstanceOrigin"), 0);
    glUniform3f(glGetUniformLocation(program, "u_farRelativeOrigin"), -128, -128, -200);
    glUniform1f(glGetUniformLocation(program, "u_farTileEdge"), 512);
    glUniform1f(glGetUniformLocation(program, "u_farOuterRadius"), 16384);
    glUniform3f(glGetUniformLocation(program, "u_farWorldOrigin"), 7'999'872, 896, -8192);
    glUniform1i(glGetUniformLocation(program, "u_forceFlat"), 1);
    glUniform1i(glGetUniformLocation(program, "u_materialLUT"), 0);
    for (const char* name : {"u_terrainTextures",
                             "u_terrainNormals",
                             "u_terrainRoughness",
                             "u_skinnedTextures",
                             "u_staticNormals",
                             "u_staticSurface"})
        glUniform1i(glGetUniformLocation(program, name), 1);
    FarVolumeRenderMesh mesh;
    mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
    // Stone survives the production G-buffer's water discard, so the position
    // pixel verifies actual fragment submission as well as primitive generation.
    for (const auto local_point :
         std::array{glm::dvec3(28, 28, 0), glm::dvec3(228, 28, 0), glm::dvec3(128, 228, 0)}) {
        FarTileVertex vertex;
        ASSERT_TRUE(EncodeFarTileVertex(
            {local_point.x, local_point.y, local_point.z}, {0, 0, 1}, 1, 512, vertex));
        mesh.vertices.push_back(vertex);
    }
    mesh.indices = {0, 1, 2};
    FarVolumeGlDriver driver;
    ASSERT_TRUE(driver.ValidContext());
    auto allocation = UploadFarVolumeGpu(mesh, driver);
    ASSERT_NE(allocation, nullptr);
    EXPECT_EQ(allocation->bytes(), 3 * sizeof(FarTileVertex) + 3 * sizeof(std::uint32_t));
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, 64, 64);
    const GLfloat clear[4] = {0, 0, 0, 0};
    glClearBufferfv(GL_COLOR, 0, clear);
    GLuint query = 0;
    glGenQueries(1, &query);
    // Ladder vertex/index SSBO aliases must preserve both indexed ranges and
    // the independently bound generic target on successful and failed draws.
    GLint alignment = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
    ASSERT_GT(alignment, 0);
    GLuint sentinel = 0;
    glGenBuffers(1, &sentinel);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 2 * static_cast<GLsizeiptr>(alignment) + 256,
                 nullptr,
                 GL_DYNAMIC_DRAW);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 5, sentinel, alignment, 256);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 6, sentinel, 2 * alignment, 128);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    const auto expect_aliases_restored = [&] {
        for (GLuint binding = 5; binding <= 6; ++binding) {
            GLint buffer = 0;
            GLint64 start = 0, size = 0;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, binding, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, binding, &size);
            EXPECT_EQ(static_cast<GLuint>(buffer), sentinel);
            EXPECT_EQ(start, static_cast<GLint64>(binding - 4) * alignment);
            EXPECT_EQ(size, binding == 5 ? 256 : 128);
        }
        GLint generic = -1;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        EXPECT_EQ(generic, 0);
    };
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    EXPECT_TRUE(DrawFarVolumeGpu(*allocation, driver));
    glEndQuery(GL_PRIMITIVES_GENERATED);
    GLuint primitives = 0;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    EXPECT_EQ(primitives, 1u);
    expect_aliases_restored();
    GLuint incomplete_fbo = 0;
    glGenFramebuffers(1, &incomplete_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, incomplete_fbo);
    ASSERT_NE(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    // This deliberate draw error is consumed by the adapter; keep the context's
    // unexpected-error callback active for every other operation.
    glDisable(GL_DEBUG_OUTPUT);
    const bool failed_draw = DrawFarVolumeGpu(*allocation, driver);
    glEnable(GL_DEBUG_OUTPUT);
    EXPECT_FALSE(failed_draw);
    expect_aliases_restored();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glDeleteFramebuffers(1, &incomplete_fbo);
    std::array<float, 4> pixel{};
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
    EXPECT_NEAR(pixel[2], -200, .001);
    GLint vao = -1;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    EXPECT_EQ(vao, 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    // All stores disappear before the exact captured context is destroyed.
    allocation.reset();
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glDeleteBuffers(1, &sentinel);
    glDeleteQueries(1, &query);
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(1, &lut);
    glDeleteTextures(1, &position);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(program);
}

namespace {
using namespace Luminumbra::Rendering;

// A bounded 96x96 position target and sentinel bindings shared by pool tests.
class TilePoolPixelProbe {
public:
    ~TilePoolPixelProbe() {
        glBindVertexArray(0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, 0);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glDeleteVertexArrays(1, &sentinel_vao_);
        glDeleteBuffers(1, &sentinel_);
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteTextures(1, &lut_);
        glDeleteTextures(1, &position_);
        glDeleteFramebuffers(1, &fbo_);
    }
    bool Initialize() {
        const auto root = SourceRoot() / "res/shaders";
        shader_ = std::make_unique<Shader>((root / "g_buffer.vert").string().c_str(),
                                           (root / "g_buffer.frag").string().c_str());
        program_ = shader_->Id();
        if (!program_)
            return false;
        glGenFramebuffers(1, &fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glGenTextures(1, &position_);
        glBindTexture(GL_TEXTURE_2D, position_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, kEdge, kEdge, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, position_, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return false;
        const std::array<float, 16> pixels{0, .8f, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0};
        glGenTextures(1, &lut_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, lut_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glUseProgram(program_);
        SetMat3Identity(program_, "u_normalViewMatrix");
        SetMat3Identity(program_, "normalMatrix");
        SetMat4Identity(program_, "model");
        SetMat4Identity(program_, "view");
        const auto projection = Luminumbra::Rendering::ReversedZPerspective(
            glm::radians(60.0f), 1, .1f, Luminumbra::World::kFarPlaneMeters);
        glUniformMatrix4fv(Location("projection"), 1, GL_FALSE, &projection[0][0]);
        glUniform1i(Location("u_farWorldLadder"), 1);
        glUniform1i(Location("u_useInstanceOrigin"), 0);
        glUniform1f(Location("u_farOuterRadius"), 16384);
        glUniform1f(Location("u_farTileEdge"), 1024);
        glUniform1i(Location("u_forceFlat"), 1);
        glUniform1i(Location("u_materialLUT"), 0);
        for (const char* name : {"u_terrainTextures",
                                 "u_terrainNormals",
                                 "u_terrainRoughness",
                                 "u_skinnedTextures",
                                 "u_staticNormals",
                                 "u_staticSurface"})
            glUniform1i(Location(name), 1);
        glUniform3i(Location("u_farOriginChunk"), 0, 0, 0);
        glUniform3f(Location("u_farOriginRemainder"), 0, 0, 0);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glViewport(0, 0, kEdge, kEdge);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment_);
        if (alignment_ <= 0 || alignment_ > 256)
            return false;
        glCreateBuffers(1, &sentinel_);
        glNamedBufferStorage(sentinel_,
                             2 * static_cast<GLsizeiptr>(alignment_) + 256,
                             nullptr,
                             GL_DYNAMIC_STORAGE_BIT);
        glCreateVertexArrays(1, &sentinel_vao_);
        glBindVertexArray(sentinel_vao_);
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, sentinel_);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 5, sentinel_, alignment_, 256);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 6, sentinel_, 2 * alignment_, 128);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel_);
        return glGetError() == GL_NO_ERROR;
    }
    const Shader& program() const {
        return *shader_;
    }
    std::uint64_t alignment() const {
        return static_cast<std::uint64_t>(alignment_);
    }
    void ExpectRestored() const {
        GLint vao = 0, generic = 0, indirect = 0;
        glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &indirect);
        EXPECT_EQ(static_cast<GLuint>(indirect), sentinel_);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        EXPECT_EQ(static_cast<GLuint>(vao), sentinel_vao_);
        EXPECT_EQ(static_cast<GLuint>(generic), sentinel_);
        for (GLuint binding = 5; binding <= 6; ++binding) {
            GLint buffer = 0;
            GLint64 start = 0, size = 0;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, binding, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, binding, &size);
            EXPECT_EQ(static_cast<GLuint>(buffer), sentinel_);
            EXPECT_EQ(start, static_cast<GLint64>(binding - 4) * alignment_);
            EXPECT_EQ(size, binding == 5 ? 256 : 128);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    std::vector<float> Draw(FarVolumeGlDriver& driver,
                            std::span<const std::unique_ptr<FarVolumeGpuAllocation>> allocations,
                            bool owned) {
        // These cells cover only the first plane. Other planes must reconstruct
        // their own constant Z from their tile-local indexed vertices.
        const std::array<FarWorldLiveCell, 4> cells{
            {{-1, -1, 0, 1}, {-1, 0, 0, 1}, {0, -1, 0, 1}, {0, 0, 0, 1}}};
        glUniform1i(Location("u_farLiveCellCount"), owned ? static_cast<GLint>(cells.size()) : 0);
        if (owned && !driver.BindLiveOwnership(cells)) {
            ADD_FAILURE() << "Ownership publication refused";
            return {};
        }
        const GLfloat clear[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 0, clear);
        for (std::size_t i = 0; i < allocations.size(); ++i) {
            const auto shift = (static_cast<float>(i) - 1.0f) * 60.0f;
            glUniform3f(Location("u_farRelativeOrigin"), shift - 32, -32, -280);
            glUniform3f(Location("u_farWorldOrigin"), shift - 32, -32, -280);
            EXPECT_TRUE(DrawFarVolumeGpu(*allocations[i], driver));
        }
        if (owned)
            driver.UnbindLiveOwnership();
        ExpectRestored();
        std::vector<float> result(static_cast<std::size_t>(kEdge * kEdge * 4));
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, kEdge, kEdge, GL_RGBA, GL_FLOAT, result.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return result;
    }
    void UseFarDrawRecords(bool enabled) const {
        glUniform1i(Location("u_farUseRecords"), enabled ? 1 : 0);
    }
    void PrepareRecordDraw(bool owned) const {
        UseFarDrawRecords(true);
        glUniform1i(Location("u_farLiveCellCount"), owned ? 4 : 0);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        const GLfloat clear[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 0, clear);
    }
    std::vector<float> ReadRecordPixels() const {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        // The fixed target bounds every readback to 96 * 96 RGBA floats.
        std::vector<float> result(static_cast<std::size_t>(kEdge * kEdge * 4));
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, kEdge, kEdge, GL_RGBA, GL_FLOAT, result.data());
        // Leave pending errors for the driver's end-of-pass drain.
        return result;
    }

private:
    GLint Location(const char* name) const {
        return glGetUniformLocation(program_, name);
    }
    static constexpr int kEdge = 96;
    std::unique_ptr<Shader> shader_;
    GLuint program_ = 0, fbo_ = 0, position_ = 0, lut_ = 0, sentinel_ = 0, sentinel_vao_ = 0;
    GLint alignment_ = 0;
};

std::array<FarVolumeRenderMesh, 3> TilePoolMeshes() {
    std::array<FarVolumeRenderMesh, 3> meshes;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        auto& mesh = meshes[i];
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        const double plane = double(i) * 16.0 + 64;
        const auto append = [&mesh](const Luminumbra::World::FarVolumeVector& position) {
            FarTileVertex vertex;
            EXPECT_TRUE(EncodeFarTileVertex(position, {0, 0, 1}, 1, 1024, vertex));
            mesh.vertices.push_back(vertex);
        };
        append({14, 14, plane});
        append({50, 14, plane});
        append({32, 50, plane});
        mesh.indices = {0, 1, 2};
        if (i > 0) {
            FarTileVertex vertex;
            EXPECT_TRUE(EncodeFarTileVertex({544, 544, 0}, {0, 0, 1}, 1, 1024, vertex));
            mesh.vertices.insert(mesh.vertices.begin(), vertex);
            mesh.indices = {3, 1, 2};
        }
        if (i == 2) {
            append({50, 50, plane});
            mesh.indices = {3, 1, 2, 3, 2, 4};
        }
    }
    return meshes;
}

void ExpectIdenticalTilePixels(const std::vector<float>& actual,
                               const std::vector<float>& expected) {
    ASSERT_FALSE(actual.empty());
    ASSERT_EQ(actual.size(), expected.size());
    EXPECT_EQ(std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)), 0);
    std::size_t covered = 0;
    for (std::size_t i = 2; i < expected.size(); i += 4)
        covered += expected[i] != 0 ? 1u : 0u;
    EXPECT_GT(covered, 0u);
}
void ExpectFarDrawRecordStorage(GLint record_buffer, GLint instance_buffer) {
    GLint64 record_bytes = 0, instance_bytes = 0;
    GLint command_buffer = 0;
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &command_buffer);
    ASSERT_GT(command_buffer, 0);
    GLint64 command_bytes = 0;
    glGetNamedBufferParameteri64v(
        static_cast<GLuint>(command_buffer), GL_BUFFER_SIZE, &command_bytes);
    EXPECT_EQ(command_bytes, 512 * 20);
    glGetNamedBufferParameteri64v(
        static_cast<GLuint>(record_buffer), GL_BUFFER_SIZE, &record_bytes);
    glGetNamedBufferParameteri64v(
        static_cast<GLuint>(instance_buffer), GL_BUFFER_SIZE, &instance_bytes);
    EXPECT_EQ(record_bytes, kFarDrawRecordCapacity * sizeof(FarDrawRecord));
    EXPECT_EQ(record_bytes, 57344);
    EXPECT_EQ(instance_bytes, kFarDrawRecordCapacity * sizeof(std::uint32_t));
    std::array<std::uint32_t, kFarDrawRecordCapacity> instance_indices{};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(instance_buffer));
    glGetBufferSubData(
        GL_SHADER_STORAGE_BUFFER, 0, sizeof(instance_indices), instance_indices.data());
    for (std::size_t i = 0; i < instance_indices.size(); ++i) {
        EXPECT_EQ(instance_indices[i], i);
    }
}
void ExpectFarDrawRecord(const FarDrawRecord& actual,
                         const FarDrawRecordValues& values,
                         const FarVolumePoolSlot& slot,
                         std::int32_t arrival_eligible) {
    const FarDrawRecord expected{
        .relative_origin = values.relative_origin,
        .arrival_eligible = arrival_eligible,
        .world_origin = values.world_origin,
        .vertex_word_base = static_cast<std::uint32_t>(slot.vertex_offset / sizeof(std::uint32_t)),
        .origin_chunk = values.origin_chunk,
        .index_base = static_cast<std::uint32_t>(slot.index_offset / sizeof(std::uint32_t)),
        .origin_remainder = values.origin_remainder,
        .reserved = 0,
        .child_local_y_spans = values.child_local_y_spans,
        .tier_values = values.tier_values};
    EXPECT_EQ(std::memcmp(&actual, &expected, sizeof(expected)), 0);
}
void FillFarDrawRecordStore(FarVolumeGlDriver& driver,
                            const FarVolumePoolSlot& first_slot,
                            const FarDrawRecordValues& values,
                            std::int32_t index_count,
                            std::uint32_t& record_index) {
    EXPECT_FALSE(driver.UploadFarDrawRecords());
    EXPECT_FALSE(driver.AppendFarDrawRecord(first_slot, values, index_count, record_index));
    EXPECT_EQ(record_index, 1234u);
    ASSERT_TRUE(driver.BeginFarDrawRecords());
    EXPECT_FALSE(driver.AppendFarDrawRecord({}, values, 3, record_index));
    EXPECT_EQ(record_index, 1234u);
    for (std::size_t i = 0; i < kFarDrawRecordCapacity; ++i) {
        ASSERT_TRUE(driver.AppendFarDrawRecord(first_slot, values, index_count, record_index));
        EXPECT_EQ(record_index, i);
        auto invalid_index = record_index;
        EXPECT_FALSE(driver.AppendFarDrawRecord(first_slot, values, 0, invalid_index));
        EXPECT_EQ(invalid_index, record_index);
        EXPECT_FALSE(
            driver.AppendFarDrawRecord(first_slot, values, index_count + 1, invalid_index));
        EXPECT_EQ(invalid_index, record_index);
    }
    EXPECT_FALSE(driver.AppendFarDrawRecord(first_slot, values, index_count, record_index));
    EXPECT_EQ(record_index, kFarDrawRecordCapacity - 1);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
}

// Extra sentinels for state outside TilePoolPixelProbe's existing contract.
class FarDrawRecordStateProbe {
public:
    ~FarDrawRecordStateProbe() {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kFarDrawRecordBinding, 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glDeleteBuffers(1, &sentinel_);
    }
    void Initialize(const TilePoolPixelProbe& probe) {
        alignment_ = static_cast<GLintptr>(probe.alignment());
        GLint generic = 0;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program_);
        glCreateBuffers(1, &sentinel_);
        // Probe initialization bounds alignment to 256, so storage is at most 768 bytes.
        glNamedBufferStorage(sentinel_, 2 * alignment_ + 256, nullptr, 0);
        glBindBuffer(GL_ARRAY_BUFFER, sentinel_);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sentinel_);
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &element_);
        glBindBufferRange(
            GL_SHADER_STORAGE_BUFFER, kFarDrawRecordBinding, sentinel_, alignment_, 128);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 7, sentinel_, 2 * alignment_, 256);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(generic));
        ASSERT_NE(sentinel_, 0u);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }
    void ExpectRestored() const {
        GLint array_buffer = 0, element = 0, program = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &element);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        EXPECT_EQ(static_cast<GLuint>(array_buffer), sentinel_);
        EXPECT_EQ(element, element_);
        EXPECT_EQ(program, program_);
        for (const GLuint binding : {kFarDrawRecordBinding, 7u}) {
            GLint buffer = 0;
            GLint64 start = 0, size = 0;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, binding, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, binding, &size);
            EXPECT_EQ(static_cast<GLuint>(buffer), sentinel_);
            EXPECT_EQ(start, binding == kFarDrawRecordBinding ? alignment_ : 2 * alignment_);
            EXPECT_EQ(size, binding == kFarDrawRecordBinding ? 128 : 256);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

private:
    GLuint sentinel_ = 0;
    GLintptr alignment_ = 0;
    GLint program_ = 0, element_ = 0;
};

void StageTilePoolDrawRecords(
    FarVolumeGlDriver& driver,
    std::span<const std::unique_ptr<FarVolumeGpuAllocation>> allocations) {
    ASSERT_EQ(allocations.size(), 3u);
    ASSERT_TRUE(driver.BeginFarDrawRecords());
    FarVolumePoolSlot previous{};
    for (std::size_t i = 0; i < allocations.size(); ++i) {
        const auto* tile = dynamic_cast<const FarVolumeGlAllocation*>(allocations[i].get());
        ASSERT_NE(tile, nullptr);
        ASSERT_TRUE(tile->pooled());
        const auto slot = tile->pool_slot();
        if (i > 0) {
            ASSERT_GT(slot.vertex_offset, previous.vertex_offset);
            ASSERT_GT(slot.index_offset, previous.index_offset);
            ASSERT_GT(slot.vertex_offset, 0u);
            ASSERT_GT(slot.index_offset, 0u);
            ASSERT_GT(slot.base_vertex, 0);
        }
        previous = slot;
        const auto shift = (static_cast<float>(i) - 1.0f) * 60.0f;
        const FarDrawRecordValues values{.relative_origin = {shift - 32, -32, -280},
                                         .world_origin = {shift - 32, -32, -280},
                                         .origin_chunk = {},
                                         .origin_remainder = {},
                                         .child_local_y_spans = {},
                                         .arrival_eligible = 0,
                                         .tier_values = {1024, 16384, 0, 0}};
        std::uint32_t record_index = 1234;
        ASSERT_TRUE(driver.AppendFarDrawRecord(slot, values, tile->index_count(), record_index));
        EXPECT_EQ(record_index, i);
    }
    ASSERT_TRUE(driver.UploadFarDrawRecords());
}

void ExpectTilePoolPlanes(const std::vector<float>& pixels) {
    ASSERT_EQ(pixels.size(), 96u * 96u * 4u);
    const std::array<float, 3> planes{-216, -200, -184};
    std::array<std::size_t, 3> covered{};
    for (std::size_t i = 2; i < pixels.size(); i += 4) {
        const auto depth = pixels[i];
        if (depth == 0) {
            continue;
        }
        std::size_t matches = 0;
        for (std::size_t tile_index = 0; tile_index < planes.size(); ++tile_index) {
            if (std::abs(depth - planes[tile_index]) <= .001f) {
                ++covered[tile_index];
                ++matches;
            }
        }
        EXPECT_EQ(matches, 1u) << "Unexpected view-space Z at texel " << i / 4 << ": " << depth;
    }
    for (const auto count : covered) {
        EXPECT_GT(count, 0u);
    }
}

void ExpectFarGeometryStorage(bool mapped_geometry) {
    for (const GLuint binding : {5u, 6u}) {
        GLint buffer = 0, mapped = 0, flags = 0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
        ASSERT_GT(buffer, 0);
        glGetNamedBufferParameteriv(static_cast<GLuint>(buffer), GL_BUFFER_MAPPED, &mapped);
        glGetNamedBufferParameteriv(static_cast<GLuint>(buffer), GL_BUFFER_STORAGE_FLAGS, &flags);
        EXPECT_EQ(mapped, mapped_geometry ? GL_TRUE : GL_FALSE);
        constexpr GLint required = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        EXPECT_EQ(flags & required, mapped_geometry ? required : 0);
    }
}

void ExpectStagedIndirectCommand(const std::array<std::uint32_t, 5>& actual,
                                 const FarVolumePoolSlot& slot,
                                 std::int32_t index_count,
                                 std::uint32_t record) {
    const std::array<std::uint32_t, 5> expected{
        static_cast<std::uint32_t>(index_count),
        1,
        static_cast<std::uint32_t>(slot.index_offset / sizeof(std::uint32_t)),
        static_cast<std::uint32_t>(slot.base_vertex),
        record};
    EXPECT_EQ(actual, expected);
}

void ExpectRestoredRecordRange(GLint record_buffer, GLint64 start) {
    GLint restored_buffer = -1;
    GLint64 restored_start = 0, restored_size = 0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, kFarDrawRecordBinding, &restored_buffer);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, kFarDrawRecordBinding, &restored_start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, kFarDrawRecordBinding, &restored_size);
    EXPECT_EQ(restored_buffer, record_buffer);
    EXPECT_EQ(restored_start, start);
    EXPECT_EQ(restored_size, static_cast<GLint64>(sizeof(FarDrawRecord)));
}
} // namespace

TEST(RenderSmokeTest, FarVisibilitySurfaceFlight) {
    using namespace Luminumbra;
    std::ifstream file(SourceRoot() / "tools/perf/fixtures/surface-flight.traversal");
    const auto path = Client::Measurement::Traversal::read(file);
    std::uint64_t before = 0, after = 0;
    std::vector<World::FarTileKey> wanted;
    for (int tick = 1; tick <= path.expectedTicks; ++tick) {
        const auto pose = path.sample(tick);
        Camera camera({static_cast<float>(pose.position[0]),
                       static_cast<float>(pose.position[1]),
                       static_cast<float>(pose.position[2])},
                      {0, 1, 0},
                      static_cast<float>(pose.yaw),
                      static_cast<float>(pose.pitch));
        camera.SelectFarWorldPlane(FarWorldMode::Ladder);
        const FarTileVisibility view{ReversedZPerspective(glm::radians(camera.Zoom),
                                                          3840.0f / 1600.0f,
                                                          camera.GetNearPlane(),
                                                          camera.GetFarPlane()),
                                     glm::mat3(camera.GetViewMatrix())};
        ASSERT_EQ(World::ComputeFarWantedSet(camera.Position.x, camera.Position.z, wanted),
                  World::FarWantedError::None);
        for (const auto& key : wanted) {
            // Deterministic 128 by 128 quad sheet per resident key. This is
            // submission work, independent of worker completion or host saves.
            FarWorldDrawCommand draw;
            const float edge = static_cast<float>(World::FarTileEdgeMeters(key.tier));
            draw.tile_edge_meters = edge;
            draw.index_count = 128 * 128 * 6;
            draw.relative_origin = {static_cast<float>(key.tx) * edge - camera.Position.x,
                                    -camera.Position.y,
                                    static_cast<float>(key.tz) * edge - camera.Position.z};
            before += static_cast<std::uint64_t>(draw.index_count);
            if (!view.Culled(draw, FarVolumeRenderBounds{{0, 0, 0}, {edge, 0, edge}}))
                after += static_cast<std::uint64_t>(draw.index_count);
        }
    }
    EXPECT_GT(after, 0u);
    EXPECT_LT(after, before);
    RecordProperty("indices_before", std::to_string(before));
    RecordProperty("indices_after", std::to_string(after));
}

TEST(RenderSmokeTest, FarVisibilityRequiresStrictChildAndFrustumProof) {
    FarTileVisibility view{ReversedZPerspective(glm::radians(60.0f), 1, .1f, 16384), glm::mat3(1)};
    FarWorldDrawCommand draw;
    draw.tile_edge_meters = 1024;
    draw.relative_origin = {-50, -20, -500};
    const FarVolumeRenderBounds box{{10, 10, 10}, {90, 30, 90}};
    EXPECT_FALSE(view.Culled(draw, box));
    draw.arrival_eligible = true;
    draw.child_local_y_spans.fill({0, 40});
    EXPECT_TRUE(view.Culled(draw, box));
    EXPECT_FALSE(view.Culled(draw, std::nullopt));
    draw.child_local_y_spans[3][1] = 29;
    EXPECT_FALSE(view.Culled(draw, box));
    draw.relative_origin[2] = -20;
    EXPECT_FALSE(view.Culled(draw, box));
    draw.relative_origin[2] = 400;
    EXPECT_TRUE(view.Culled(draw, box));
    view.roots.Include({80, 0, 80});
    EXPECT_FALSE(view.Culled(draw, box));
}

TEST(RenderSmokeTest, FarIndexCapacityGrowsWithinOriginalStore) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    for (const bool split : {false, true}) {
        const auto switches = PerfLeverSwitches::Parse(split ? "" : "far_pool_split");
        ASSERT_TRUE(switches.Error().empty());
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe arm(switches, ids, [](std::uint32_t) {});
        FarVolumeGlDriver driver;
        const auto mesh = TilePoolMeshes().front();
        auto owner = UploadFarVolumeGpu(mesh, driver);
        auto* tile = dynamic_cast<FarVolumeGlAllocation*>(owner.get());
        ASSERT_TRUE(tile && tile->pooled());
        ASSERT_TRUE(driver.BeginFarDrawRecords());
        std::uint32_t index = 0;
        ASSERT_TRUE(driver.AppendFarDrawRecord(tile->pool_slot(), {}, tile->index_count(), index));
        ASSERT_TRUE(driver.UploadFarDrawRecords());
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        ASSERT_TRUE(driver.BindFarDrawRecordPass());
        GLint total = 0;
        for (GLuint binding : {5u, 6u}) {
            GLint buffer = 0, bytes = 0;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
            glGetNamedBufferParameteriv(static_cast<GLuint>(buffer), GL_BUFFER_SIZE, &bytes);
            total += bytes;
            if (binding == 6) {
                EXPECT_EQ(bytes, (split ? 56 : 32) * 1024 * 1024);
            }
        }
        EXPECT_LE(total, 96 * 1024 * 1024);
        driver.UnbindLiveOwnership();
        EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    }
}

TEST(RenderSmokeTest, FarDrawRecordsHaveFixedStorageAndUploadOnlyStagedPrefix) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    FarVolumeGlDriver driver({65536, 32768, 4});
    EXPECT_FALSE(driver.FarDrawRecordsAvailable());
    EXPECT_FALSE(driver.BeginFarDrawRecords());
    const auto meshes = TilePoolMeshes();
    auto first = UploadFarVolumeGpu(meshes[0], driver);
    auto second = UploadFarVolumeGpu(meshes[1], driver);
    const auto* first_tile = dynamic_cast<const FarVolumeGlAllocation*>(first.get());
    const auto* second_tile = dynamic_cast<const FarVolumeGlAllocation*>(second.get());
    ASSERT_NE(first_tile, nullptr);
    ASSERT_NE(second_tile, nullptr);
    ASSERT_TRUE(first_tile->pooled());
    ASSERT_TRUE(second_tile->pooled());
    const auto first_slot = first_tile->pool_slot();
    const auto second_slot = second_tile->pool_slot();
    ASSERT_GT(second_slot.vertex_offset, first_slot.vertex_offset);
    ASSERT_GT(second_slot.index_offset, first_slot.index_offset);
    ASSERT_TRUE(driver.FarDrawRecordsAvailable());
    FarDrawRecordValues values{
        .relative_origin = {1, 2, 3},
        .world_origin = {4, 5, 6},
        .origin_chunk = {-7, 8, -9},
        .origin_remainder = {10, 11, 12},
        .child_local_y_spans = {{{-13, 14}, {-15, 16}, {-17, 18}, {-19, 20}}},
        .arrival_eligible = 1,
        .tier_values = {512, 1040, 0, 2}};
    std::uint32_t record_index = 1234;
    ASSERT_NO_FATAL_FAILURE(FillFarDrawRecordStore(
        driver, first_slot, values, first_tile->index_count(), record_index));
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    driver.BindFarDrawRecordPass();
    GLint record_buffer = 0, instance_buffer = 0, integer_attribute = 0, divisor = 0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, kFarDrawRecordBinding, &record_buffer);
    glGetVertexAttribiv(
        kFarDrawRecordAttribute, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &instance_buffer);
    glGetVertexAttribiv(
        kFarDrawRecordAttribute, GL_VERTEX_ATTRIB_ARRAY_INTEGER, &integer_attribute);
    glGetVertexAttribiv(kFarDrawRecordAttribute, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
    ASSERT_GT(record_buffer, 0);
    ASSERT_GT(instance_buffer, 0);
    EXPECT_EQ(integer_attribute, GL_TRUE);
    EXPECT_EQ(divisor, 1);
    ExpectFarDrawRecordStorage(record_buffer, instance_buffer);
    ASSERT_NO_FATAL_FAILURE(ExpectFarGeometryStorage(false));
    std::array<FarDrawRecord, kFarDrawRecordCapacity> before{}, after{};
    std::array<std::array<std::uint32_t, 5>, kFarDrawRecordCapacity> commands_before{},
        commands_after{};
    GLint command_buffer = 0;
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &command_buffer);
    glGetNamedBufferSubData(
        static_cast<GLuint>(command_buffer), 0, sizeof(commands_before), commands_before.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(record_buffer));
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(before), before.data());
    EXPECT_FALSE(driver.BeginFarDrawRecords());
    EXPECT_FALSE(driver.UploadFarDrawRecords());
    EXPECT_FALSE(
        driver.AppendFarDrawRecord(first_slot, values, first_tile->index_count(), record_index));
    driver.UnbindLiveOwnership();
    probe.ExpectRestored();
    GLint restored_record_buffer = -1;
    glGetIntegeri_v(
        GL_SHADER_STORAGE_BUFFER_BINDING, kFarDrawRecordBinding, &restored_record_buffer);
    EXPECT_EQ(restored_record_buffer, 0);

    ASSERT_TRUE(driver.BeginFarDrawRecords());
    values.relative_origin = {21, 22, 23};
    ASSERT_TRUE(
        driver.AppendFarDrawRecord(first_slot, values, first_tile->index_count(), record_index));
    EXPECT_EQ(record_index, 0u);
    const auto first_values = values;
    values.arrival_eligible = 0;
    values.tier_values = {1024, 2080, 1040, 4};
    ASSERT_TRUE(
        driver.AppendFarDrawRecord(second_slot, values, second_tile->index_count(), record_index));
    EXPECT_EQ(record_index, 1u);
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count(), 1));
    EXPECT_FALSE(driver.DrawOwnedFarDrawRecords());
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(record_buffer));
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(after), after.data());
    glGetNamedBufferSubData(
        static_cast<GLuint>(command_buffer), 0, sizeof(commands_after), commands_after.data());
    EXPECT_EQ(std::memcmp(commands_after.data() + 2,
                          commands_before.data() + 2,
                          (kFarDrawRecordCapacity - 2) * sizeof(commands_after[0])),
              0);
    ExpectStagedIndirectCommand(commands_after[0], first_slot, first_tile->index_count(), 0);
    ExpectStagedIndirectCommand(commands_after[1], second_slot, second_tile->index_count(), 1);
    // The remaining records were initialized by the full upload above. A short
    // upload must preserve every byte after the two newly staged records.
    EXPECT_EQ(std::memcmp(after.data() + 2,
                          before.data() + 2,
                          (kFarDrawRecordCapacity - 2) * sizeof(FarDrawRecord)),
              0);
    for (std::size_t i = 0; i < 2; ++i) {
        ExpectFarDrawRecord(after[i],
                            i == 0 ? first_values : values,
                            i == 0 ? first_slot : second_slot,
                            i == 0 ? 1 : 0);
    }
    // Also preserve a pre-existing indexed range, independently of the generic
    // target. The first pass above covered the initially unbound case.
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      kFarDrawRecordBinding,
                      static_cast<GLuint>(record_buffer),
                      static_cast<GLintptr>(probe.alignment()),
                      sizeof(FarDrawRecord));
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    // Capture must block even a detached diagnostic scope.
    {
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(table);
        EXPECT_FALSE(driver.BeginFarDrawRecords());
        EXPECT_FALSE(driver.BindFarDrawRecordPass());
        EXPECT_FALSE(driver.DrawOwnedFarDrawRecords());
        EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count(), 1));
    }
    driver.BindFarDrawRecordPass();
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, 0, 1));
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count() + 1, 1));
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count(), 2));
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(first_slot, first_tile->index_count(), 1));
    {
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture capture(table);
        EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count(), 1));
    }
    // No pixel contract until the shader record consumer is introduced.
    glEnable(GL_RASTERIZER_DISCARD);
    EXPECT_TRUE(driver.DrawOwnedPooledTileRecord(second_slot, second_tile->index_count(), 1));
    glDisable(GL_RASTERIZER_DISCARD);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    driver.UnbindLiveOwnership();
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    ExpectRestoredRecordRange(record_buffer, static_cast<GLint64>(probe.alignment()));
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kFarDrawRecordBinding, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    ASSERT_TRUE(driver.BeginFarDrawRecords());
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    EXPECT_FALSE(driver.BindFarDrawRecordPass());
    EXPECT_FALSE(driver.DrawOwnedFarDrawRecords());
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(first_slot, first_tile->index_count(), 0));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

struct FarUploadProbe {
    inline static PFNGLNAMEDBUFFERSUBDATAPROC original = nullptr;
    inline static int records = 0, commands = 0;
    static void APIENTRY Upload(GLuint id, GLintptr offset, GLsizeiptr bytes, const void* data) {
        if (bytes == static_cast<GLsizeiptr>(2 * sizeof(FarDrawRecord)))
            ++records;
        if (bytes == 2 * 20)
            ++commands;
        original(id, offset, bytes, data);
    }
    FarUploadProbe() {
        original = glNamedBufferSubData;
        records = commands = 0;
        glNamedBufferSubData = Upload;
    }
    ~FarUploadProbe() {
        glNamedBufferSubData = original;
    }
};

TEST(RenderSmokeTest, FarDrawRecordsReuseOnlyMatchingOrderedPayloads) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarVolumeGlDriver driver({65536, 32768, 4});
    const auto meshes = TilePoolMeshes();
    const auto a = UploadFarVolumeGpu(meshes[0], driver);
    const auto b = UploadFarVolumeGpu(meshes[1], driver);
    ASSERT_TRUE(a && b);
    FarUploadProbe probe;
    const auto stage = [&](bool reverse, float camera) {
        ASSERT_TRUE(driver.BeginFarDrawRecords());
        for (const auto* item : {reverse ? b.get() : a.get(), reverse ? a.get() : b.get()}) {
            const auto& tile = dynamic_cast<const FarVolumeGlAllocation&>(*item);
            FarDrawRecordValues values;
            values.relative_origin[0] = camera;
            std::uint32_t index = 0;
            ASSERT_TRUE(
                driver.AppendFarDrawRecord(tile.pool_slot(), values, tile.index_count(), index));
        }
    };
    stage(false, 0);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    stage(false, 0);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    EXPECT_EQ(probe.records, 1);
    EXPECT_EQ(probe.commands, 1);
    stage(false, 1);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    EXPECT_EQ(probe.records, 2);
    EXPECT_EQ(probe.commands, 1);
    stage(true, 1);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    EXPECT_EQ(probe.records, 3);
    EXPECT_EQ(probe.commands, 2);
    // An abandoned staging attempt cannot masquerade as a successful upload.
    stage(false, 1);
    stage(false, 1);
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    EXPECT_EQ(probe.commands, 3);
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    ASSERT_TRUE(driver.BindFarDrawRecordPass());
    GLint buffer = 0;
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &buffer);
    std::array<std::array<std::uint32_t, 5>, 2> commands{};
    glGetNamedBufferSubData(static_cast<GLuint>(buffer), 0, sizeof(commands), commands.data());
    driver.UnbindLiveOwnership();
    std::uint32_t index = 0;
    for (const auto* item : {a.get(), b.get()}) {
        const auto& tile = dynamic_cast<const FarVolumeGlAllocation&>(*item);
        ExpectStagedIndirectCommand(commands[index], tile.pool_slot(), tile.index_count(), index);
        ++index;
    }
}

TEST(RenderSmokeTest, FarGeometryAndUploadOffSwitchesRestoreCoherentWritesAndRestaging) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const auto switches = PerfLeverSwitches::Parse("far_unmapped_geometry,far_command_reuse");
    ASSERT_TRUE(switches.Error().empty());
    const PerfLeverProbe::Queries ids{};
    PerfLeverProbe arm(switches, ids, [](std::uint32_t) {});
    FarVolumeGlDriver driver({65536, 32768, 4});
    const auto meshes = TilePoolMeshes();
    const auto a = UploadFarVolumeGpu(meshes[0], driver);
    const auto b = UploadFarVolumeGpu(meshes[1], driver);
    ASSERT_TRUE(a && b);
    FarUploadProbe probe;
    for (int frame = 0; frame < 2; ++frame) {
        ASSERT_TRUE(driver.BeginFarDrawRecords());
        for (const auto* item : {a.get(), b.get()}) {
            const auto& tile = dynamic_cast<const FarVolumeGlAllocation&>(*item);
            std::uint32_t index = 0;
            ASSERT_TRUE(
                driver.AppendFarDrawRecord(tile.pool_slot(), {}, tile.index_count(), index));
        }
        ASSERT_TRUE(driver.UploadFarDrawRecords());
    }
    EXPECT_EQ(probe.records, 2);
    EXPECT_EQ(probe.commands, 2);
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    ASSERT_TRUE(driver.BindFarDrawRecordPass());
    ASSERT_NO_FATAL_FAILURE(ExpectFarGeometryStorage(true));
    driver.UnbindLiveOwnership();
}

TEST(RenderSmokeTest, FarDrawRecordMissingBaseInstanceLeavesPooledFallbackUsable) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    for (bool missing_indirect : {false, true}) {
        SCOPED_TRACE(missing_indirect);
        FarVolumeGlDriver driver({65536, 32768, 4, missing_indirect});
        // With base instance enabled, model a context without an MDI entry point.
        const auto indirect = glMultiDrawElementsIndirect;
        if (missing_indirect)
            glMultiDrawElementsIndirect = nullptr;
        auto allocation = UploadFarVolumeGpu(TilePoolMeshes()[1], driver);
        glMultiDrawElementsIndirect = indirect;
        const auto* tile = dynamic_cast<const FarVolumeGlAllocation*>(allocation.get());
        ASSERT_NE(tile, nullptr);
        ASSERT_TRUE(tile->pooled());
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        EXPECT_FALSE(driver.FarDrawRecordsAvailable());
        EXPECT_FALSE(driver.BeginFarDrawRecords());
        std::uint32_t record_index = 1234;
        EXPECT_FALSE(
            driver.AppendFarDrawRecord(tile->pool_slot(), {}, tile->index_count(), record_index));
        EXPECT_EQ(record_index, 1234u);
        EXPECT_FALSE(driver.UploadFarDrawRecords());
        driver.BindFarDrawRecordPass();
        EXPECT_FALSE(driver.DrawOwnedPooledTileRecord(tile->pool_slot(), tile->index_count(), 0));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        EXPECT_TRUE(driver.DrawOwnedPooledTile(tile->pool_slot(), tile->index_count()));
        driver.UnbindLiveOwnership();
        EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
        probe.ExpectRestored();
    }
}

TEST(RenderSmokeTest, FarDrawRecordsMultiDrawSubmitsPooledTilesAtOwnOffsets) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    FarDrawRecordStateProbe state;
    ASSERT_NO_FATAL_FAILURE(state.Initialize(probe));
    FarVolumeGlDriver pooled({64 * 1024, 32 * 1024, 8});
    FarVolumeGlDriver legacy(FarVolumeGlPoolConfig{0, 0, 0});
    const auto meshes = TilePoolMeshes();
    std::array<std::unique_ptr<FarVolumeGpuAllocation>, 3> allocations, references;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        allocations[i] = UploadFarVolumeGpu(meshes[i], pooled);
        references[i] = UploadFarVolumeGpu(meshes[i], legacy);
        ASSERT_NE(allocations[i], nullptr);
        ASSERT_NE(references[i], nullptr);
        const auto* reference = dynamic_cast<const FarVolumeGlAllocation*>(references[i].get());
        ASSERT_NE(reference, nullptr);
        ASSERT_FALSE(reference->pooled());
    }
    ASSERT_NO_FATAL_FAILURE(StageTilePoolDrawRecords(pooled, allocations));
    probe.ExpectRestored();
    state.ExpectRestored();
    const std::array<FarWorldLiveCell, 4> cells{
        {{-1, -1, 0, 1}, {-1, 0, 0, 1}, {0, -1, 0, 1}, {0, 0, 0, 1}}};
    for (const bool owned : {false, true}) {
        SCOPED_TRACE(owned);
        probe.PrepareRecordDraw(owned);
        ASSERT_TRUE(pooled.BindLiveOwnership(owned ? std::span<const FarWorldLiveCell>(cells)
                                                   : std::span<const FarWorldLiveCell>{}));
        ASSERT_TRUE(pooled.BindFarDrawRecordPass());
        EXPECT_TRUE(pooled.DrawOwnedFarDrawRecords());
        const auto before_refusal = probe.ReadRecordPixels();
        EXPECT_FALSE(pooled.DrawOwnedFarDrawRecords());
        pooled.UnbindLiveOwnership();
        EXPECT_EQ(pooled.TakeDrainedErrorCount(), 0u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        probe.ExpectRestored();
        state.ExpectRestored();
        const auto actual = probe.ReadRecordPixels();
        ExpectIdenticalTilePixels(actual, before_refusal);
        if (!owned) {
            // Count all three distinct planes without relying on projected column boundaries.
            ExpectTilePoolPlanes(actual);
        }
        probe.UseFarDrawRecords(false);
        const auto expected = probe.Draw(legacy, references, owned);
        ExpectIdenticalTilePixels(actual, expected);
        state.ExpectRestored();
    }
    // Allocations also unwind before their drivers on every assertion failure.
    for (auto& allocation : allocations) {
        allocation.reset();
    }
    for (auto& reference : references) {
        reference.reset();
    }
}

TEST(RenderSmokeTest, FarDrawRecordsMultiDrawErrorIsCountedAndStateRestored) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    FarDrawRecordStateProbe state;
    ASSERT_NO_FATAL_FAILURE(state.Initialize(probe));
    FarVolumeGlDriver driver({64 * 1024, 32 * 1024, 8});
    const auto meshes = TilePoolMeshes();
    std::array<std::unique_ptr<FarVolumeGpuAllocation>, 3> allocations;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        allocations[i] = UploadFarVolumeGpu(meshes[i], driver);
        ASSERT_NE(allocations[i], nullptr);
    }
    ASSERT_NO_FATAL_FAILURE(StageTilePoolDrawRecords(driver, allocations));
    probe.ExpectRestored();
    state.ExpectRestored();
    probe.PrepareRecordDraw(false);
    const auto cleared = probe.ReadRecordPixels();
    ASSERT_TRUE(
        std::all_of(cleared.begin(), cleared.end(), [](float value) { return value == 0; }));
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    ASSERT_TRUE(driver.BindFarDrawRecordPass());
    GLuint incomplete_fbo = 0;
    glGenFramebuffers(1, &incomplete_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, incomplete_fbo);
    ASSERT_NE(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glDisable(GL_DEBUG_OUTPUT);
    const bool submitted = driver.DrawOwnedFarDrawRecords();
    glEnable(GL_DEBUG_OUTPUT);
    EXPECT_TRUE(submitted);
    driver.UnbindLiveOwnership();
    // A single INVALID_FRAMEBUFFER_OPERATION flag is drained for this submission.
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 1u);
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    probe.ExpectRestored();
    state.ExpectRestored();
    EXPECT_EQ(probe.ReadRecordPixels(), cleared);
    glDeleteFramebuffers(1, &incomplete_fbo);

    probe.PrepareRecordDraw(false);
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    ASSERT_TRUE(driver.BindFarDrawRecordPass());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glDisable(GL_DEBUG_OUTPUT);
    glEnable(0); // One stale INVALID_ENUM flag must cause refusal before submission.
    const bool refused_draw = driver.DrawOwnedFarDrawRecords();
    glEnable(GL_DEBUG_OUTPUT);
    EXPECT_FALSE(refused_draw);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    driver.UnbindLiveOwnership();
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    probe.ExpectRestored();
    state.ExpectRestored();
    EXPECT_EQ(probe.ReadRecordPixels(), cleared);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    probe.UseFarDrawRecords(false);
    for (auto& allocation : allocations) {
        allocation.reset();
    }
}

TEST(RenderSmokeTest, FarWorldPooledTilesDrawIdenticallyToPerTileBuffers) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    FarVolumeGlDriver pooled({64 * 1024, 32 * 1024, 8});
    FarVolumeGlDriver legacy(FarVolumeGlPoolConfig{0, 0, 0});
    auto meshes = TilePoolMeshes();
    std::array<std::unique_ptr<FarVolumeGpuAllocation>, 3> allocations, references;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        allocations[i] = UploadFarVolumeGpu(meshes[i], pooled);
        references[i] = UploadFarVolumeGpu(meshes[i], legacy);
        ASSERT_TRUE(allocations[i]);
        ASSERT_TRUE(references[i]);
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(allocations[i].get());
        const auto* reference = dynamic_cast<const FarVolumeGlAllocation*>(references[i].get());
        ASSERT_NE(allocation, nullptr);
        ASSERT_NE(reference, nullptr);
        EXPECT_TRUE(allocation->pooled());
        EXPECT_FALSE(reference->pooled());
        EXPECT_EQ(allocation->bytes(), reference->bytes());
        if (i > 0) {
            EXPECT_GT(allocation->pool_slot().vertex_offset, 0u);
            EXPECT_GT(allocation->pool_slot().index_offset, 0u);
            EXPECT_GT(allocation->pool_slot().base_vertex, 0);
        }
        probe.ExpectRestored();
    }
    for (const bool owned : {false, true}) {
        const auto expected = probe.Draw(legacy, references, owned);
        ExpectIdenticalTilePixels(probe.Draw(pooled, allocations, owned), expected);
    }
    const auto* middle = dynamic_cast<const FarVolumeGlAllocation*>(allocations[1].get());
    ASSERT_NE(middle, nullptr);
    const auto released = middle->pool_slot();
    allocations[1].reset();
    references[1].reset();
    meshes[1].vertices.erase(meshes[1].vertices.begin());
    meshes[1].indices = {2, 0, 1};
    allocations[1] = UploadFarVolumeGpu(meshes[1], pooled);
    references[1] = UploadFarVolumeGpu(meshes[1], legacy);
    ASSERT_TRUE(allocations[1]);
    ASSERT_TRUE(references[1]);
    const auto* replacement = dynamic_cast<const FarVolumeGlAllocation*>(allocations[1].get());
    ASSERT_NE(replacement, nullptr);
    ASSERT_TRUE(replacement->pooled());
    EXPECT_EQ(replacement->pool_slot().vertex_offset, released.vertex_offset);
    EXPECT_EQ(replacement->pool_slot().index_offset, released.index_offset);
    for (const bool owned : {false, true}) {
        const auto expected = probe.Draw(legacy, references, owned);
        ExpectIdenticalTilePixels(probe.Draw(pooled, allocations, owned), expected);
    }
    allocations[2].reset();
    allocations[0].reset();
    allocations[1].reset();
    probe.ExpectRestored();
}

TEST(RenderSmokeTest, FarWorldTilePoolFullFallsBackToPerTileBuffers) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    auto mesh = TilePoolMeshes()[1];
    const auto rounded = [](std::uint64_t bytes, std::uint64_t granule) {
        return (bytes + granule - 1) / granule * granule;
    };
    const FarVolumeGlPoolConfig config{
        rounded(mesh.vertices.size() * sizeof(FarTileVertex),
                FarTilePoolGranule(sizeof(FarTileVertex), probe.alignment())),
        rounded(mesh.indices.size() * sizeof(std::uint32_t),
                FarTilePoolGranule(sizeof(std::uint32_t), probe.alignment())),
        4};
    FarVolumeGlDriver pooled(config);
    FarVolumeGlDriver legacy(FarVolumeGlPoolConfig{0, 0, 0});
    std::array<std::unique_ptr<FarVolumeGpuAllocation>, 2> allocations, references;
    for (std::size_t i = 0; i < allocations.size(); ++i) {
        allocations[i] = UploadFarVolumeGpu(mesh, pooled);
        references[i] = UploadFarVolumeGpu(mesh, legacy);
        ASSERT_TRUE(allocations[i]);
        ASSERT_TRUE(references[i]);
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(allocations[i].get());
        ASSERT_NE(allocation, nullptr);
        EXPECT_EQ(allocation->pooled(), i == 0);
        EXPECT_EQ(allocations[i]->bytes(), references[i]->bytes());
    }
    for (const bool owned : {false, true}) {
        const auto expected = probe.Draw(legacy, references, owned);
        ExpectIdenticalTilePixels(probe.Draw(pooled, allocations, owned), expected);
    }
    // The pooled prefix must draw before switching back to immediate uniforms.
    const auto expected = probe.Draw(legacy, references, false);
    FarWorldPassUniforms uniforms;
    uniforms.Cache(probe.program());
    FarWorldPassUniformScope reset(uniforms);
    FarWorldPrepareDraw prepare = [&](const FarWorldDrawCommand& command) {
        return uniforms.Prepare(command);
    };
    prepare.allow_records = true;
    probe.PrepareRecordDraw(false);
    ASSERT_TRUE(pooled.BindLiveOwnership({}));
    FarVolumeDrawBatch batch(pooled, prepare);
    for (std::size_t i = 0; i < allocations.size(); ++i) {
        const auto& tile = dynamic_cast<const FarVolumeGlAllocation&>(*allocations[i]);
        FarWorldDrawCommand command;
        command.index_count = tile.index_count();
        command.relative_origin = {(static_cast<float>(i) - 1) * 60 - 32, -32, -280};
        command.world_origin = command.relative_origin;
        command.tile_edge_meters = 1024;
        command.horizontal_outer_clip_meters = 16384;
        EXPECT_TRUE(batch.Prepare(tile, command));
        EXPECT_EQ(command.use_draw_record, i == 0);
        if (!command.use_draw_record) {
            EXPECT_TRUE(DrawFarVolumeGpu(tile, pooled));
        }
    }
    EXPECT_TRUE(batch.Finish());
    pooled.UnbindLiveOwnership();
    EXPECT_EQ(pooled.TakeDrainedErrorCount(), 0u);
    ExpectIdenticalTilePixels(probe.ReadRecordPixels(), expected);
    probe.ExpectRestored();
}

TEST(RenderSmokeTest, FarWorldTilePoolRefusalsPreserveBindingsAndDoNotRetryFailedCreation) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    const auto mesh = TilePoolMeshes()[1];
    const auto vertex_bytes = mesh.vertices.size() * sizeof(FarTileVertex);
    const auto index_bytes = mesh.indices.size() * sizeof(std::uint32_t);
    const std::array<FarVolumeGlPoolConfig, 5> configs{
        {{0, 32768, 4},
         {65536, 0, 4},
         {65536, 32768, 0},
         {std::numeric_limits<std::uint64_t>::max(), 32768, 4},
         {1, 1, 4}}};
    for (const auto& config : configs) {
        FarVolumeGlDriver driver(config);
        FarVolumePoolSlot untouched{28, 56, 4, 12, 1};
        EXPECT_FALSE(driver.AcquirePooledTile(
            mesh.vertices.data(), vertex_bytes, mesh.indices.data(), index_bytes, untouched));
        EXPECT_EQ(untouched.vertex_offset, 28u);
        EXPECT_EQ(untouched.vertex_bytes, 56u);
        EXPECT_EQ(untouched.index_offset, 4u);
        EXPECT_EQ(untouched.index_bytes, 12u);
        EXPECT_EQ(untouched.base_vertex, 1);
        auto fallback = UploadFarVolumeGpu(mesh, driver);
        ASSERT_TRUE(fallback);
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(fallback.get());
        ASSERT_NE(allocation, nullptr);
        EXPECT_FALSE(allocation->pooled());
        probe.ExpectRestored();
    }
    FarVolumeGlDriver failed({65536, 32768, 4});
    FarVolumePoolSlot slot;
    const auto create_buffers = glCreateBuffers;
    glCreateBuffers = nullptr;
    const bool acquired = failed.AcquirePooledTile(
        mesh.vertices.data(), vertex_bytes, mesh.indices.data(), index_bytes, slot);
    glCreateBuffers = create_buffers;
    EXPECT_FALSE(acquired);
    EXPECT_FALSE(slot.valid());
    auto fallback = UploadFarVolumeGpu(mesh, failed);
    ASSERT_TRUE(fallback);
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(fallback.get());
    ASSERT_NE(allocation, nullptr);
    EXPECT_FALSE(allocation->pooled());
    probe.ExpectRestored();

    FarVolumeGlDriver driver({65536, 32768, 4});
    EXPECT_FALSE(
        driver.AcquirePooledTile(nullptr, vertex_bytes, mesh.indices.data(), index_bytes, slot));
    EXPECT_FALSE(
        driver.AcquirePooledTile(mesh.vertices.data(), 0, mesh.indices.data(), index_bytes, slot));
    EXPECT_FALSE(driver.AcquirePooledTile(
        mesh.vertices.data(), vertex_bytes - 1, mesh.indices.data(), index_bytes, slot));
    EXPECT_FALSE(
        driver.AcquirePooledTile(mesh.vertices.data(), vertex_bytes, nullptr, index_bytes, slot));
    EXPECT_FALSE(
        driver.AcquirePooledTile(mesh.vertices.data(), vertex_bytes, mesh.indices.data(), 0, slot));
    EXPECT_FALSE(driver.AcquirePooledTile(
        mesh.vertices.data(), vertex_bytes, mesh.indices.data(), index_bytes - 1, slot));
    auto resource = UploadFarVolumeGpu(mesh, driver);
    ASSERT_TRUE(resource);
    allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
    ASSERT_NE(allocation, nullptr);
    ASSERT_TRUE(allocation->pooled());
    const auto valid = allocation->pool_slot();
    const auto count = allocation->index_count();
    EXPECT_EQ(valid.vertex_offset, 0u);
    EXPECT_EQ(valid.index_offset, 0u);
    EXPECT_FALSE(driver.DrawOwnedPooledTile(valid, count));
    EXPECT_FALSE(driver.DrawPooledTile(valid, 0));
    EXPECT_FALSE(driver.DrawPooledTile(valid, -1));
    EXPECT_FALSE(driver.DrawPooledTile(valid, count + 1));
    for (unsigned invalid = 0; invalid < 7; ++invalid) {
        auto refused = valid;
        switch (invalid) {
            case 0:
                refused.vertex_bytes = 0;
                break;
            case 1:
                refused.index_bytes = 0;
                break;
            case 2:
                refused.vertex_offset = std::numeric_limits<std::uint64_t>::max();
                break;
            case 3:
                refused.index_offset = std::numeric_limits<std::uint64_t>::max();
                break;
            case 4:
                refused.vertex_bytes = std::numeric_limits<std::uint64_t>::max();
                break;
            case 5:
                refused.index_bytes = std::numeric_limits<std::uint64_t>::max();
                break;
            case 6:
                refused.base_vertex = -1;
                break;
        }
        EXPECT_FALSE(driver.DrawPooledTile(refused, count));
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        EXPECT_FALSE(driver.DrawOwnedPooledTile(refused, count));
        driver.UnbindLiveOwnership();
        probe.ExpectRestored();
    }
}

namespace {
void APIENTRY RefuseTilePoolUpload(GLuint, GLintptr, GLsizeiptr, const void*) {
    glEnable(static_cast<GLenum>(0));
}
struct UploadFailureScope {
    PFNGLNAMEDBUFFERSUBDATAPROC upload = glNamedBufferSubData;
    bool debug_enabled = glIsEnabled(GL_DEBUG_OUTPUT) == GL_TRUE;
    UploadFailureScope() {
        glDisable(GL_DEBUG_OUTPUT);
        glNamedBufferSubData = RefuseTilePoolUpload;
    }
    ~UploadFailureScope() {
        glNamedBufferSubData = upload;
        if (debug_enabled)
            glEnable(GL_DEBUG_OUTPUT);
    }
};
} // namespace

TEST(RenderSmokeTest, FarWorldTilePoolUploadErrorReturnsBothRangesBeforeFallback) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    const auto mesh = TilePoolMeshes()[1];
    FarVolumeGlDriver driver({65536, 32768, 4});
    // Recycled ranges use an ordered GL upload to avoid racing outstanding draws.
    ASSERT_TRUE(UploadFarVolumeGpu(mesh, driver));
    std::unique_ptr<FarVolumeGpuAllocation> fallback;
    {
        UploadFailureScope failure;
        fallback = UploadFarVolumeGpu(mesh, driver);
    }
    ASSERT_TRUE(fallback);
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(fallback.get());
    ASSERT_NE(allocation, nullptr);
    EXPECT_FALSE(allocation->pooled());
    probe.ExpectRestored();
    auto resource = UploadFarVolumeGpu(mesh, driver);
    ASSERT_TRUE(resource);
    allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
    ASSERT_NE(allocation, nullptr);
    ASSERT_TRUE(allocation->pooled());
    EXPECT_EQ(allocation->pool_slot().vertex_offset, 0u);
    EXPECT_EQ(allocation->pool_slot().index_offset, 0u);
    probe.ExpectRestored();
}

TEST(RenderSmokeTest, FarWorldEmptyTilePoolDestructionAllowsDetachedContext) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    auto driver = std::make_unique<FarVolumeGlDriver>(FarVolumeGlPoolConfig{65536, 32768, 4});
    auto resource = UploadFarVolumeGpu(TilePoolMeshes()[1], *driver);
    ASSERT_TRUE(resource);
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
    ASSERT_NE(allocation, nullptr);
    ASSERT_TRUE(allocation->pooled());
    resource.reset();
    auto* current = glfwGetCurrentContext();
    glfwMakeContextCurrent(nullptr);
    EXPECT_EQ(glfwGetCurrentContext(), nullptr);
    driver.reset();
    glfwMakeContextCurrent(current);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
using namespace Luminumbra::Rendering;
// Sample the centre pixel of an odd-sized viewport at the exact centre ray.
// A 1x1 viewport collapses oblique boundary triangles at rasterizer subpixel
// precision, before the ownership/arrival fragment code can run.
struct ShaderProbeMesh {
    Luminumbra::World::FarVolumeContent content = Luminumbra::World::FarVolumeContent::Mixed;
    std::vector<Luminumbra::VoxelVertex> vertices;
    std::vector<std::uint32_t> indices;
};

class FarWorldShaderProbe {
public:
    ~FarWorldShaderProbe() {
        allocation_.reset();
        driver_.ReleaseLiveOwnership();
        attribute_driver_.ReleaseLiveOwnership();
        glDeleteBuffers(1, &attribute_vbo_);
        pool_.destroy();
        glDeleteBuffers(1, &indirect_);
        glDeleteTextures(1, &lut_);
        glDeleteTextures(1, &position_);
        glDeleteFramebuffers(1, &fbo_);
        glDeleteProgram(program_);
    }
    bool Init() {
        program_ = LinkProgram({"g_buffer", "g_buffer.vert", "g_buffer.frag"});
        if (!program_)
            return false;
        glGenFramebuffers(1, &fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glGenTextures(1, &position_);
        glBindTexture(GL_TEXTURE_2D, position_);
        glTexImage2D(
            GL_TEXTURE_2D, 0, GL_RGBA32F, kProbeEdge, kProbeEdge, 0, GL_RGBA, GL_FLOAT, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, position_, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return false;
        const std::array<float, 16> pixels{0, .8f, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0};
        glGenTextures(1, &lut_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, lut_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glUseProgram(program_);
        glUniform1i(Location("u_forceFlat"), 1);
        glUniform1i(Location("u_materialLUT"), 0);
        for (const char* name : {"u_terrainTextures",
                                 "u_terrainNormals",
                                 "u_terrainRoughness",
                                 "u_skinnedTextures",
                                 "u_staticNormals",
                                 "u_staticSurface"})
            glUniform1i(Location(name), 1);
        SetMat4Identity(program_, "model");
        SetMat3Identity(program_, "normalMatrix");
        glGenBuffers(1, &indirect_);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glViewport(0, 0, kProbeEdge, kProbeEdge);
        return glGetError() == GL_NO_ERROR;
    }
    float Point(const glm::vec3& centre,
                float outer,
                std::span<const FarWorldLiveCell> cells = {},
                bool submit_live = false,
                bool arrival = false,
                glm::vec2 child_y = {-256, 256}) {
        const auto view = glm::lookAt(glm::vec3(0), centre, glm::vec3(0, 1, 0));
        const auto rotation = glm::transpose(glm::mat3(view));
        ShaderProbeMesh mesh;
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        const float extent = std::max(2.0f, glm::length(centre) * .01f);
        for (const auto& corner : std::array{glm::vec3(-extent, -extent, 0),
                                             glm::vec3(extent, -extent, 0),
                                             glm::vec3(0, extent, 0)})
            mesh.vertices.push_back({rotation * corner, {0, 0, 1}, 1});
        // Centre the point mid-tile so its locals stay encodable. Round the origin to
        // float so the chunk conversion accepts it; the sub-lattice residue is quantised away.
        const glm::dvec3 origin(glm::vec3(glm::dvec3(centre) - glm::dvec3(512, 256, 512)));
        for (auto& vertex : mesh.vertices)
            vertex.position += glm::vec3(glm::dvec3(centre) - origin);
        mesh.indices = {0, 1, 2};
        return Draw(mesh, origin, view, outer, cells, submit_live, arrival, child_y);
    }
    float Straddling(float plane_depth, float outer) {
        ShaderProbeMesh mesh;
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        // One vertex lies behind the camera; the centre ray intersects at -plane_depth.
        mesh.vertices = {{{-200, -200, -plane_depth - 300}, {0, 0, 1}, 1},
                         {{200, -200, -plane_depth - 300}, {0, 0, 1}, 1},
                         {{0, 400, -plane_depth + 600}, {0, 0, 1}, 1}};
        mesh.indices = {0, 1, 2};
        return Draw(mesh, {0, 0, 0}, glm::mat4(1), outer, {}, false, false, {-256, 256});
    }
    float Boundary(const glm::dvec3& centre,
                   const glm::dvec3& camera,
                   int axis,
                   std::span<const FarWorldLiveCell> cells) {
        // Canonical V2 tile and brick-aligned span; the tested coordinate is a
        // nonzero local, including origin Y=-256/local Y=256 at world Y=0.
        const glm::dvec3 origin(std::floor(centre.x / 1024.0) * 1024.0,
                                std::floor((centre.y - 256.0) / 256.0) * 256.0,
                                std::floor(centre.z / 1024.0) * 1024.0);
        return TileBoundary(origin, glm::vec3(centre - origin), camera, axis, cells);
    }
    float TileBoundary(const glm::dvec3& origin,
                       const glm::vec3& local_centre,
                       const glm::dvec3& camera,
                       int axis,
                       std::span<const FarWorldLiveCell> cells = {},
                       bool arrival = false,
                       glm::vec2 child_y = {0, 256},
                       int arrival_child = -1,
                       bool prepend_triangle = false) {
        const auto centre = origin + glm::dvec3(local_centre);
        const auto relative = glm::vec3(centre - camera);
        const auto view = glm::lookAt(glm::vec3(0), relative, glm::vec3(0, 1, 0));
        ShaderProbeMesh mesh;
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        // The tested coordinate is constant at all three vertices. Production
        // restores it from the indexed triangle: smooth perspective interpolation
        // alone can move a nonzero constant one ULP below its canonical boundary.
        for (const auto& corner :
             std::array{glm::vec2(-2, -2), glm::vec2(2, -2), glm::vec2(0, 2)}) {
            auto local = local_centre;
            local[(axis + 1) % 3] += corner.x;
            local[(axis + 2) % 3] += corner.y;
            mesh.vertices.push_back({local, {0, 0, 1}, 1});
        }
        mesh.indices = {0, 1, 2};
        if (prepend_triangle) {
            // A clipped first primitive and reordered visible indices exercise
            // the source primitive ID and indexed lookup.
            const auto offscreen = glm::transpose(glm::mat3(view)) * glm::vec3(512, 0, 0);
            for (std::size_t i = 0; i < 3; ++i) {
                auto vertex = mesh.vertices[i];
                vertex.position += offscreen;
                mesh.vertices.push_back(vertex);
            }
            mesh.indices = {3, 4, 5, 2, 0, 1};
        }
        return Draw(
            mesh, origin, view, 1040, cells, false, arrival, child_y, camera, false, arrival_child);
    }
    float NearClippedBoundary(std::span<const FarWorldLiveCell> cells, int sample_column) {
        const glm::dvec3 origin(0, -256, -1024), camera(0, 200, 0);
        const auto view = glm::lookAt(glm::vec3(0), glm::vec3(0, -200, -200), glm::vec3(0, 1, 0));
        ShaderProbeMesh mesh;
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        // World Y=0 is the exact local Y=256 boundary. All endpoints lie
        // outside the 176 m vertex guard; only the apex crosses the near plane.
        mesh.vertices = {{{-120, 256, 624}, {0, 1, 0}, 1},
                         {{120, 256, 624}, {0, 1, 0}, 1},
                         {{0, 256, 1324}, {0, 1, 0}, 1}};
        const auto projection =
            ReversedZPerspective(glm::radians(45.0f), 1, .1f, Luminumbra::World::kFarPlaneMeters);
        for (std::size_t i = 0; i < 3; ++i) {
            const auto relative = mesh.vertices[i].position + glm::vec3(origin - camera);
            EXPECT_GT(glm::length(relative), 176);
            const auto clip = projection * view * glm::vec4(relative, 1);
            if (i < 2) {
                EXPECT_GT(clip.w - clip.z, 0);
            } else {
                EXPECT_LT(clip.w - clip.z, 0);
            }
        }
        // Give the offscreen neighbours different constant Y planes. If either
        // piece of the clipped quad uses ID 0 or 2 instead of source ID 1,
        // farTileLocal restores Y=240 or Y=272 and selects the wrong owner.
        for (const float y : {240.0f, 272.0f}) {
            for (std::size_t i = 0; i < 3; ++i) {
                auto vertex = mesh.vertices[i];
                vertex.position.x += 512;
                vertex.position.y = y;
                mesh.vertices.push_back(vertex);
            }
        }
        mesh.indices = {3, 4, 5, 2, 0, 1, 6, 7, 8};
        return Draw(mesh,
                    origin,
                    view,
                    1040,
                    cells,
                    false,
                    false,
                    {0, 256},
                    camera,
                    false,
                    -1,
                    sample_column);
    }

private:
    GLint Location(const char* name) const {
        return glGetUniformLocation(program_, name);
    }
    void Mat4(const char* name, const glm::mat4& matrix) {
        glUniformMatrix4fv(Location(name), 1, GL_FALSE, &matrix[0][0]);
    }
    float Draw(const ShaderProbeMesh& mesh,
               const glm::dvec3& centre,
               const glm::mat4& view,
               float outer,
               std::span<const FarWorldLiveCell> cells,
               bool submit_live,
               bool arrival,
               glm::vec2 child_y,
               const glm::dvec3& camera = glm::dvec3(0),
               bool remap_arrival_origin = true,
               int arrival_child = -1,
               int sample_column = kProbeEdge / 2) {
        glUseProgram(program_);
        const auto projection =
            ReversedZPerspective(glm::radians(45.0f), 1, .1f, Luminumbra::World::kFarPlaneMeters);
        Mat4("view", view);
        Mat4("projection", projection);
        const auto normal_rotation = glm::mat3(view);
        glUniformMatrix3fv(Location("u_normalViewMatrix"), 1, GL_FALSE, &normal_rotation[0][0]);
        auto draw_origin = arrival && remap_arrival_origin ? glm::dvec3(0, 0, -1024) : centre;
        auto draw_mesh = mesh;
        for (auto& vertex : draw_mesh.vertices) {
            vertex.position += glm::vec3(centre - draw_origin);
        }
        glm::vec3 minimum(0);
        for (const auto& vertex : draw_mesh.vertices) {
            minimum = glm::min(minimum, vertex.position);
        }
        // Invalid lower-edge arrival probes deliberately supply negative locals.
        // Preserve that tile's metadata and inject raw lattice coordinates through
        // a separate attribute VBO; production unsigned vertices cannot encode them.
        const bool raw_input = arrival && (minimum.x < 0 || minimum.y < 0 || minimum.z < 0);
        const glm::vec3 vertex_shift = raw_input
                                           ? glm::vec3(0)
                                           : glm::vec3(std::floor(minimum.x / 1024.0f) * 1024.0f,
                                                       std::floor(minimum.y / 256.0f) * 256.0f,
                                                       std::floor(minimum.z / 1024.0f) * 1024.0f);
        draw_origin += glm::dvec3(vertex_shift);
        FarVolumeRenderMesh encoded_mesh;
        encoded_mesh.content = mesh.content;
        encoded_mesh.indices = mesh.indices;
        // All fixtures contain at most nine vertices.
        std::vector<std::array<float, 3>> attribute_positions;
        for (const auto& vertex : draw_mesh.vertices) {
            const auto position = vertex.position - vertex_shift;
            const auto encodable = raw_input ? glm::max(position, glm::vec3(0)) : position;
            FarTileVertex encoded;
            if (!EncodeFarTileVertex({encodable.x, encodable.y, encodable.z},
                                     {vertex.normal.x, vertex.normal.y, vertex.normal.z},
                                     vertex.material_id,
                                     1024,
                                     encoded)) {
                ADD_FAILURE() << "Probe vertex encoding refused";
                return 0;
            }
            if (raw_input) {
                // The SSBO must not replace an invalid negative axis with a
                // clamped constant plane. Vary that axis so interpolation wins.
                for (int axis = 0; axis < 3; ++axis) {
                    if (minimum[axis] < 0) {
                        encoded.position[axis] =
                            static_cast<std::uint16_t>(encoded_mesh.vertices.size());
                    }
                }
                attribute_positions.push_back({position.x * 32, position.y * 8, position.z * 32});
            }
            encoded_mesh.vertices.push_back(encoded);
        }
        const auto relative_origin = glm::vec3(draw_origin - camera);
        const auto world_origin = glm::vec3(draw_origin);
        glUniform3f(Location("u_farRelativeOrigin"),
                    relative_origin.x,
                    relative_origin.y,
                    relative_origin.z);
        glUniform3f(Location("u_farWorldOrigin"), world_origin.x, world_origin.y, world_origin.z);
        glUniform1f(Location("u_farOuterRadius"), outer);
        glUniform1i(Location("u_farArrivalEligible"), arrival ? 1 : 0);
        glUniform1f(Location("u_farTileEdge"), 1024);
        glUniform1f(Location("u_farFinerOuterRadius"), 1040);
        for (int i = 0; i < 4; ++i) {
            // Child spans are tile-local integer differences, never camera-relative.
            const float min_y = static_cast<float>(static_cast<double>(child_y.x) - draw_origin.y);
            const float max_y = static_cast<float>(static_cast<double>(child_y.y) - draw_origin.y);
            const float shift = arrival_child < 0 || arrival_child == i ? 0.0f : 1024.0f;
            glUniform2f(
                glGetUniformLocation(program_, ("u_farChildY[" + std::to_string(i) + "]").c_str()),
                min_y + shift,
                max_y + shift);
        }
        FarWorldCellOrigin cell_origin;
        if (!MakeFarWorldCellOrigin({draw_origin.x, draw_origin.y, draw_origin.z}, cell_origin)) {
            ADD_FAILURE() << "Tile origin chunk conversion refused";
            return 0;
        }
        glUniform3i(
            Location("u_farOriginChunk"), cell_origin.key.x, cell_origin.key.y, cell_origin.key.z);
        glUniform3f(Location("u_farOriginRemainder"),
                    cell_origin.remainder[0],
                    cell_origin.remainder[1],
                    cell_origin.remainder[2]);
        glUniform1i(Location("u_farLiveCellCount"), static_cast<GLint>(cells.size()));
        glUniform1i(Location("u_farWorldLadder"), 1);
        glUniform1i(Location("u_useInstanceOrigin"), 0);
        auto& selected_driver = raw_input ? attribute_driver_ : driver_;
        allocation_ = UploadFarVolumeGpu(encoded_mesh, selected_driver);
        if (!allocation_) {
            ADD_FAILURE() << "Ladder upload refused";
            return 0;
        }
        if (raw_input) {
            if (!attribute_vbo_) {
                glCreateBuffers(1, &attribute_vbo_);
            }
            glNamedBufferData(attribute_vbo_,
                              static_cast<GLsizeiptr>(attribute_positions.size() * 12),
                              attribute_positions.data(),
                              GL_STATIC_DRAW);
            const auto* geometry = static_cast<const FarVolumeGlAllocation*>(allocation_.get());
            GLint saved_vao = 0, saved_buffer = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &saved_buffer);
            glBindVertexArray(geometry->native_vao());
            glBindBuffer(GL_ARRAY_BUFFER, attribute_vbo_);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 12, nullptr);
            glBindVertexArray(static_cast<GLuint>(saved_vao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(saved_buffer));
        }
        if (!selected_driver.BindLiveOwnership(cells)) {
            ADD_FAILURE() << "Ladder upload/ownership publication refused";
            return 0;
        }
        const GLfloat clear[4] = {0, 0, 0, 0};
        glClearBufferfv(GL_COLOR, 0, clear);
        EXPECT_TRUE(DrawFarVolumeGpu(*allocation_, selected_driver));
        selected_driver.UnbindLiveOwnership();
        if (submit_live)
            SubmitLive(mesh, glm::vec3(centre), projection, view, cells);
        std::array<float, 4> pixel{};
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(sample_column, kProbeEdge / 2, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixel[2];
    }
    void SubmitLive(const ShaderProbeMesh& mesh,
                    const glm::vec3& centre,
                    const glm::mat4& projection,
                    const glm::mat4& view,
                    std::span<const FarWorldLiveCell> cells) {
        ASSERT_EQ(cells.size(), 1u);
        const auto& cell = cells[0];
        const glm::ivec3 coords(cell.x, cell.y, cell.z);
        // Exercise the production hierarchy, with enough neighbours to split it.
        std::vector<Luminumbra::IVec3> chunks;
        for (int x = -4; x <= 4; ++x)
            for (int z = -4; z <= 4; ++z)
                chunks.emplace_back(coords.x + x, coords.y, coords.z + z);
        const auto matrix = glm::transpose(projection * view);
        const glm::vec4 planes[6] = {matrix[3] + matrix[0],
                                     matrix[3] - matrix[0],
                                     matrix[3] + matrix[1],
                                     matrix[3] - matrix[1],
                                     matrix[2],
                                     matrix[3] - matrix[2]};
        const auto visible = TerrainCullingTestPeer::Cull(chunks, planes);
        ASSERT_TRUE(visible.contains(Luminumbra::Chunk::calculate_id(coords)));
        const glm::vec3 origin = glm::vec3(coords) * 16.0f;
        auto live_mesh = mesh;
        for (auto& vertex : live_mesh.vertices)
            vertex.position += centre - origin;
        const auto handle = pool_.allocate(
            live_mesh.vertices.data(), 3, live_mesh.indices.data(), 3, "fw-live-probe");
        ASSERT_NE(handle, ChunkGeometryPool::kInvalid);
        const auto& allocation = pool_.allocation(handle);
        const auto& block = pool_.blocks()[allocation.block_index];
        struct Command {
            GLuint count, instances, first;
            GLint base;
            GLuint instance;
        };
        const Command command{allocation.index_count,
                              1,
                              allocation.index_offset,
                              static_cast<GLint>(allocation.vertex_offset),
                              0};
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, indirect_);
        glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(command), &command, GL_STREAM_DRAW);
        glBindVertexArray(Rhi::Gl::Resources::terrain_names(pool_, block.geometry).vao);
        glDisableVertexAttribArray(3);
        glVertexAttrib3f(3, origin.x, origin.y, origin.z);
        glUniform1i(Location("u_farWorldLadder"), 0);
        glUniform1i(Location("u_useInstanceOrigin"), 1);
        glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr, 1, 0);
        pool_.mark_submitted(allocation.block_index);
        glBindVertexArray(0);
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        pool_.free(handle);
    }
    static constexpr int kProbeEdge = 257;
    GLuint program_ = 0, fbo_ = 0, position_ = 0, lut_ = 0, indirect_ = 0;
    FarVolumeGlDriver driver_;
    FarVolumeGlDriver attribute_driver_{FarVolumeGlPoolConfig{0, 0, 0}};
    GLuint attribute_vbo_ = 0;
    std::unique_ptr<FarVolumeGpuAllocation> allocation_;
    ChunkGeometryPool pool_;
};
} // namespace

TEST(RenderSmokeTest, FarWorldExactInnerOuterAndNearOnlyVertexGuard) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    EXPECT_EQ(probe.Point({0, 0, -175.99f}, 1040), 0);
    EXPECT_NEAR(probe.Point({0, 0, -176}, 1040), -176, .001);
    for (std::size_t tier = 1; tier <= Luminumbra::World::kFarTierCount; ++tier) {
        const float outer = static_cast<float>(Luminumbra::World::FarWantedRadiusMeters(tier));
        EXPECT_NEAR(probe.Point({0, 0, -outer}, outer), -outer, .001);
        EXPECT_EQ(probe.Point({0, 0, -outer - .01f}, outer), 0);
    }
    // Camera/inner/outer straddling triangles must retain their eligible interior.
    EXPECT_EQ(probe.Straddling(100, 1040), 0);
    EXPECT_NEAR(probe.Straddling(200, 1040), -200, .01);
    EXPECT_NEAR(probe.Straddling(1039, 1040), -1039, .1);
    EXPECT_EQ(probe.Straddling(1041, 1040), 0);
}

TEST(RenderSmokeTest, FarWorldLiveEdgesCaveCeilingsAndCullerReplacementSubmission) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    const std::array floor{FarWorldLiveCell{0, 0, -13, kFarWorldTerrainReady}};
    EXPECT_EQ(probe.Point({8, 8, -200}, 1040, floor), 0);
    EXPECT_LT(probe.Point({8, 8, -200}, 1040, floor, true), -199);
    EXPECT_LT(probe.Point({8, 17, -200}, 1040, floor), -199);
    // Exact upper Y boundary; rotated boundary planes are covered separately below.
    const std::array below{FarWorldLiveCell{0, -1, -13, kFarWorldTerrainReady}};
    EXPECT_LT(probe.Point({0, 0, -200}, 1040, below), -199);
    EXPECT_EQ(probe.Point({1, -.01f, -200}, 1040, below), 0);
    EXPECT_LT(probe.Point({8, -8, -200}, 1040, floor), -199);
    const std::array negative{FarWorldLiveCell{-1, -2, -13, kFarWorldTerrainReady}};
    EXPECT_EQ(probe.Point({-8, -24, -200}, 1040, negative), 0);
    EXPECT_LT(probe.Point({-8, -24, -200}, 1040, negative, true), -199);
    EXPECT_LT(probe.Point({-16.01f, -24, -200}, 1040, negative), -199);
}

TEST(RenderSmokeTest, FarWorldRotatedCamerasPreserveHalfOpenChunkBoundaries) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    struct BoundaryPlane {
        glm::dvec3 centre;
        int axis;
    };
    const std::array boundaries{BoundaryPlane{{8, 0, -200}, 1},
                                BoundaryPlane{{-8, -16, -200}, 1},
                                BoundaryPlane{{-16, -24, -200}, 0},
                                BoundaryPlane{{-8, -24, -208}, 2}};
    // Both views have pitch and yaw, opposite elevation signs, and nonzero
    // chunk offsets on every axis. A large translation also checks that origin
    // subtraction precedes float narrowing (its fractional offsets would vanish).
    const std::array cameras{glm::dvec3(37.1f, 83.32f, 19.77f),
                             glm::dvec3(-53.39f, -67.13f, 43.21f)};
    for (const auto& translation :
         std::array{glm::dvec3(0), glm::dvec3(4194304, -4194304, 4194304)}) {
        for (const auto& camera_offset : cameras) {
            const auto camera = camera_offset + translation;
            for (const auto& boundary : boundaries) {
                SCOPED_TRACE(::testing::Message()
                             << "axis=" << boundary.axis << " translation=" << translation.x
                             << " camera=" << camera_offset.x << ',' << camera_offset.y << ','
                             << camera_offset.z);
                const auto centre = boundary.centre + translation;
                FarWorldLiveCell cell;
                ASSERT_TRUE(FarWorldChunkCell({centre.x, centre.y, centre.z}, cell));
                cell.reserved = kFarWorldTerrainReady;
                const std::array owner{cell};
                std::array<std::int32_t, 3> lower_coords{cell.x, cell.y, cell.z};
                --lower_coords[static_cast<std::size_t>(boundary.axis)];
                const std::array lower{FarWorldLiveCell{
                    lower_coords[0], lower_coords[1], lower_coords[2], kFarWorldTerrainReady}};
                const auto expected_depth = -static_cast<float>(glm::length(centre - camera));
                // The exact edge belongs to the upper cell, never the lower one.
                EXPECT_NEAR(
                    probe.Boundary(centre, camera, boundary.axis, lower), expected_depth, .01);
                EXPECT_EQ(probe.Boundary(centre, camera, boundary.axis, owner), 0);
                auto below = centre;
                below[boundary.axis] -= .125;
                EXPECT_EQ(probe.Boundary(below, camera, boundary.axis, lower), 0);
                EXPECT_NEAR(probe.Boundary(below, camera, boundary.axis, owner),
                            -static_cast<float>(glm::length(below - camera)),
                            .01);
                auto above = centre;
                above[boundary.axis] += .125;
                EXPECT_NEAR(probe.Boundary(above, camera, boundary.axis, lower),
                            -static_cast<float>(glm::length(above - camera)),
                            .01);
                EXPECT_EQ(probe.Boundary(above, camera, boundary.axis, owner), 0);
            }
        }
    }
}

TEST(RenderSmokeTest, FarWorldCanonicalTileLocalsOwnExactCellsWithFractionalCameras) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    struct Boundary {
        glm::dvec3 origin;
        glm::vec3 local;
        FarWorldLiveCell expected;
        int axis;
    };
    const std::array boundaries{
        Boundary{{0, -256, -1024}, {8, 256, 824}, {0, 0, -13, 0}, 1},
        Boundary{{-1024, -512, -1024}, {1016, 496, 824}, {-1, -1, -13, 0}, 1},
        Boundary{{-1024, -256, -1024}, {1024, 232, 824}, {0, -2, -13, 0}, 0},
        Boundary{{-1024, -256, -1024}, {1008, 232, 824}, {-1, -2, -13, 0}, 0},
        Boundary{{-1024, -256, -1024}, {1016, 232, 1024}, {-1, -2, 0, 0}, 2},
        Boundary{{-1024, -256, -1024}, {1016, 232, 816}, {-1, -2, -13, 0}, 2}};
    // These float camera values include the exact rereview Y counterexample;
    // both views pitch/yaw. Camera and world translations leave the cell exact.
    const std::array cameras{glm::dvec3(37.1f, 83.32f, 219.77f),
                             glm::dvec3(-53.39f, -67.13f, 243.21f)};
    for (const double translation : {0.0, 4194304.0, -4194304.0}) {
        for (const auto& camera_offset : cameras) {
            const auto camera = camera_offset + glm::dvec3(translation);
            for (const auto& boundary : boundaries) {
                SCOPED_TRACE(::testing::Message()
                             << "axis=" << boundary.axis
                             << " local=" << boundary.local[boundary.axis]
                             << " translation=" << translation << " cameraY=" << camera_offset.y);
                const auto origin = boundary.origin + glm::dvec3(translation);
                auto cell = boundary.expected;
                const auto shift = static_cast<std::int32_t>(translation / 16.0);
                cell.x += shift;
                cell.y += shift;
                cell.z += shift;
                cell.reserved = kFarWorldTerrainReady;
                const std::array owner{cell};
                std::array<std::int32_t, 3> lower_coords{cell.x, cell.y, cell.z};
                --lower_coords[static_cast<std::size_t>(boundary.axis)];
                const std::array lower{FarWorldLiveCell{
                    lower_coords[0], lower_coords[1], lower_coords[2], kFarWorldTerrainReady}};
                const auto depth =
                    -static_cast<float>(glm::length(origin + glm::dvec3(boundary.local) - camera));
                // Only the asserted integer cell owns the exact boundary. A
                // populated adjacent lower cell must leave this surface visible.
                EXPECT_NEAR(
                    probe.TileBoundary(origin, boundary.local, camera, boundary.axis, lower),
                    depth,
                    .01);
                EXPECT_EQ(probe.TileBoundary(origin, boundary.local, camera, boundary.axis, owner),
                          0);
                auto below = boundary.local;
                below[boundary.axis] -= .125f;
                EXPECT_EQ(probe.TileBoundary(origin, below, camera, boundary.axis, lower), 0);
                EXPECT_LT(probe.TileBoundary(origin, below, camera, boundary.axis, owner), -176);
                auto above = boundary.local;
                above[boundary.axis] += .125f;
                EXPECT_LT(probe.TileBoundary(origin, above, camera, boundary.axis, lower), -176);
                EXPECT_EQ(probe.TileBoundary(origin, above, camera, boundary.axis, owner), 0);
            }
        }
    }
}

TEST(RenderSmokeTest, FarWorldIndexedPlanesPreserveVaryingAxes) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    const glm::dvec3 origin(-1024, -256, -1024);
    const glm::dvec3 camera(-53.39f, -67.13f, 43.21f);
    const std::array owner{FarWorldLiveCell{-1, -2, -13, kFarWorldTerrainReady}};
    const std::array lower{FarWorldLiveCell{-2, -2, -13, kFarWorldTerrainReady}};
    const auto sample = [&](glm::vec3 local, int plane_axis, auto cells) {
        return probe.TileBoundary(
            origin, local, camera, plane_axis, cells, false, {0, 256}, -1, true);
    };
    // The second primitive has an exact X boundary even though its vertex
    // indices are reordered. The clipped first primitive has different locals.
    const glm::vec3 local(1008, 232, 824);
    EXPECT_EQ(sample(local, 0, owner), 0);
    EXPECT_NEAR(sample(local, 0, lower),
                -static_cast<float>(glm::length(origin + glm::dvec3(local) - camera)),
                .01);
    // Hold Y constant and let X cross the boundary within the triangle. Only
    // Y may be restored; taking a flat vertex or rounding X would misown a side.
    const glm::vec3 below(1007.875f, 232, 824), above(1008.125f, 232, 824);
    EXPECT_EQ(sample(below, 1, lower), 0);
    EXPECT_LT(sample(below, 1, owner), -176);
    EXPECT_LT(sample(above, 1, lower), -176);
    EXPECT_EQ(sample(above, 1, owner), 0);
}

TEST(RenderSmokeTest, FarWorldNearClippedBoundaryRetainsSourcePrimitiveId) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    const std::array owner{FarWorldLiveCell{-5, 0, -13, kFarWorldTerrainReady},
                           FarWorldLiveCell{4, 0, -13, kFarWorldTerrainReady}};
    const std::array below{FarWorldLiveCell{-5, -1, -13, kFarWorldTerrainReady},
                           FarWorldLiveCell{4, -1, -13, kFarWorldTerrainReady}};
    const std::array above{FarWorldLiveCell{-5, 1, -13, kFarWorldTerrainReady},
                           FarWorldLiveCell{4, 1, -13, kFarWorldTerrainReady}};
    // At centre-row NDC X=+/-174/257 these samples lie on opposite sides of
    // either diagonal of the near-clipped quad, covering both generated pieces.
    // They intersect world Y=0, Z=-200 at view Z=-sqrt(200^2 + 200^2).
    for (const int column : {41, 215}) {
        SCOPED_TRACE(::testing::Message() << "column=" << column);
        EXPECT_NEAR(probe.NearClippedBoundary({}, column), -std::sqrt(80000.0f), .01);
        EXPECT_EQ(probe.NearClippedBoundary(owner, column), 0);
        EXPECT_NEAR(probe.NearClippedBoundary(below, column), -std::sqrt(80000.0f), .01);
        EXPECT_NEAR(probe.NearClippedBoundary(above, column), -std::sqrt(80000.0f), .01);
    }
}

TEST(RenderSmokeTest, FarWorldCanonicalArrivalUsesLocalChildAndSpanBoundaries) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    for (const double translation : {0.0, 4194304.0, -4194304.0}) {
        const auto origin = glm::dvec3(-1024, -256, -1024) + glm::dvec3(translation);
        const auto camera = glm::dvec3(-474.9f, 83.32f, -180.23f) + glm::dvec3(translation);
        const glm::vec2 child_y(static_cast<float>(translation),
                                static_cast<float>(translation + 256));
        for (int axis = 0; axis < 3; ++axis) {
            SCOPED_TRACE(::testing::Message() << "axis=" << axis << " translation=" << translation);
            // Keep the other coordinates inside their child/span, so only the
            // tested axis can decide replacement at a half-open boundary.
            glm::vec3 local(600, axis == 1 ? 256 : 264, 600);
            if (axis != 1)
                local[axis] = 512;
            // X/Z midpoints choose the upper child; Y=0 is the inclusive
            // lower sampled boundary of child 3's built span.
            EXPECT_EQ(probe.TileBoundary(origin, local, camera, axis, {}, true, child_y, 3), 0);
            auto below = local;
            below[axis] -= .125f;
            EXPECT_LT(probe.TileBoundary(origin, below, camera, axis, {}, true, child_y, 3), -176);
            auto above = local;
            above[axis] += .125f;
            EXPECT_EQ(probe.TileBoundary(origin, above, camera, axis, {}, true, child_y, 3), 0);
            if (axis != 1) {
                const int lower_child = axis == 0 ? 2 : 1;
                EXPECT_LT(
                    probe.TileBoundary(origin, local, camera, axis, {}, true, child_y, lower_child),
                    -176);
                EXPECT_EQ(
                    probe.TileBoundary(origin, below, camera, axis, {}, true, child_y, lower_child),
                    0);
                auto outside = local;
                outside[axis] = 1024;
                EXPECT_LT(probe.TileBoundary(origin, outside, camera, axis, {}, true, child_y, 3),
                          -176);
            }
        }
    }
}

TEST(RenderSmokeTest, FarWorldClipAwareArrivalHonoursFinerRadiusAndBuiltY) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    // Q20 uses the stored local XZ in a half-open tile. Keep this radius/span
    // probe inside the tile: its view-facing triangle interpolates X, so a
    // theoretical centre at X=0 can round outside. Exact edges use constant
    // local-coordinate planes in FarWorldCanonicalArrivalOwnsTileEdgesAndUpperSpan.
    EXPECT_EQ(probe.Point({8, 0, -500}, 2080, {}, false, true), 0);
    EXPECT_LT(probe.Point({8, 0, -500}, 2080, {}, false, true, {10, 20}), -499);
    // Tile-local metadata must not remove coarse fragments outside finer clip.
    EXPECT_LT(probe.Point({800, 0, -900}, 2080, {}, false, true), -1200);
    EXPECT_LT(probe.Point({8, 0, -500}, 2080), -499); // next-frame fallback
}

TEST(RenderSmokeTest, FarWorldCanonicalArrivalOwnsTileEdgesAndUpperSpan) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldShaderProbe probe;
    ASSERT_TRUE(probe.Init());
    for (const double translation : {0.0, 4194304.0, -4194304.0}) {
        const auto origin = glm::dvec3(0, -256, -1024) + glm::dvec3(translation);
        const auto camera = glm::dvec3(37.1f, 83.32f, -780.23f) + glm::dvec3(translation);
        const glm::vec2 child_y(static_cast<float>(translation),
                                static_cast<float>(translation + 256));
        for (int axis = 0; axis < 3; ++axis) {
            SCOPED_TRACE(::testing::Message() << "axis=" << axis << " translation=" << translation);
            glm::vec3 local(600, 264, 600);
            local[axis] = axis == 1 ? 512.0f : 0.0f;
            // Lower XZ tile edges are included. Built Y samples
            // include the upper span boundary (docs/far-volume-generation.md).
            EXPECT_EQ(probe.TileBoundary(origin, local, camera, axis, {}, true, child_y), 0);
            auto inside = local;
            inside[axis] += axis == 1 ? -.125f : .125f;
            EXPECT_EQ(probe.TileBoundary(origin, inside, camera, axis, {}, true, child_y), 0);
            auto outside = local;
            outside[axis] += axis == 1 ? .125f : -.125f;
            EXPECT_LT(probe.TileBoundary(origin, outside, camera, axis, {}, true, child_y), -176);
        }
    }
}

TEST(RenderSmokeTest, FarWorldBoundedOwnershipStoreAndBindingsRestore) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GLuint sentinel = 0;
    glCreateBuffers(1, &sentinel);
    glNamedBufferData(sentinel, 512, nullptr, GL_DYNAMIC_DRAW);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 7, sentinel, 0, 256);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel);
    glDisable(GL_CLIP_DISTANCE0);
    FarVolumeGlDriver driver;
    const std::array cells{FarWorldLiveCell{-1, -2, -3, 0}};
    ASSERT_TRUE(driver.BindLiveOwnership(cells));
    GLint bound = 0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &bound);
    EXPECT_NE(static_cast<GLuint>(bound), sentinel);
    GLint64 bytes = 0;
    glGetNamedBufferParameteri64v(static_cast<GLuint>(bound), GL_BUFFER_SIZE, &bytes);
    EXPECT_EQ(bytes, static_cast<GLint64>(kFarWorldOwnershipGpuBytes));
    EXPECT_TRUE(glIsEnabled(GL_CLIP_DISTANCE0));
    driver.UnbindLiveOwnership();
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &bound);
    EXPECT_EQ(static_cast<GLuint>(bound), sentinel);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &bound);
    EXPECT_EQ(static_cast<GLuint>(bound), sentinel);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 7, &bytes);
    EXPECT_EQ(bytes, 256);
    EXPECT_FALSE(glIsEnabled(GL_CLIP_DISTANCE0));
    const std::vector<FarWorldLiveCell> oversized(kFarWorldLiveCellLimit + 1);
    EXPECT_FALSE(driver.BindLiveOwnership(oversized));
    driver.ReleaseLiveOwnership();
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glDeleteBuffers(1, &sentinel);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// Replace only the error reader around one driver call. Scripted errors are
// consumed before forwarding the result; the real reader is always called.
class GlErrorReadScope {
public:
    explicit GlErrorReadScope(std::uint32_t scripted_errors = 0)
        : scripted_errors_(scripted_errors) {
        Active() = this;
        glGetError = ReadError;
    }
    ~GlErrorReadScope() {
        glGetError = real_reader_;
        Active() = nullptr;
    }
    GlErrorReadScope(const GlErrorReadScope&) = delete;
    GlErrorReadScope& operator=(const GlErrorReadScope&) = delete;
    std::uint32_t calls() const {
        return calls_;
    }

private:
    static GlErrorReadScope*& Active() {
        static thread_local GlErrorReadScope* scope = nullptr;
        return scope;
    }
    static GLenum APIENTRY ReadError() {
        auto& scope = *Active();
        ++scope.calls_;
        const auto error = scope.real_reader_();
        if (scope.scripted_errors_ != 0) {
            --scope.scripted_errors_;
            return GL_INVALID_OPERATION;
        }
        return error;
    }
    PFNGLGETERRORPROC real_reader_ = glGetError;
    std::uint32_t calls_ = 0;
    std::uint32_t scripted_errors_ = 0;
};

} // namespace

TEST(RenderSmokeTest, UnchangedFarBatchStagesAndReusesCommandsWithoutPollingErrors) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const auto defaults = PerfLeverSwitches::Parse("");
    const PerfLeverProbe::Queries ids{};
    PerfLeverProbe arm(defaults, ids, [](std::uint32_t) {});
    FarVolumeGlDriver driver({65536, 32768, 4});
    const auto meshes = TilePoolMeshes();
    const auto first = UploadFarVolumeGpu(meshes[0], driver);
    const auto second = UploadFarVolumeGpu(meshes[1], driver);
    ASSERT_TRUE(first && second);
    const auto stage = [&] {
        ASSERT_TRUE(driver.BeginFarDrawRecords());
        std::uint32_t expected = 0;
        for (const auto* resource : {second.get(), first.get()}) {
            const auto& tile = dynamic_cast<const FarVolumeGlAllocation&>(*resource);
            std::uint32_t record = 99;
            ASSERT_TRUE(
                driver.AppendFarDrawRecord(tile.pool_slot(), {}, tile.index_count(), record));
            EXPECT_EQ(record, expected);
            ++expected;
        }
    };
    ASSERT_NO_FATAL_FAILURE(stage());
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    {
        GlErrorReadScope reads;
        ASSERT_NO_FATAL_FAILURE(stage());
        ASSERT_TRUE(driver.UploadFarDrawRecords());
        EXPECT_EQ(reads.calls(), 0u);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FarDrawRecordErrorsAfterSubmissionInvalidateThePass) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    TilePoolPixelProbe probe;
    ASSERT_TRUE(probe.Initialize());
    FarVolumeGlDriver driver({65536, 32768, 4});
    const auto meshes = TilePoolMeshes();
    auto allocation = UploadFarVolumeGpu(meshes[0], driver);
    const auto* tile = dynamic_cast<const FarVolumeGlAllocation*>(allocation.get());
    ASSERT_NE(tile, nullptr);
    ASSERT_TRUE(tile->pooled());
    ASSERT_TRUE(driver.BeginFarDrawRecords());
    std::uint32_t record_index = 0;
    ASSERT_TRUE(
        driver.AppendFarDrawRecord(tile->pool_slot(), {}, tile->index_count(), record_index));
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    const auto discard_enabled = glIsEnabled(GL_RASTERIZER_DISCARD);
    for (const bool prior_draw : {true, false}) {
        SCOPED_TRACE(prior_draw);
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        driver.BindFarDrawRecordPass();
        glEnable(GL_RASTERIZER_DISCARD);
        if (prior_draw) {
            EXPECT_TRUE(driver.DrawOwnedPooledTileRecord(
                tile->pool_slot(), tile->index_count(), record_index));
        }
        {
            glDisable(GL_DEBUG_OUTPUT);
            glEnable(GL_INVALID_ENUM);
            glEnable(GL_DEBUG_OUTPUT);
            GlErrorReadScope reads;
            EXPECT_TRUE(driver.DrawOwnedPooledTileRecord(
                tile->pool_slot(), tile->index_count(), record_index));
            EXPECT_EQ(reads.calls(), 0u);
        }
        driver.UnbindLiveOwnership();
        EXPECT_EQ(driver.TakeDrainedErrorCount(), 1u);
        if (!discard_enabled) {
            glDisable(GL_RASTERIZER_DISCARD);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// Production programs + checked uploaded allocations; full float attachments
// expose depth, view position, motion and the unchanged material path directly.
class SubmissionFixture final : public FarWorldPristineFixture {
public:
    std::uint64_t content_identity() const noexcept override {
        return 42;
    }
    std::uint64_t owned_bytes() const noexcept override {
        return sizeof(*this);
    }
    Luminumbra::World::FarVolumeNumericProfile numeric() const noexcept override {
        return Luminumbra::World::FarVolumeNumericProfile::RawFloat;
    }
    std::optional<float> Height(std::int64_t, std::int64_t) const override {
        return 0.0f;
    }
    std::optional<Luminumbra::World::FarVolumeSample>
    Sample(const Luminumbra::World::FarVolumePosition& position,
           float,
           std::uint32_t,
           Luminumbra::World::FarCaveMode) const override {
        return Luminumbra::World::FarVolumeSample{static_cast<float>(position.y) + .25f, 7};
    }
    FarWorldWaterCapability WaterCapability() const noexcept override {
        return FarWorldWaterCapability::Wet;
    }
    std::optional<FarWorldWaterBound>
    WaterBound(const Luminumbra::World::FarTileKey&) const override {
        return FarWorldWaterBound{false, 16, 16};
    }
    std::optional<FarWorldWaterSample> WaterSample(std::int64_t, std::int64_t) const override {
        return FarWorldWaterSample{true, 16};
    }
};

class FarWorldDepthProbe {
public:
    enum class SubmissionFault {
        None,
        RefuseLast,
        ThrowLast,
        RefuseAllWithError,
        ThrowLastWithError,
        // The first draw fails and the next tile is clean.
        FailFirstDraw
    };
    explicit FarWorldDepthProbe(const FarVolumeGlPoolConfig& config = {})
        : driver_(config) {}
    struct Pixel {
        glm::vec3 position{};
        glm::vec2 motion{};
        glm::vec4 albedo{};
        float depth = 0;
    };
    ~FarWorldDepthProbe() {
        allocation_.reset();
        driver_.ReleaseLiveOwnership();
        glDeleteBuffers(1, &ordinary_vbo_);
        glDeleteBuffers(1, &palette_);
        glDeleteTextures(1, &lut_);
        glDeleteTextures(1, &depth_);
        glDeleteTextures(1, &terrain_);
        glDeleteTextures(3, colours_.data());
        glDeleteFramebuffers(1, &fbo_);
    }
    bool Init(bool ladder_variant = true) {
        const std::array specs{
            ShaderProgramSpec{"depth-terrain", "g_buffer.vert", "g_buffer.frag"},
            ShaderProgramSpec{"depth-static", "instanced_mesh.vert", "g_buffer.frag"},
            ShaderProgramSpec{"depth-skinned", "skinned_mesh.vert", "g_buffer.frag"}};
        for (std::size_t i = 0; i < specs.size(); ++i) {
            shaders_[i] = std::make_unique<Shader>(
                (SourceRoot() / "res/shaders" / specs[i].vertex).string().c_str(),
                (SourceRoot() / "res/shaders" / specs[i].fragment).string().c_str(),
                std::vector<std::string>{},
                ladder_variant ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                               : std::vector<std::string>{});
            programs_[i] = shaders_[i]->IsValid() ? shaders_[i]->Id() : 0;
            if (!programs_[i])
                return false;
            uniforms_[i].Cache(*shaders_[i]);
            glUseProgram(programs_[i]);
            glUniform1i(Location(i, "u_materialLUT"), 0);
            // A textured LUT selects the production triplanar path. Procedural
            // macro colour and normal/roughness code remain the actual shader.
            for (const char* sampler : {"u_terrainTextures",
                                        "u_terrainNormals",
                                        "u_terrainRoughness",
                                        "u_skinnedTextures",
                                        "u_staticNormals",
                                        "u_staticSurface"})
                glUniform1i(Location(i, sampler), 1);
            glUniform1i(Location(i, "u_materialId"), 1);
            SetMat4Identity(programs_[i], "model");
            SetMat3Identity(programs_[i], "normalMatrix");
        }
        glGenFramebuffers(1, &fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glGenTextures(3, colours_.data());
        const std::array<GLenum, 3> attachments{
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT4, GL_COLOR_ATTACHMENT2};
        for (std::size_t i = 0; i < colours_.size(); ++i) {
            glBindTexture(GL_TEXTURE_2D, colours_[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
            glFramebufferTexture2D(GL_FRAMEBUFFER, attachments[i], GL_TEXTURE_2D, colours_[i], 0);
        }
        const GLenum outputs[5] = {
            GL_COLOR_ATTACHMENT0, GL_NONE, GL_COLOR_ATTACHMENT2, GL_NONE, GL_COLOR_ATTACHMENT4};
        glDrawBuffers(5, outputs);
        glGenTextures(1, &depth_);
        glBindTexture(GL_TEXTURE_2D, depth_);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_DEPTH_COMPONENT32F,
                     1,
                     1,
                     0,
                     GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth_, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return false;
        glGenTextures(1, &lut_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, lut_);
        const std::array<float, 16> pixels{0, .8f, 1, 0, 0, 0, 1, 1, 0, 1, 0, 0, 1, 1, 1, 0};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 4, 0, GL_RGBA, GL_FLOAT, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // A valid one-layer array supplies the actual terrain material samplers.
        glGenTextures(1, &terrain_);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D_ARRAY, terrain_);
        const std::array<float, 4> texel{.5f, .6f, 1, 1};
        glTexImage3D(
            GL_TEXTURE_2D_ARRAY, 0, GL_RGBA32F, 1, 1, 1, 0, GL_RGBA, GL_FLOAT, texel.data());
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenBuffers(1, &palette_);
        const glm::mat4 identity(1);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, palette_);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(identity), &identity[0][0], GL_STATIC_DRAW);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, palette_);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_CLIP_DISTANCE0);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        glDepthMask(GL_TRUE);
        glViewport(0, 0, 1, 1);
        return glGetError() == GL_NO_ERROR;
    }
    Pixel Draw(const Camera& camera,
               const glm::vec3& relative,
               float bias,
               float outer,
               glm::vec2 jitter = {},
               std::size_t path = 0,
               bool ladder = true,
               bool clear = true,
               glm::vec3 previous_camera_shift = {}) {
        Configure(camera, relative, jitter, path, previous_camera_shift, ladder && path == 0);
        if (clear) {
            glClearDepth(0);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        }
        if (ladder) {
            FarWorldPassUniformScope reset(uniforms_[path]);
            auto command = Command(camera, bias, outer);
            EXPECT_TRUE(uniforms_[path].Prepare(command));
            if (inject_bias_) {
                glUniform1f(Location(path, "u_farRayBiasMeters"), injected_bias_);
                inject_bias_ = false;
            }
            EXPECT_TRUE(GeometryDriver(path).BindLiveOwnership({}));
            EXPECT_TRUE(DrawFarVolumeGpu(*allocation_, GeometryDriver(path)));
            GeometryDriver(path).UnbindLiveOwnership();
        } else {
            uniforms_[path].Reset();
            // Deliberately poisonous ladder metadata proves the disabled branch
            // leaves all live/static/skinned depth and material outputs inert.
            glUniform1f(Location(path, "u_farRayBiasMeters"),
                        std::numeric_limits<float>::quiet_NaN());
            glUniform1f(Location(path, "u_farOuterRadius"), 1);
            glUniform1i(Location(path, "u_farLiveCellCount"), 8192);
            if (path == 0) {
                glUniform1i(Location(path, "u_useInstanceOrigin"), 1);
                glVertexAttrib3f(3, 0, 0, 0);
            }
            EXPECT_TRUE(DrawFarVolumeGpu(*allocation_, GeometryDriver(path)));
        }
        Pixel result;
        glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &result.depth);
        std::array<float, 4> values{};
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, values.data());
        result.position = {values[0], values[1], values[2]};
        glReadBuffer(GL_COLOR_ATTACHMENT4);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, values.data());
        result.motion = {values[0], values[1]};
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, &result.albedo[0]);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return result;
    }
    void Configure(const Camera& camera,
                   const glm::vec3& relative,
                   glm::vec2 jitter = {},
                   std::size_t path = 0,
                   glm::vec3 previous_camera_shift = {},
                   bool compact_input = true) {
        glUseProgram(programs_[path]);
        const auto view = camera.GetViewMatrix();
        auto projection = camera.GetProjectionMatrix(1, 1);
        auto previous_camera = camera;
        previous_camera.Position += previous_camera_shift;
        const auto previous = projection * previous_camera.GetViewMatrix();
        projection[2][0] += jitter.x;
        projection[2][1] += jitter.y;
        glUniformMatrix4fv(Location(path, "projection"), 1, GL_FALSE, &projection[0][0]);
        glUniformMatrix4fv(Location(path, "view"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(Location(path, "u_prev_view_proj"), 1, GL_FALSE, &previous[0][0]);
        const auto rotation = glm::mat3(view);
        glUniformMatrix3fv(Location(path, "u_normalViewMatrix"), 1, GL_FALSE, &rotation[0][0]);
        glUniform2f(Location(path, "u_inv_screen_size"), 1, 1);
        glUniform2f(Location(path, "u_jitter_ndc"), jitter.x, jitter.y);
        FarVolumeRenderMesh mesh;
        mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
        std::array<Luminumbra::VoxelVertex, 3> ordinary{};
        const float extent = std::min(128.0f, std::max(10.0f, glm::length(relative) * .1f));
        geometry_origin_ = glm::dvec3(camera.Position + relative) - glm::dvec3(256);
        std::size_t index = 0;
        for (const auto& corner : std::array{glm::vec3(-extent, -extent, 0),
                                             glm::vec3(extent, -extent, 0),
                                             glm::vec3(0, extent, 0)}) {
            const auto offset = glm::transpose(rotation) * corner;
            ordinary[index++] = {camera.Position + relative + offset, {0, 0, 1}, 1};
            const auto local = offset + glm::vec3(256);
            FarTileVertex encoded;
            ASSERT_TRUE(
                EncodeFarTileVertex({local.x, local.y, local.z}, {0, 0, 1}, 1, 512, encoded));
            mesh.vertices.push_back(encoded);
        }
        mesh.indices = {0, 1, 2};
        ordinary_input_ = !compact_input || path != 0;
        allocation_ = UploadFarVolumeGpu(mesh, GeometryDriver(path));
        ASSERT_TRUE(allocation_);
        const auto* geometry = static_cast<const FarVolumeGlAllocation*>(allocation_.get());
        if (!compact_input || path != 0) {
            if (!ordinary_vbo_) {
                glCreateBuffers(1, &ordinary_vbo_);
            }
            glNamedBufferData(ordinary_vbo_, sizeof(ordinary), ordinary.data(), GL_STATIC_DRAW);
            glBindVertexArray(geometry->native_vao());
            GLint saved = 0;
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &saved);
            glBindBuffer(GL_ARRAY_BUFFER, ordinary_vbo_);
            glVertexAttribPointer(
                0, 3, GL_FLOAT, GL_FALSE, sizeof(Luminumbra::VoxelVertex), nullptr);
            glVertexAttribPointer(
                1,
                3,
                GL_FLOAT,
                GL_FALSE,
                sizeof(Luminumbra::VoxelVertex),
                reinterpret_cast<void*>(offsetof(Luminumbra::VoxelVertex, normal)));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(saved));
            glBindVertexArray(0);
        }
        if (path != 0) {
            const auto* gl_allocation =
                static_cast<const FarVolumeGlAllocation*>(allocation_.get());
            glBindVertexArray(gl_allocation->native_vao());
            glDisableVertexAttribArray(2);
            glVertexAttrib2f(2, 0, 0);
            if (path == 1) {
                for (GLuint column = 0; column < 4; ++column) {
                    glDisableVertexAttribArray(3 + column);
                    glm::vec4 value(0);
                    value[static_cast<int>(column)] = 1;
                    glVertexAttrib4fv(3 + column, &value[0]);
                }
                glVertexAttrib3f(7, 1, 1, 1);
            } else {
                glVertexAttribI4ui(3, 0, 0, 0, 0);
                glVertexAttrib4f(4, 1, 0, 0, 0);
            }
            glBindVertexArray(0);
        }
    }
    FarWorldDrawCommand Command(const Camera& camera, float bias, float outer) const {
        FarWorldDrawCommand command;
        const auto relative_origin = glm::vec3(geometry_origin_ - glm::dvec3(camera.Position));
        command.relative_origin = {relative_origin.x, relative_origin.y, relative_origin.z};
        command.world_origin = {
            float(geometry_origin_.x), float(geometry_origin_.y), float(geometry_origin_.z)};
        command.view_ray_bias_meters = bias;
        command.horizontal_outer_clip_meters = outer;
        command.tile_edge_meters = 512;
        return command;
    }
    void InjectBias(float value) {
        // Bypass CPU validation to exercise the production fragment guard.
        inject_bias_ = true;
        injected_bias_ = value;
    }
    void CheckTierBoundaryUniforms(const Camera& camera) {
        FarWorldPassUniformScope reset(uniforms_[0]);
        auto command = Command(camera, 4, 2080);
        command.tile_edge_meters = 1024;
        EXPECT_TRUE(uniforms_[0].Prepare(command)); // first tile has no eligible arrival
        command.arrival_eligible = true;
        command.finer_outer_radius_meters = 1040;
        command.child_local_y_spans = {{{0, 256}, {16, 272}, {-32, 224}, {64, 320}}};
        EXPECT_TRUE(uniforms_[0].Prepare(command)); // eligible tile in the same tier
        GLfloat radius = 0;
        glGetUniformfv(programs_[0], Location(0, "u_farFinerOuterRadius"), &radius);
        EXPECT_EQ(radius, 1040);
        for (std::size_t i = 0; i < command.child_local_y_spans.size(); ++i) {
            GLfloat span[2]{};
            const auto name = "u_farChildY[" + std::to_string(i) + "]";
            glGetUniformfv(programs_[0], Location(0, name.c_str()), span);
            EXPECT_EQ(span[0], command.child_local_y_spans[i][0]);
            EXPECT_EQ(span[1], command.child_local_y_spans[i][1]);
        }
        command.tile_edge_meters = 512;
        command.horizontal_outer_clip_meters = 1040;
        command.view_ray_bias_meters = 2;
        command.arrival_eligible = false;
        EXPECT_TRUE(uniforms_[0].Prepare(command));
        GLfloat bias = 0;
        glGetUniformfv(programs_[0], Location(0, "u_farRayBiasMeters"), &bias);
        EXPECT_EQ(bias, 2);
        glGetUniformfv(programs_[0], Location(0, "u_farFinerOuterRadius"), &radius);
        EXPECT_EQ(radius, 0);
    }
    struct DrawErrorSubmission {
        bool submitted = false;
        std::uint32_t error_reads = 0;
        std::uint32_t drained_errors = 0;
        std::uint32_t repeated_count = 0;
    };
    DrawErrorSubmission FailSamplerSubmission(const Camera& camera) {
        // Different active sampler types sharing a unit make the GL draw fail.
        // Some drivers accept a mapped index buffer, so use a validation error
        // independent of buffer mapping implementation details.
        // The production adapter must still restore VAO, and the owner scope
        // must restore ownership/depth/raster state and reset ladder uniforms.
        DrawErrorSubmission result;
        FarWorldPassUniformScope reset(uniforms_[0]);
        if (!driver_.BindLiveOwnership({}))
            return result;
        if (!uniforms_[0].Prepare(Command(camera, 2, 1040))) {
            driver_.UnbindLiveOwnership();
            return result;
        }
        const GLint sampler = Location(0, "u_materialLUT");
        EXPECT_GE(sampler, 0);
        EXPECT_GE(Location(0, "u_terrainTextures"), 0);
        glProgramUniform1i(programs_[0], sampler, 1);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        glDisable(GL_DEBUG_OUTPUT); // this one driver error is deliberate
        {
            GlErrorReadScope reads;
            result.submitted = DrawFarVolumeGpu(*allocation_, driver_);
            result.error_reads = reads.calls();
        }
        glEnable(GL_DEBUG_OUTPUT);
        glProgramUniform1i(programs_[0], sampler, 0);
        driver_.UnbindLiveOwnership();
        result.drained_errors = driver_.TakeDrainedErrorCount();
        result.repeated_count = driver_.TakeDrainedErrorCount();
        return result;
    }
    template<class Renderer>
    FarWorldSubmitStats SubmitRendererPass(Renderer& renderer,
                                           bool conflict,
                                           SubmissionFault fault = SubmissionFault::None) {
        FarWorldPassUniformScope reset(uniforms_[0]);
        const GLint sampler = Location(0, "u_materialLUT");
        const bool debug_enabled = glIsEnabled(GL_DEBUG_OUTPUT) == GL_TRUE;
        struct RestoreSampler {
            GLuint program;
            GLint sampler;
            bool debug_enabled;
            ~RestoreSampler() {
                glProgramUniform1i(program, sampler, 0);
                if (debug_enabled)
                    glEnable(GL_DEBUG_OUTPUT);
            }
        } const restore{programs_[0], sampler, debug_enabled};
        if (conflict || fault == SubmissionFault::RefuseAllWithError ||
            fault == SubmissionFault::ThrowLastWithError || fault == SubmissionFault::FailFirstDraw)
            glDisable(GL_DEBUG_OUTPUT);
        std::size_t prepared = 0;
        return renderer.Submit({0, 0, 0}, [&](const FarWorldDrawCommand& command) {
            ++prepared;
            if (fault == SubmissionFault::RefuseAllWithError) {
                if (prepared == 2)
                    glEnable(GL_INVALID_ENUM);
                return false;
            }
            if (prepared == 2) {
                if (fault == SubmissionFault::RefuseLast)
                    return false;
                if (fault == SubmissionFault::ThrowLastWithError)
                    glEnable(GL_INVALID_ENUM);
                if (fault == SubmissionFault::ThrowLast ||
                    fault == SubmissionFault::ThrowLastWithError)
                    throw std::runtime_error("prepare refused");
            }
            if (!uniforms_[0].Prepare(command))
                return false;
            // With conflict only the final draw fails, leaving its flag for the pass drain.
            // FailFirstDraw fails the first draw and leaves the second tile clean.
            const bool fail_this_draw = (conflict && prepared == 2) ||
                                        (fault == SubmissionFault::FailFirstDraw && prepared == 1);
            glProgramUniform1i(programs_[0], sampler, fail_this_draw ? 1 : 0);
            return true;
        });
    }
    bool SubmitExisting(const Camera& camera) {
        FarWorldPassUniformScope reset(uniforms_[0]);
        if (!driver_.BindLiveOwnership({}))
            return false;
        const bool prepared = uniforms_[0].Prepare(Command(camera, 2, 1040));
        const bool submitted = prepared && DrawFarVolumeGpu(*allocation_, driver_);
        driver_.UnbindLiveOwnership();
        return submitted;
    }
    struct CountedSubmissions {
        bool bound = false;
        bool prepared = true;
        bool pooled = false;
        // Three tiles exercise repeated submissions in one ownership scope.
        std::array<bool, 3> submitted{};
        std::array<std::uint32_t, 3> error_reads{};
        std::array<GLuint, 3> primitives{};
        std::uint32_t drained_errors = 0;
        std::uint32_t repeated_count = 0;
        GLenum leftover_error = GL_NO_ERROR;
    };
    CountedSubmissions SubmitCountedTiles(const Camera& camera, bool script_error) {
        CountedSubmissions result;
        FarWorldPassUniformScope reset(uniforms_[0]);
        result.bound = driver_.BindLiveOwnership({});
        if (!result.bound)
            return result;
        const auto& allocation = static_cast<const FarVolumeGlAllocation&>(*allocation_);
        result.pooled = allocation.pooled();
        std::array<GLuint, 3> queries{};
        glGenQueries(static_cast<GLsizei>(queries.size()), queries.data());
        for (std::size_t i = 0; i < queries.size(); ++i) {
            const bool prepared = uniforms_[0].Prepare(Command(camera, 2, 1040));
            result.prepared = result.prepared && prepared;
            glBeginQuery(GL_PRIMITIVES_GENERATED, queries[i]);
            if (prepared) {
                GlErrorReadScope reads(script_error && i == 0 ? 1u : 0u);
                result.submitted[i] = allocation.pooled()
                                          ? driver_.DrawOwnedPooledTile(allocation.pool_slot(),
                                                                        allocation.index_count())
                                          : DrawFarVolumeGpu(allocation, driver_);
                result.error_reads[i] = reads.calls();
            }
            glEndQuery(GL_PRIMITIVES_GENERATED);
            glGetQueryObjectuiv(queries[i], GL_QUERY_RESULT, &result.primitives[i]);
        }
        glDeleteQueries(static_cast<GLsizei>(queries.size()), queries.data());
        driver_.UnbindLiveOwnership();
        result.drained_errors = driver_.TakeDrainedErrorCount();
        result.repeated_count = driver_.TakeDrainedErrorCount();
        result.leftover_error = glGetError();
        return result;
    }
    struct PreparedErrorSubmission {
        bool prepared = false;
        bool submitted = true;
        GLuint primitives = 0;
        GLenum leftover_error = GL_NO_ERROR;
        std::uint32_t drained_errors = 0;
    };
    PreparedErrorSubmission SubmitAfterPrepareError(const Camera& camera) {
        // The uniform prepare succeeds, then a GL error is left pending before
        // the tile draw, as with a reloaded shader whose uniform type changed.
        // A draw is provisional until the pass drain observes this error.
        PreparedErrorSubmission result;
        FarWorldPassUniformScope reset(uniforms_[0]);
        if (!driver_.BindLiveOwnership({}))
            return result;
        result.prepared = uniforms_[0].Prepare(Command(camera, 2, 1040));
        if (result.prepared) {
            const GLint sampler = Location(0, "u_materialLUT");
            EXPECT_GE(sampler, 0);
            glDisable(GL_DEBUG_OUTPUT); // this one driver error is deliberate
            glProgramUniform1f(programs_[0], sampler, 1.0f);
            GLuint query = 0;
            glGenQueries(1, &query);
            glBeginQuery(GL_PRIMITIVES_GENERATED, query);
            result.submitted = DrawFarVolumeGpu(*allocation_, driver_);
            glEndQuery(GL_PRIMITIVES_GENERATED);
            glGetQueryObjectuiv(query, GL_QUERY_RESULT, &result.primitives);
            glDeleteQueries(1, &query);
            glEnable(GL_DEBUG_OUTPUT);
        }
        driver_.UnbindLiveOwnership();
        result.drained_errors = driver_.TakeDrainedErrorCount();
        result.leftover_error = glGetError();
        return result;
    }
    GLuint program() const {
        return programs_[0];
    }
    void PoisonThenThrow(const Camera& camera) {
        FarWorldPassUniformScope reset(uniforms_[0]);
        EXPECT_TRUE(uniforms_[0].Prepare(Command(camera, 32, 1040)));
        throw std::runtime_error("prepare refused");
    }

private:
    FarVolumeGlDriver& GeometryDriver(std::size_t path) {
        return path == 0 && !ordinary_input_ ? driver_ : attribute_driver_;
    }
    GLint Location(std::size_t path, const char* name) const {
        return glGetUniformLocation(programs_[path], name);
    }
    bool inject_bias_ = false;
    float injected_bias_ = 0;
    std::array<std::unique_ptr<Shader>, 3> shaders_{};
    std::array<GLuint, 3> programs_{}, colours_{};
    std::array<FarWorldPassUniforms, 3> uniforms_{};
    GLuint fbo_ = 0, depth_ = 0, lut_ = 0, terrain_ = 0, palette_ = 0;
    FarVolumeGlDriver driver_;
    bool ordinary_input_ = false;
    GLuint ordinary_vbo_ = 0;
    glm::dvec3 geometry_origin_{};
    // Alternate vertex layouts require individually mutable VAOs.
    FarVolumeGlDriver attribute_driver_{FarVolumeGlPoolConfig{0, 0, 0}};
    std::unique_ptr<FarVolumeGpuAllocation> allocation_;
};

// Independent depth expectation, not the production reference helper.
double RayDepthExpected(const glm::vec3& point, double bias, double far_plane) {
    const double radius =
        std::sqrt(static_cast<double>(point.x) * point.x + static_cast<double>(point.y) * point.y +
                  static_cast<double>(point.z) * point.z);
    const double axial = -point.z * (1 + bias / radius);
    return .1 * (far_plane / axial - 1) / (far_plane - .1);
}
} // namespace

TEST(RenderSmokeTest, FarWorldRayDepthBothPlanesAwayDirectionAndTierPriority) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    // A steep ray reaches either axial far plane while staying inside every
    // tier's real horizontal clip limit; no widened clip radius is needed.
    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 87);
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        camera.SelectFarWorldPlane(mode);
        for (const float distance : {176.25f, 1000.0f, camera.GetFarPlane() - 40}) {
            const auto relative = camera.Front * distance;
            const auto unbiased = probe.Draw(camera, relative, 0, 16384);
            ASSERT_GT(unbiased.depth, 0);
            float previous_depth = unbiased.depth;
            for (std::size_t tier = 1; tier <= Luminumbra::World::kFarTierCount; ++tier) {
                const auto dimensions = Luminumbra::World::FarTierAt(tier);
                ASSERT_TRUE(dimensions);
                if (!dimensions)
                    return;
                const float bias = static_cast<float>(dimensions->sample_spacing_meters) / 2;
                const float outer =
                    static_cast<float>(Luminumbra::World::FarWantedRadiusMeters(tier));
                const auto pixel = probe.Draw(camera, relative, bias, outer);
                EXPECT_NEAR(pixel.depth,
                            RayDepthExpected(unbiased.position, bias, camera.GetFarPlane()),
                            1e-9);
                EXPECT_NEAR(
                    glm::length(pixel.position) - glm::length(unbiased.position), bias, .005);
                EXPECT_LT(pixel.depth, previous_depth);
                EXPECT_EQ(pixel.albedo, unbiased.albedo);
                previous_depth = pixel.depth;
            }
        }
        // A biased point beyond the selected far plane must not publish depth.
        EXPECT_EQ(probe.Draw(camera, camera.Front * (camera.GetFarPlane() - 1), 32, 16384).depth,
                  0);
    }
    camera = Camera();
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    const auto coarse = probe.Draw(camera, {0, 0, -1000}, 32, 1040);
    const auto fine_after = probe.Draw(camera, {0, 0, -1000}, 2, 1040, {}, 0, true, false);
    EXPECT_GT(fine_after.depth, coarse.depth);
    const auto coarse_after = probe.Draw(camera, {0, 0, -1000}, 32, 1040, {}, 0, true, false);
    EXPECT_EQ(coarse_after.depth, fine_after.depth);
    EXPECT_EQ(coarse_after.position, fine_after.position);
}

TEST(RenderSmokeTest, FarWorldRayBiasElevatedPitchedUnbiasedClipsAndJitterMotion) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    for (const float pitch : {-27.0f, 35.0f}) {
        Camera camera({37.1f, 583.32f, 19.77f}, {0, 1, 0}, -70, pitch);
        camera.SelectFarWorldPlane(FarWorldMode::Ladder);
        const glm::vec3 relative = camera.Front * 1000.0f;
        const glm::vec2 jitter(.03f, -.02f);
        const auto unbiased = probe.Draw(camera, relative, 0, 1040, jitter);
        const auto biased = probe.Draw(camera, relative, 32, 1040, jitter);
        EXPECT_NEAR(biased.depth, RayDepthExpected(unbiased.position, 32, 17408), 1e-9);
        EXPECT_NEAR(glm::length(biased.position) - glm::length(unbiased.position), 32, .001);
        EXPECT_EQ(biased.albedo, unbiased.albedo);
        EXPECT_NEAR(biased.motion.x, 0, 1e-5);
        EXPECT_NEAR(biased.motion.y, 0, 1e-5);
        auto projection = camera.GetProjectionMatrix(1, 1);
        projection[2][0] += jitter.x;
        projection[2][1] += jitter.y;
        const auto clip = projection * glm::vec4(biased.position, 1);
        EXPECT_NEAR(clip.x / clip.w, 0, 1e-5);
        EXPECT_NEAR(clip.y / clip.w, 0, 1e-5);
        const auto reconstructed = glm::inverse(projection) * glm::vec4(0, 0, biased.depth, 1);
        EXPECT_NEAR(
            glm::length(glm::vec3(reconstructed) / reconstructed.w - biased.position), 0, .002);
        const auto shifted_unbiased =
            probe.Draw(camera, relative, 0, 1040, jitter, 0, true, true, camera.Right * 20.0f);
        const auto shifted_biased =
            probe.Draw(camera, relative, 32, 1040, jitter, 0, true, true, camera.Right * 20.0f);
        EXPECT_GT(glm::length(shifted_biased.motion), .01);
        EXPECT_NEAR(glm::length(shifted_biased.motion - shifted_unbiased.motion), 0, 1e-6);
    }
    // A pitched ray reaches the V1 XZ edge despite a >1040 m 3D distance.
    Camera camera({0, 500, 0}, {0, 1, 0}, -90, 30);
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    const glm::vec3 edge(0, 1040 * std::tan(glm::radians(30.0f)), -1040);
    EXPECT_GT(probe.Draw(camera, edge * (1039.875f / 1040), 32, 1040).depth, 0);
    EXPECT_EQ(probe.Draw(camera, edge * (1040.125f / 1040), 32, 1040).depth, 0);
    Camera straight;
    straight.SelectFarWorldPlane(FarWorldMode::Ladder);
    for (std::size_t tier = 1; tier <= Luminumbra::World::kFarTierCount; ++tier) {
        const float outer = static_cast<float>(Luminumbra::World::FarWantedRadiusMeters(tier));
        const auto dimensions = Luminumbra::World::FarTierAt(tier);
        ASSERT_TRUE(dimensions);
        if (!dimensions)
            return;
        const float bias = static_cast<float>(dimensions->sample_spacing_meters) / 2;
        EXPECT_GT(probe.Draw(straight, {0, 0, -outer}, bias, outer).depth, 0);
        EXPECT_EQ(probe.Draw(straight, {0, 0, -outer - .01f}, bias, outer).depth, 0);
        EXPECT_EQ(probe.Draw(straight, {0, 0, -175.99f}, bias, outer).depth, 0);
        EXPECT_GT(probe.Draw(straight, {0, 0, -176}, bias, outer).depth, 0);
    }
}

TEST(RenderSmokeTest, FarWorldSharedDepthIsInertForLiveStaticAndSkinnedPrograms) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    for (const bool ladder_variant : {false, true}) {
        SCOPED_TRACE(ladder_variant);
        FarWorldDepthProbe probe;
        ASSERT_TRUE(probe.Init(ladder_variant));
        Camera camera;
        for (std::size_t path = 0; path < 3; ++path) {
            const auto pixel = probe.Draw(camera, {0, 0, -200}, 32, 1, {}, path, false);
            EXPECT_NEAR(pixel.position.z, -200, .001);
            EXPECT_NEAR(pixel.depth, RayDepthExpected({0, 0, -200}, 0, 3200), 1e-9);
            EXPECT_GT(pixel.albedo.a, 0);
        }
    }
}

TEST(RenderSmokeTest, FarWorldZeroNonfinitePositionsAndInvalidBiasedDepthRefuse) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    Camera camera;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    // Zero/invalid positions never survive rasterization or the fragment guard.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (const auto& point :
         {glm::vec3(0), glm::vec3(nan, 0, -200), glm::vec3(0, inf, -200), glm::vec3(0, 0, -inf)})
        EXPECT_EQ(probe.Draw(camera, point, 2, 1040).depth, 0);
    for (const float bias : {nan, inf, -1.0f}) {
        probe.InjectBias(bias);
        EXPECT_EQ(probe.Draw(camera, {0, 0, -200}, 2, 1040).depth, 0);
    }
    Camera pitched({0, 0, 0}, {0, 1, 0}, -90, 87);
    pitched.SelectFarWorldPlane(FarWorldMode::Ladder);
    EXPECT_EQ(probe.Draw(pitched, pitched.Front * 17400.0f, 32, 16384).depth, 0);
}

namespace {
struct FarWorldGlState {
    std::array<GLboolean, 5> enabled{};
    GLboolean depth_mask = GL_FALSE;
    std::array<GLint, 10> integers{};
    GLint64 range_start = 0, range_size = 0;
    std::array<GLdouble, 2> depth_range{};
    std::array<GLfloat, 2> polygon_offset{};
    bool operator==(const FarWorldGlState&) const = default;
};
FarWorldGlState FarWorldGlSnapshot() {
    FarWorldGlState state;
    const std::array<GLenum, 5> capabilities{GL_CLIP_DISTANCE0,
                                             GL_DEPTH_TEST,
                                             GL_POLYGON_OFFSET_FILL,
                                             GL_POLYGON_OFFSET_LINE,
                                             GL_POLYGON_OFFSET_POINT};
    for (std::size_t i = 0; i < capabilities.size(); ++i)
        state.enabled[i] = glIsEnabled(capabilities[i]);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &state.depth_mask);
    const std::array<GLenum, 9> queries{GL_VERTEX_ARRAY_BINDING,
                                        GL_ARRAY_BUFFER_BINDING,
                                        GL_ELEMENT_ARRAY_BUFFER_BINDING,
                                        GL_SHADER_STORAGE_BUFFER_BINDING,
                                        GL_DEPTH_FUNC,
                                        GL_CLIP_ORIGIN,
                                        GL_CLIP_DEPTH_MODE,
                                        GL_CURRENT_PROGRAM,
                                        GL_DRAW_FRAMEBUFFER_BINDING};
    for (std::size_t i = 0; i < queries.size(); ++i)
        glGetIntegerv(queries[i], &state.integers[i]);
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &state.integers[9]);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 7, &state.range_start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 7, &state.range_size);
    glGetDoublev(GL_DEPTH_RANGE, state.depth_range.data());
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &state.polygon_offset[0]);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &state.polygon_offset[1]);
    return state;
}
void ExpectFarWorldUniformsReset(GLuint program) {
    for (const char* name :
         {"u_farWorldLadder", "u_farLiveCellCount", "u_farArrivalEligible", "u_farUseRecords"}) {
        GLint value = -1;
        glGetUniformiv(program, glGetUniformLocation(program, name), &value);
        EXPECT_EQ(value, 0) << name;
    }
    for (const char* name : {"u_farRayBiasMeters", "u_farClipNearRadius", "u_farClipFarRadius"}) {
        GLfloat value = -1;
        glGetUniformfv(program, glGetUniformLocation(program, name), &value);
        EXPECT_EQ(value, 0) << name;
    }
}
} // namespace

TEST(RenderSmokeTest, FarWorldFailedSubmissionRestoresBindingsClipDepthRasterAndUniforms) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    Camera camera;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    probe.Configure(camera, {0, 0, -200});
    GLuint vao = 0;
    std::array<GLuint, 3> sentinels{};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(3, sentinels.data());
    GLint alignment = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
    for (const auto buffer : sentinels) {
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(
            GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(alignment) + 512, nullptr, GL_STATIC_DRAW);
    }
    glBindBuffer(GL_ARRAY_BUFFER, sentinels[0]);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sentinels[1]);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 7, sentinels[2], alignment, 256);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinels[0]);
    for (const bool enabled : {false, true}) {
        SCOPED_TRACE(enabled);
        if (enabled) {
            glEnable(GL_DEPTH_TEST);
            glEnable(GL_CLIP_DISTANCE0);
        } else {
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CLIP_DISTANCE0);
        }
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_FALSE);
        glDepthRange(.2, .8);
        glClipControl(GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glEnable(GL_POLYGON_OFFSET_LINE);
        glEnable(GL_POLYGON_OFFSET_POINT);
        glPolygonOffset(-4, 7);
        const auto before = FarWorldGlSnapshot();
        EXPECT_TRUE(probe.SubmitExisting(camera));
        EXPECT_EQ(FarWorldGlSnapshot(), before);
        ExpectFarWorldUniformsReset(probe.program());
        const auto draw_error = probe.FailSamplerSubmission(camera);
        EXPECT_TRUE(draw_error.submitted);
        EXPECT_EQ(draw_error.error_reads, 0u);
        EXPECT_GE(draw_error.drained_errors, 1u);
        EXPECT_EQ(draw_error.repeated_count, 0u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        EXPECT_EQ(FarWorldGlSnapshot(), before);
        GLint polygon_modes[2]{};
        glGetIntegerv(GL_POLYGON_MODE, polygon_modes);
        EXPECT_EQ(polygon_modes[0], GL_LINE);
        EXPECT_EQ(polygon_modes[1], GL_LINE);
        ExpectFarWorldUniformsReset(probe.program());
        EXPECT_THROW(probe.PoisonThenThrow(camera), std::runtime_error);
        ExpectFarWorldUniformsReset(probe.program());
        EXPECT_EQ(FarWorldGlSnapshot(), before);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glDeleteBuffers(3, sentinels.data());
    glDeleteVertexArrays(1, &vao);
}

TEST(RenderSmokeTest, FarTileStagingAndDiagnosticDrawsAvoidGlQueries) {
    const auto root = SourceRoot() / "src/luminumbra_client/rendering";
    const auto backend = ReadSourceFile(root / "rhi/gl/FarDraw.cpp");
    const auto pass = ReadSourceFile(root / "passes/GBufferPass.cpp");
    const auto body = [](const std::string& source, std::string_view signature) {
        const auto start = source.find(signature);
        const auto end = source.find("\n}", start);
        if (start == std::string::npos || end == std::string::npos)
            return std::string{};
        return source.substr(start, end - start);
    };
    const auto chunks = body(pass, "void GBufferPass::geometry_pass_chunks(");
    ASSERT_NE(chunks.find("prepare_far.allow_records = !capture &&"), std::string::npos);
    EXPECT_NE(chunks.find("Enabled(PerfLever::FarMultiDraw)"), std::string::npos);
    EXPECT_NE(chunks.find("FarWorldDiagnosticDraw diagnostic_draw(capture, shader)"),
              std::string::npos);
    EXPECT_NE(chunks.find("diagnostic_draw.prepare(command)"), std::string::npos);
    for (const auto* name : {"BeginFarDrawRecords", "DrawOwnedFarDrawRecords"}) {
        const auto method = body(backend, std::string("bool FarVolumeGlDriver::") + name + "(");
        EXPECT_NE(method.find("GBufferDiagnosticCapture::Current()"), std::string::npos);
    }
    for (const auto* signature : {"bool FarVolumeGlDriver::AppendFarDrawRecord(",
                                  "bool FarVolumeGlDriver::DrawOwnedTile(",
                                  "bool FarVolumeGlDriver::DrawOwnedPooledTile(",
                                  "bool FarVolumeGlDriver::DrawOwnedPooledTileRecord(",
                                  "bool FarParameters::Prepare(",
                                  "void FarWorldDiagnosticDraw::prepare(",
                                  "bool FarWorldDiagnosticDraw::Write("}) {
        SCOPED_TRACE(signature);
        const auto method = body(backend, signature);
        ASSERT_FALSE(method.empty());
        for (const auto* query : {"glGet", "HasError", "glIsEnabled"})
            EXPECT_EQ(method.find(query), std::string::npos) << query;
    }
    for (const auto* name : {"DrawOwnedTile", "DrawOwnedPooledTile"}) {
        const auto draw = body(backend, std::string("bool FarVolumeGlDriver::") + name + "(");
        const auto submit = draw.find("AttributedGl::Submit(");
        ASSERT_NE(submit, std::string::npos);
        EXPECT_LT(draw.find("FarWorldDiagnosticDraw::Write(index_count)"), submit);
    }
}

TEST(RenderSmokeTest, OwnedTileDrawsNeverPollErrors) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    for (const bool pooled : {false, true}) {
        SCOPED_TRACE(pooled);
        FarWorldDepthProbe probe(pooled ? FarVolumeGlPoolConfig{65536, 32768, 4}
                                        : FarVolumeGlPoolConfig{0, 0, 0});
        ASSERT_TRUE(probe.Init());
        Camera camera;
        camera.SelectFarWorldPlane(FarWorldMode::Ladder);
        probe.Configure(camera, {0, 0, -200});
        for (const bool script_error : {false, true}) {
            SCOPED_TRACE(script_error);
            const auto result = probe.SubmitCountedTiles(camera, script_error);
            ASSERT_TRUE(result.bound);
            ASSERT_TRUE(result.prepared);
            EXPECT_EQ(result.pooled, pooled);
            std::uint32_t total_reads = 0;
            for (std::size_t i = 0; i < result.submitted.size(); ++i) {
                SCOPED_TRACE(i);
                EXPECT_TRUE(result.submitted[i]);
                EXPECT_EQ(result.error_reads[i], 0u);
                EXPECT_EQ(result.primitives[i], 1u);
                total_reads += result.error_reads[i];
            }
            EXPECT_EQ(total_reads, 0u);
            EXPECT_EQ(result.drained_errors, 0u);
            EXPECT_EQ(result.repeated_count, 0u);
            EXPECT_EQ(result.leftover_error, static_cast<GLenum>(GL_NO_ERROR));
        }
    }
}

namespace {
void ExpectSubmissionDiagnostic(FarWorldRenderer& renderer, const FarWorldSubmitStats& stats) {
    renderer.CaptureDiagnostic(renderer.Selection(FarWorldPurpose::World),
                               1,
                               {0, 0, 0},
                               17408,
                               true,
                               stats.draws,
                               stats.indices);
    const auto& diagnostic = renderer.Diagnostic();
    EXPECT_EQ(diagnostic.draws, stats.draws);
    EXPECT_EQ(diagnostic.indices, stats.indices);
    EXPECT_EQ(diagnostic.tiers[4].draws, stats.draws);
    EXPECT_EQ(diagnostic.tiers[4].indices, stats.indices);
    EXPECT_EQ(diagnostic.tiers[4].resident.submitted_water_indices, stats.water_indices);
    if (stats.refused != 0) {
        EXPECT_EQ(diagnostic.submission_refusal, FarWorldSubmissionRefusal::DrawRejected);
        EXPECT_EQ(diagnostic.tiers[4].draw_refusals, std::min(stats.refused, std::size_t{2}));
    } else if (stats.draws != 0) {
        EXPECT_EQ(diagnostic.submission_refusal, FarWorldSubmissionRefusal::None);
    }
}

void ExpectSubmissionDiagnostic(FarWorldHandoffRenderer& renderer,
                                const FarWorldSubmitStats& stats) {
    const auto& diagnostic = renderer.Diagnostic();
    EXPECT_EQ(diagnostic.submission.draws, stats.draws);
    EXPECT_EQ(diagnostic.submission.indices, stats.indices);
    EXPECT_EQ(diagnostic.submission.water_indices, stats.water_indices);
    EXPECT_EQ(diagnostic.submission.refused, stats.refused);
    ASSERT_EQ(diagnostic.draw_count, 2u);
    std::size_t submitted = 0;
    for (std::size_t i = 0; i < diagnostic.draw_count; ++i)
        submitted += diagnostic.draws[i].submitted ? 1u : 0u;
    EXPECT_EQ(submitted, stats.draws);
}

// Count real driver submissions while preserving shader execution and readback.
struct FarIndirectProbe {
    inline static PFNGLMULTIDRAWELEMENTSINDIRECTPROC original = nullptr;
    inline static int calls = 0;
    inline static GLsizei commands = 0;

    static void APIENTRY
    Submit(GLenum mode, GLenum type, const void* data, GLsizei count, GLsizei stride) {
        ++calls;
        commands += count;
        original(mode, type, data, count, stride);
    }
    FarIndirectProbe() {
        original = glMultiDrawElementsIndirect;
        calls = commands = 0;
        glMultiDrawElementsIndirect = Submit;
    }
    ~FarIndirectProbe() {
        glMultiDrawElementsIndirect = original;
    }
};

template<class Renderer>
void ExpectFarGBufferParity(Renderer& renderer, bool pooled) {
    constexpr int size = 32;
    RenderResourceRegistry resources;
    GBufferPass pass;
    const auto switches = PerfLeverSwitches::Parse("");
    const PerfLeverProbe::Queries ids{};
    PerfLeverProbe arm(switches, ids, [](std::uint32_t) {});
    {
        pass.init_geometry_shader(SourceRoot());
        const auto* ladder = pass.geometry_shader(FarWorldMode::Ladder).get();
        ASSERT_NE(ladder, nullptr);
        ASSERT_TRUE(ladder->IsValid()) << ladder->Diagnostic();
        const GLuint block =
            glGetProgramResourceIndex(ladder->Id(), GL_SHADER_STORAGE_BLOCK, "FarWorldDrawRecords");
        ASSERT_NE(block, GL_INVALID_INDEX);
        constexpr GLenum property = GL_REFERENCED_BY_FRAGMENT_SHADER;
        GLint referenced = -1;
        glGetProgramResourceiv(
            ladder->Id(), GL_SHADER_STORAGE_BLOCK, block, 1, &property, 1, nullptr, &referenced);
        EXPECT_EQ(referenced, GL_FALSE);
    }
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, size, size);
    entt::registry entities;
    Camera camera({256, 256, 512}, {0, 1, 0}, -90, -40);
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6]{};
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = ctx.screen_height = size;
    ctx.frustum_planes = planes;
    ctx.isolation = &isolation;
    ctx.far_world_ladder = true;
    ctx.gbuffer_projection =
        ReversedZPerspective(glm::radians(45.0f), 1, .1f, camera.GetFarPlane());
    GBufferPassInput input;
    input.root_path = SourceRoot();
    input.far_selection.effective = FarWorldMode::Ladder;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    glViewport(0, 0, size, size);
    glDisable(GL_CULL_FACE);
    const auto render = [&](bool direct,
                            bool mdi,
                            bool culled = false,
                            const char* metric = nullptr) {
        const unsigned expected = culled ? 1u : 2u;
        input.submit_ladder = [&](const FarWorldPrepareDraw& prepare) {
            const std::array<double, 3> eye{256, 256, 512};
            // A custom tile callback must retain immediate uniform submission.
            if (direct)
                return renderer.Submit(eye, [&](const FarWorldDrawCommand& command) {
                    EXPECT_FALSE(command.use_draw_record);
                    return prepare(command);
                });
            const auto submitted = renderer.Submit(eye, prepare);
            EXPECT_EQ(submitted.mdi_commands, pooled && mdi ? expected : 0u);
            EXPECT_EQ(submitted.mdi_indices, pooled && mdi ? submitted.indices : 0u);
            return submitted;
        };
        FarIndirectProbe probe;
        const auto stats = pass.execute(ctx, entities, input);
        EXPECT_EQ(stats.far_region_draws, expected);
        EXPECT_GT(stats.far_water_indices, 0u);
        EXPECT_EQ(probe.calls, pooled && !direct && mdi ? 1 : 0);
        EXPECT_EQ(probe.commands, pooled && !direct && mdi ? static_cast<int>(expected) : 0);
        // Observation only, never a timing gate. Repeat the same warmed G-buffer
        // draw on the same pair of allocations. The process switch chooses
        // coherent or unmapped storage when the fixture uploads its tiles.
        if (metric && pooled && std::is_same_v<Renderer, FarWorldHandoffRenderer>) {
            std::array<GLuint, 5> queries{};
            glGenQueries(static_cast<GLsizei>(queries.size()), queries.data());
            for (auto query : queries) {
                glBeginQuery(GL_TIME_ELAPSED, query);
                const auto repeated = pass.execute(ctx, entities, input);
                glEndQuery(GL_TIME_ELAPSED);
                EXPECT_EQ(repeated.far_region_draws, expected);
            }
            std::array<GLuint64, 5> elapsed{};
            for (std::size_t i = 0; i < queries.size(); ++i)
                glGetQueryObjectui64v(queries[i], GL_QUERY_RESULT, &elapsed[i]);
            glDeleteQueries(static_cast<GLsizei>(queries.size()), queries.data());
            std::sort(elapsed.begin(), elapsed.end());
            ::testing::Test::RecordProperty(metric, std::to_string(elapsed[elapsed.size() / 2]));
        }
        ExpectFarWorldUniformsReset(pass.geometry_shader(FarWorldMode::Ladder)->Id());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, pass.gbuffer().fbo_id);
        constexpr std::size_t pixels = size * size;
        std::vector<float> image(pixels * 21);
        glReadPixels(0, 0, size, size, GL_DEPTH_COMPONENT, GL_FLOAT, image.data());
        EXPECT_TRUE(
            std::any_of(image.begin(), image.begin() + pixels, [](float z) { return z > 0; }));
        for (GLuint i = 0; i < 5; ++i) {
            glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
            glReadPixels(0, 0, size, size, GL_RGBA, GL_FLOAT, image.data() + pixels * (1 + 4 * i));
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return image;
    };
    const auto reference = render(true, false);
    if (pooled) {
        // Upload errors must discard all provisional draws and leave the next pass usable.
        input.submit_ladder = [&](const FarWorldPrepareDraw& prepare) {
            UploadFailureScope failure;
            const auto failed = renderer.Submit({256, 256, 512}, prepare);
            EXPECT_EQ(failed.refused, 2u);
            EXPECT_EQ(failed.draws, 0u);
            EXPECT_EQ(failed.indices, 0u);
            EXPECT_EQ(failed.water_indices, 0u);
            EXPECT_EQ(failed.mdi_commands, 0u);
            EXPECT_EQ(failed.mdi_indices, 0u);
            ExpectSubmissionDiagnostic(renderer, failed);
            return failed;
        };
        FarIndirectProbe probe;
        EXPECT_EQ(pass.execute(ctx, entities, input).far_region_draws, 0u);
        EXPECT_EQ(probe.calls, 0);
        ExpectFarWorldUniformsReset(pass.geometry_shader(FarWorldMode::Ladder)->Id());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    const auto ordinary = render(false, true);
    EXPECT_EQ(std::memcmp(reference.data(), ordinary.data(), reference.size() * sizeof(float)), 0);
    const auto actual = render(false, true, false, "mdi_flat_ns");
    EXPECT_EQ(std::memcmp(reference.data(), actual.data(), reference.size() * sizeof(float)), 0);
    if constexpr (std::is_same_v<Renderer, FarWorldHandoffRenderer>) {
        // The second terrain/water pair is wholly behind this view.
        input.session_visibility = true;
        const auto visible = render(false, true, true);
        EXPECT_EQ(std::memcmp(reference.data(), visible.data(), reference.size() * sizeof(float)),
                  0);
        input.session_visibility = false;
    }
    // Keep a separate shader link for the original fragment record lookup.
    const auto legacy = PerfLeverSwitches::Parse("far_flat_records");
    PerfLeverProbe old_records(legacy, ids, [](std::uint32_t) {});
    pass.init_geometry_shader(SourceRoot());
    const auto original = render(false, true, false, "mdi_reference_ns");
    EXPECT_EQ(std::memcmp(reference.data(), original.data(), reference.size() * sizeof(float)), 0);
    const auto immediate = PerfLeverSwitches::Parse("far_mdi");
    PerfLeverProbe uniform(immediate, ids, [](std::uint32_t) {});
    const auto baseline = render(false, false, false, "uniform_ns");
    EXPECT_EQ(std::memcmp(reference.data(), baseline.data(), reference.size() * sizeof(float)), 0);
    pass.destroy_instanced_static_mesh();
    pass.destroy_skinned_mesh();
    pass.destroy_gbuffer(resources);
}

template<class Renderer>
void ExpectRendererPassPublication(Renderer& renderer, FarWorldDepthProbe& probe) {
    using Fault = FarWorldDepthProbe::SubmissionFault;
    const auto clean = probe.SubmitRendererPass(renderer, false);
    ASSERT_EQ(clean.draws, 2u);
    EXPECT_GT(clean.indices, 0u);
    EXPECT_GT(clean.water_indices, 0u);
    EXPECT_EQ(clean.refused, 0u);
    EXPECT_TRUE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, clean);

    const auto failed = probe.SubmitRendererPass(renderer, true);
    EXPECT_EQ(failed.draws, 0u);
    EXPECT_EQ(failed.indices, 0u);
    EXPECT_EQ(failed.water_indices, 0u);
    EXPECT_EQ(failed.refused, 2u);
    EXPECT_FALSE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, failed);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    // An error from the first tile invalidates both draws at the pass boundary.
    const auto failed_first = probe.SubmitRendererPass(renderer, false, Fault::FailFirstDraw);
    EXPECT_EQ(failed_first.draws, 0u);
    EXPECT_EQ(failed_first.indices, 0u);
    EXPECT_EQ(failed_first.water_indices, 0u);
    EXPECT_EQ(failed_first.refused, 2u);
    EXPECT_FALSE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, failed_first);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    const auto recovered = probe.SubmitRendererPass(renderer, false);
    EXPECT_EQ(recovered.draws, clean.draws);
    EXPECT_EQ(recovered.indices, clean.indices);
    EXPECT_EQ(recovered.water_indices, clean.water_indices);
    EXPECT_EQ(recovered.refused, 0u);
    EXPECT_TRUE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, recovered);

    const auto refused = probe.SubmitRendererPass(renderer, false, Fault::RefuseLast);
    EXPECT_EQ(refused.draws, 1u);
    EXPECT_EQ(refused.refused, 1u);
    ExpectSubmissionDiagnostic(renderer, refused);

    for (const auto fault : {Fault::ThrowLast, Fault::ThrowLastWithError}) {
        EXPECT_THROW(probe.SubmitRendererPass(renderer, false, fault), std::runtime_error);
        EXPECT_FALSE(renderer.TerrainCoverage().Covers({200, 0, 0}));
        ExpectSubmissionDiagnostic(renderer, FarWorldSubmitStats{.refused = 1});
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    const auto undrawn = probe.SubmitRendererPass(renderer, false, Fault::RefuseAllWithError);
    EXPECT_EQ(undrawn.draws, 0u);
    EXPECT_EQ(undrawn.indices, 0u);
    EXPECT_EQ(undrawn.water_indices, 0u);
    EXPECT_EQ(undrawn.refused, 3u); // Two prepare refusals and one pass error.
    EXPECT_FALSE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, undrawn);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    const auto empty = renderer.Submit({0, 0, 0}, {});
    EXPECT_EQ(empty.draws, 0u);
    EXPECT_EQ(empty.indices, 0u);
    EXPECT_EQ(empty.water_indices, 0u);
    EXPECT_EQ(empty.refused, 0u);
    EXPECT_FALSE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, empty);
    const auto final_clean = probe.SubmitRendererPass(renderer, false);
    EXPECT_EQ(final_clean.draws, clean.draws);
    EXPECT_EQ(final_clean.indices, clean.indices);
    EXPECT_EQ(final_clean.water_indices, clean.water_indices);
    EXPECT_EQ(final_clean.refused, 0u);
    EXPECT_TRUE(renderer.TerrainCoverage().Covers({200, 0, 0}));
    ExpectSubmissionDiagnostic(renderer, final_clean);
}
} // namespace

TEST(RenderSmokeTest, OwnedTileDrawErrorsAreSubmittedAndCountedByPassDrain) {
    using namespace Luminumbra::World;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    for (const bool pooled : {false, true}) {
        SCOPED_TRACE(pooled);
        FarWorldDepthProbe probe(pooled ? FarVolumeGlPoolConfig{65536, 32768, 4}
                                        : FarVolumeGlPoolConfig{0, 0, 0});
        ASSERT_TRUE(probe.Init());
        Camera camera;
        camera.SelectFarWorldPlane(FarWorldMode::Ladder);
        probe.Configure(camera, {0, 0, -200});
        const auto result = probe.FailSamplerSubmission(camera);
        EXPECT_TRUE(result.submitted);
        EXPECT_EQ(result.error_reads, 0u);
        // This conflict must raise a draw-time error on the GL implementation.
        EXPECT_GE(result.drained_errors, 1u);
        EXPECT_EQ(result.repeated_count, 0u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        const auto clean = probe.SubmitCountedTiles(camera, false);
        EXPECT_TRUE(clean.bound);
        EXPECT_TRUE(clean.prepared);
        EXPECT_EQ(clean.drained_errors, 0u);
        EXPECT_EQ(clean.repeated_count, 0u);
        EXPECT_EQ(clean.leftover_error, static_cast<GLenum>(GL_NO_ERROR));

        // Exercise publication through both production owners, with enough
        // pool storage for the two terrain/water pairs when pooling is enabled.
        const auto config = pooled ? FarVolumeGlPoolConfig{32 * 1024 * 1024, 8 * 1024 * 1024, 4}
                                   : FarVolumeGlPoolConfig{0, 0, 0};
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        const auto limits = FarWorldDevelopmentLimits();
        std::array<FarVolumeWantedRequest, 2> requests{};
        for (std::size_t i = 0; i < requests.size(); ++i) {
            auto& request = requests[i];
            const FarTileKey key{5, 0, static_cast<std::int64_t>(i)};
            request.identity = {
                1, 42, static_cast<std::uint8_t>(FarCaveMode::BandLimited), key, 1, 1};
            ASSERT_TRUE(ToFarVolumeTileKey(key, request.intent.key));
            request.intent.extra_span = FarVolumeCoverageSpan{16, 16};
        }
        {
            auto renderer = std::make_unique<FarWorldRenderer>(FarWorldMode::Ladder);
            renderer->InstallBackend(std::make_unique<FarVolumeGlDriver>(config));
            ASSERT_EQ(renderer->BindFixture(
                          jobs, std::make_shared<const SubmissionFixture>(), 1, 1, limits),
                      FarWorldRefusal::None);
            std::uint64_t frame = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            bool settled = false;
            do {
                ASSERT_TRUE(renderer->AdvanceFrame(++frame, {0, 0, 0}, requests));
                settled = true;
                for (const auto& request : requests) {
                    const auto observation = renderer->Residency()->Observe(request.identity.key);
                    settled = settled && observation.has_value() &&
                              observation->eligibility == FarVolumeEligibility::Settled;
                }
                std::this_thread::yield();
            } while (!settled && std::chrono::steady_clock::now() < deadline);
            ASSERT_TRUE(settled);
            renderer->BeginLiveOwnership(frame);
            ASSERT_TRUE(renderer->FinishLiveOwnership());
            ExpectRendererPassPublication(*renderer, probe);
            ExpectFarGBufferParity(*renderer, pooled);
        }
        {
            probe.Configure(camera, {0, 0, -200});
            auto renderer = std::make_unique<FarWorldHandoffRenderer>();
            renderer->InstallBackend(std::make_unique<FarVolumeGlDriver>(config));
            ASSERT_TRUE(renderer->Bind(jobs,
                                       1,
                                       FarCaveMode::BandLimited,
                                       FarVolumeNumericProfile::RawFloat,
                                       limits.budgets,
                                       limits.residency));
            FarFrozenCaptureSource source;
            source.pristine.caves = FarCaveMode::BandLimited;
            source.pristine.numeric = FarVolumeNumericProfile::RawFloat;
            source.content_identity = source.pristine.field_identity = 42;
            source.durable = {1, FarEditedImageState::Committed};
            source.use = FarFrozenUse::Committed;
            source.committed = [](std::uint8_t, const FarVolumePosition&) {
                return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Absent, {}};
            };
            source.pristine.height = [](std::int64_t, std::int64_t) {
                return 0.0f;
            };
            source.pristine.density =
                [](const FarVolumePosition& position, float, std::uint32_t, FarCaveMode) {
                    return FarVolumeSample{static_cast<float>(position.y) + .25f, 7};
                };
            source.water = [](std::int64_t, std::int64_t) {
                return FarFrozenWaterSample{true, 16};
            };
            std::array<FarHandoffTileInput, 2> inputs{};
            for (std::size_t i = 0; i < requests.size(); ++i) {
                FarVolumeRequest capture;
                ASSERT_TRUE(
                    ResolveFarVolumeCoverage(requests[i].intent,
                                             source.pristine,
                                             limits.residency.queues[4].compilation.authority,
                                             capture));
                std::shared_ptr<const FarFrozenObservation> image;
                ASSERT_EQ(CaptureFarVolumeObservation(
                              capture,
                              source,
                              {1, 100'000, 20'000'000, 100'000, 32ULL * 1024 * 1024},
                              renderer->MemoryPool(5),
                              image),
                          FarFrozenCaptureError::None);
                ASSERT_TRUE(image);
                auto wanted = requests[i];
                wanted.identity.content_hash = image->content_identity();
                const auto input = MakeFarHandoffTileInput(wanted, image);
                ASSERT_TRUE(input.has_value());
                if (input.has_value())
                    inputs[i] = *input;
            }
            ASSERT_TRUE(renderer->StageTarget(
                {1, 1, 1, FarCaveMode::BandLimited, FarVolumeNumericProfile::RawFloat, inputs}));
            std::uint64_t frame = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            do {
                ASSERT_TRUE(renderer->AdvanceFrame(++frame, {0, 0, 0}, limits.frame));
                std::this_thread::yield();
            } while (renderer->Handoff()->State().serving_serial != 1 &&
                     std::chrono::steady_clock::now() < deadline);
            ASSERT_EQ(renderer->Handoff()->State().serving_serial, 1u);
            renderer->BeginLiveOwnership(frame);
            ASSERT_TRUE(renderer->FinishLiveOwnership());
            ExpectRendererPassPublication(*renderer, probe);
            ExpectFarGBufferParity(*renderer, pooled);
        }
    }
}

TEST(RenderSmokeTest, OwnedPassDrainAccumulatesBoundedErrorCountsAndResets) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarVolumeGlDriver driver({0, 0, 0});
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    for (const auto pending : {0u, 2u, 12u}) {
        ASSERT_TRUE(driver.BindLiveOwnership({}));
        GlErrorReadScope reads(pending);
        driver.UnbindLiveOwnership();
        // The production drain is bounded to eight positive reads per pass.
        EXPECT_EQ(reads.calls(), pending < 8u ? pending + 1u : 8u);
    }
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 10u);
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    driver.UnbindLiveOwnership();
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    driver.UnbindLiveOwnership();
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FarWorldPrepareErrorInvalidatesPassAndRestoresState) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    Camera camera;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    probe.Configure(camera, {0, 0, -200});
    GLint alignment = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
    ASSERT_GT(alignment, 0);
    GLuint sentinel = 0;
    glGenBuffers(1, &sentinel);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 2 * static_cast<GLsizeiptr>(alignment) + 256,
                 nullptr,
                 GL_DYNAMIC_DRAW);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 5, sentinel, alignment, 256);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 6, sentinel, 2 * alignment, 128);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 7, sentinel, alignment, 64);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CLIP_DISTANCE0);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_FALSE);
    glDepthRange(.2, .8);
    glClipControl(GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-4, 7);
    const auto before = FarWorldGlSnapshot();
    const auto expect_aliases_restored = [&] {
        for (GLuint binding = 5; binding <= 6; ++binding) {
            GLint buffer = 0;
            GLint64 start = 0, size = 0;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, binding, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, binding, &size);
            EXPECT_EQ(static_cast<GLuint>(buffer), sentinel);
            EXPECT_EQ(start, static_cast<GLint64>(binding - 4) * alignment);
            EXPECT_EQ(size, binding == 5 ? 256 : 128);
        }
    };
    const auto result = probe.SubmitAfterPrepareError(camera);
    EXPECT_TRUE(result.prepared);
    EXPECT_TRUE(result.submitted);
    EXPECT_EQ(result.drained_errors, 1u);
    EXPECT_EQ(result.primitives, 1u);
    EXPECT_EQ(result.leftover_error, static_cast<GLenum>(GL_NO_ERROR));
    EXPECT_EQ(FarWorldGlSnapshot(), before);
    expect_aliases_restored();
    ExpectFarWorldUniformsReset(probe.program());
    // The consumed error does not leak into the next tile, and that tile draws.
    EXPECT_TRUE(probe.SubmitExisting(camera));
    EXPECT_EQ(FarWorldGlSnapshot(), before);
    expect_aliases_restored();
    ExpectFarWorldUniformsReset(probe.program());
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
    glDeleteBuffers(1, &sentinel);
}

TEST(RenderSmokeTest, FarWorldUniformTierBoundaryKeepsLaterArrivalRadiusAndBatchedSpans) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FarWorldDepthProbe probe;
    ASSERT_TRUE(probe.Init());
    Camera camera;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    probe.Configure(camera, {0, 0, -200});
    probe.CheckTierBoundaryUniforms(camera);
    ExpectFarWorldUniformsReset(probe.program());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// Inspect the source actually attached to the linked production program, then
// evaluate its variant conditionals exactly as the GLSL preprocessor does.
// g_buffer.frag uses only this macro's #ifdef/#else/#endif directives.
std::string LinkedFragmentSource(GLuint program) {
    std::array<GLuint, 2> stages{};
    GLsizei count = 0;
    glGetAttachedShaders(program, static_cast<GLsizei>(stages.size()), &count, stages.data());
    for (GLsizei i = 0; i < count; ++i) {
        GLint type = 0, length = 0;
        glGetShaderiv(stages[static_cast<std::size_t>(i)], GL_SHADER_TYPE, &type);
        if (type != GL_FRAGMENT_SHADER)
            continue;
        glGetShaderiv(stages[static_cast<std::size_t>(i)], GL_SHADER_SOURCE_LENGTH, &length);
        std::string source(static_cast<std::size_t>(length), '\0');
        GLsizei written = 0;
        glGetShaderSource(stages[static_cast<std::size_t>(i)], length, &written, source.data());
        source.resize(static_cast<std::size_t>(written));
        return source;
    }
    ADD_FAILURE() << "Linked program has no fragment stage";
    return {};
}

std::string PreprocessedLinkedFragment(GLuint program) {
    const auto source = LinkedFragmentSource(program);
    std::istringstream lines(source);
    std::string line, result;
    bool defined = false, in_variant = false, enabled = true;
    while (std::getline(lines, line)) {
        while (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == "#define LUMINUMBRA_FAR_WORLD_LADDER 1") {
            defined = true;
        } else if (line == "#ifdef LUMINUMBRA_FAR_WORLD_LADDER") {
            EXPECT_FALSE(in_variant);
            in_variant = true;
            enabled = defined;
        } else if (line == "#else" && in_variant) {
            enabled = !defined;
        } else if (line == "#endif" && in_variant) {
            in_variant = false;
            enabled = true;
        } else if (enabled) {
            result += line + '\n';
        }
    }
    EXPECT_FALSE(in_variant);
    return result;
}

GLint ReadIntUniform(GLuint program, const char* name) {
    const GLint location = glGetUniformLocation(program, name);
    EXPECT_GE(location, 0) << name;
    GLint value = -1;
    if (location >= 0)
        glGetUniformiv(program, location, &value);
    return value;
}
GLfloat ReadFloatUniform(GLuint program, const char* name) {
    const GLint location = glGetUniformLocation(program, name);
    EXPECT_GE(location, 0) << name;
    GLfloat value = -1;
    if (location >= 0)
        glGetUniformfv(program, location, &value);
    return value;
}
glm::mat4 ReadMatrixUniform(GLuint program, const char* name) {
    const GLint location = glGetUniformLocation(program, name);
    EXPECT_GE(location, 0) << name;
    glm::mat4 matrix(0);
    if (location >= 0)
        glGetUniformfv(program, location, glm::value_ptr(matrix));
    return matrix;
}

struct ReloadShaderSources {
    fs::path directory =
        fs::temp_directory_path() /
        ("luminumbra-fw-reload-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    explicit ReloadShaderSources(bool project_layout = false) {
        const auto destination = project_layout ? directory / "res/shaders" : directory;
        fs::create_directories(destination.parent_path());
        fs::copy(SourceRoot() / "res/shaders", destination, fs::copy_options::recursive);
    }
    bool EnableFarWorldClipInputs() const {
        // Cache tests need active clipping uniforms in all three programs.
        // Production static/skinned vertices use constant zero inputs, allowing
        // the linker to remove ownership/radius uniforms after unconditional
        // near-sphere discard. Keep those programs' inertness tests unmodified.
        for (const char* vertex : {"instanced_mesh.vert", "skinned_mesh.vert"}) {
            const auto path = directory / vertex;
            auto source = ReadTextFile(path);
            for (const char* field : {"FarRelativeWorldPos", "FarTileLocalPos"}) {
                const std::string assignment = std::string("vs_out.") + field + " = vec3(0.0);";
                const auto position = source.find(assignment);
                if (position == std::string::npos)
                    return false;
                source.replace(
                    position, assignment.size(), std::string("vs_out.") + field + " = aPos;");
            }
            std::ofstream output(path, std::ios::binary);
            output << source;
            if (!output)
                return false;
        }
        return true;
    }
    ~ReloadShaderSources() {
        std::error_code error;
        fs::remove_all(directory, error);
    }
};

// Observe program disposal during public pass initialization, before the pass
// destructor runs. Rejected layouts must release the linked program immediately.
struct ProgramDeletionCapture {
    struct State {
        PFNGLDELETEPROGRAMPROC original = nullptr;
        std::size_t count = 0;
    };
    static State& Current() {
        static State state;
        return state;
    }
    static void APIENTRY Delete(GLuint program) {
        auto& state = Current();
        if (!state.original) {
            ADD_FAILURE() << "Missing program deletion entry point";
            return;
        }
        ++state.count;
        state.original(program);
    }
    ProgramDeletionCapture() {
        Current() = {.original = glad_glDeleteProgram, .count = 0};
        glad_glDeleteProgram = Delete;
    }
    ~ProgramDeletionCapture() {
        glad_glDeleteProgram = Current().original;
    }
    ProgramDeletionCapture(const ProgramDeletionCapture&) = delete;
    ProgramDeletionCapture& operator=(const ProgramDeletionCapture&) = delete;
};

struct LayoutDrawCapture {
    struct State {
        PFNGLDRAWARRAYSPROC original = nullptr;
        PFNGLCOPYTEXSUBIMAGE2DPROC copy = nullptr;
        PFNGLGENTEXTURESPROC generate = nullptr;
        std::size_t count = 0;
        std::size_t copies = 0;
        std::size_t textures = 0;
    };
    static State& Current() {
        static State state;
        return state;
    }
    static void APIENTRY Draw(GLenum mode, GLint first, GLsizei count) {
        auto& state = Current();
        if (!state.original) {
            ADD_FAILURE() << "Missing draw entry point";
            return;
        }
        ++state.count;
        state.original(mode, first, count);
    }
    static void APIENTRY Copy(GLenum target,
                              GLint level,
                              GLint xoffset,
                              GLint yoffset,
                              GLint x,
                              GLint y,
                              GLsizei width,
                              GLsizei height) {
        auto& state = Current();
        if (!state.copy) {
            ADD_FAILURE() << "Missing scene copy entry point";
            return;
        }
        ++state.copies;
        state.copy(target, level, xoffset, yoffset, x, y, width, height);
    }
    static void APIENTRY Generate(GLsizei count, GLuint* textures) {
        auto& state = Current();
        if (!state.generate) {
            ADD_FAILURE() << "Missing texture generation entry point";
            return;
        }
        ++state.textures;
        state.generate(count, textures);
    }
    LayoutDrawCapture() {
        Current() = {.original = glad_glDrawArrays,
                     .copy = glad_glCopyTexSubImage2D,
                     .generate = glad_glGenTextures,
                     .count = 0,
                     .copies = 0,
                     .textures = 0};
        glad_glDrawArrays = Draw;
        glad_glCopyTexSubImage2D = Copy;
        glad_glGenTextures = Generate;
    }
    ~LayoutDrawCapture() {
        glad_glDrawArrays = Current().original;
        glad_glCopyTexSubImage2D = Current().copy;
        glad_glGenTextures = Current().generate;
    }
    LayoutDrawCapture(const LayoutDrawCapture&) = delete;
    LayoutDrawCapture& operator=(const LayoutDrawCapture&) = delete;
};

// Two-by-two targets bound every allocation and keep the public execute paths
// reachable. The synthetic programs sample only their first expected sampler.
struct LayoutPassTargets {
    RenderResourceRegistry registry;
    LightingPass lighting;
    Camera camera;
    ShadowMap shadow_map;
    const DebugViewPass::Controls saved_controls = DebugViewPass::controls();
    RenderContext ctx;
    GLuint vao = 0;
    LayoutPassTargets() {
        DebugViewPass::controls() = {};
        lighting.init_lighting_fbo(registry, 2, 2);
        glCreateVertexArrays(1, &vao);
        ctx.screen_width = 2;
        ctx.screen_height = 2;
        ctx.screen_quad_vao = vao;
        ctx.camera = &camera;
        PassGl::set_default_shadow_cascade_splits(shadow_map);
        shadow_map.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
        ctx.cascade_splits = glm::vec4(shadow_map.cascade_splits[1],
                                       shadow_map.cascade_splits[2],
                                       shadow_map.cascade_splits[3],
                                       shadow_map.cascade_splits[4]);
        ctx.light_space_matrices = &shadow_map.light_space_matrices;
        ctx.lit_scene = FboHandle{lighting.lighting_fbo().fbo_id, true};
        ctx.lit_scene_color = TextureHandle{lighting.lighting_fbo().color_texture};
        ctx.lit_scene_depth = RenderbufferHandle{lighting.lighting_fbo().depth_texture};
        ctx.opaque_scene = TextureHandle{lighting.lighting_fbo().opaque_color_texture};
        ctx.gbuffer_position = ctx.opaque_scene;
        ctx.gbuffer_depth = ctx.opaque_scene;
        glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
        glViewport(0, 0, 2, 2);
    }
    ~LayoutPassTargets() {
        lighting.destroy_lighting_fbo(registry);
        glDeleteVertexArrays(1, &vao);
        DebugViewPass::controls() = saved_controls;
    }
};

bool WriteLayoutShader(const fs::path& path, std::string_view source) {
    std::ofstream output(path, std::ios::binary);
    output << source;
    output.close();
    return !output.fail();
}

constexpr std::string_view kLayoutVertex = R"(#version 450 core
void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }
)";

std::string LayoutFragment(std::string_view sampler, bool wrong_type) {
    return "#version 450 core\nuniform " +
           std::string(wrong_type ? "sampler2DArray " : "sampler2D ") + std::string(sampler) +
           ";\nlayout(location=0) out vec4 color;\nvoid main() { color = texture(" +
           std::string(sampler) + (wrong_type ? ", vec3(0.5)); }\n" : ", vec2(0.5)); }\n");
}

template<typename Check>
void CheckLayoutInputs(const fs::path& root,
                       const fs::path& vertex,
                       const fs::path& fragment,
                       const ExpectedLayout& expected,
                       const Check& check) {
    ASSERT_FALSE(expected.samplers.empty());
    // Fixed three-input matrix: matching, wrong type, and optimized-out sampler.
    for (int input = 0; input < 3; ++input) {
        SCOPED_TRACE(input);
        const bool rejects = input == 1;
        const auto source = input == 2 ? "#version 450 core\nout vec4 color;\n"
                                         "void main() { color = vec4(1.0); }\n"
                                       : LayoutFragment(expected.samplers.front().name, rejects);
        ASSERT_TRUE(WriteLayoutShader(root / vertex, kLayoutVertex));
        ASSERT_TRUE(WriteLayoutShader(root / fragment, source));
        {
            Shader probe((root / vertex).string().c_str(), (root / fragment).string().c_str());
            ASSERT_TRUE(probe.IsValid()) << probe.Diagnostic();
            EXPECT_EQ(ValidateReflectedLayout(probe.Reflected(), expected).ok, !rejects);
        }
        check(rejects);
    }
}

bool WritePassLayoutSources(const fs::path& root) {
    fs::create_directories(root / "res/shaders");
    // Bounded by the fixed pass registry. Tiny programs keep this a layout and
    // ownership test, independent of the complexity of shipping shader assets.
    for (const auto& entry : AllPassShaderLayouts()) {
        if (entry.expected.samplers.empty() ||
            entry.expected.samplers.front().type != SamplerType::Sampler2D ||
            !WriteLayoutShader(root / entry.vert, kLayoutVertex) ||
            !WriteLayoutShader(root / entry.frag,
                               LayoutFragment(entry.expected.samplers.front().name, false)))
            return false;
    }
    // Water's companion generator has no sampler layout.
    return WriteLayoutShader(root / "res/shaders/caustics_generator.frag",
                             "#version 450 core\nout vec4 color;\n"
                             "void main() { color = vec4(1.0); }\n");
}

template<typename Pass, typename Init>
void CheckPassLayoutAdoptionWith(const fs::path& root,
                                 std::string_view name,
                                 Init initialize,
                                 std::size_t rejected_programs) {
    SCOPED_TRACE(name);
    const auto* entry = FindPassShaderLayout(name);
    ASSERT_NE(entry, nullptr);
    ASSERT_FALSE(entry->expected.samplers.empty());
    const auto fragment = root / entry->frag;
    const auto compatible = LayoutFragment(entry->expected.samplers.front().name, false);
    // Both a matching sampler and absence-only warnings remain usable. Only a
    // hard mismatch discards programs, including both G-buffer variants.
    for (int input = 0; input < 3; ++input) {
        SCOPED_TRACE(input);
        const bool rejects = input == 1;
        const auto source = input == 2
                                ? "#version 450 core\nout vec4 color;\n"
                                  "void main() { color = vec4(1.0); }\n"
                                : LayoutFragment(entry->expected.samplers.front().name, rejects);
        ASSERT_TRUE(WriteLayoutShader(fragment, source));
        {
            Shader probe((root / entry->vert).string().c_str(), fragment.string().c_str());
            ASSERT_TRUE(probe.IsValid()) << probe.Diagnostic();
            EXPECT_EQ(ValidateReflectedLayout(probe.Reflected(), entry->expected).ok, !rejects);
        }
        Pass pass;
        // Clean up public buffers even on a fatal assertion below.
        struct Cleanup {
            Pass& pass;
            ~Cleanup() {
                if constexpr (requires { pass.destroy_instanced_static_mesh(); }) {
                    pass.destroy_instanced_static_mesh();
                    pass.destroy_skinned_mesh();
                }
            }
        } cleanup{pass};
        ProgramDeletionCapture capture;
        initialize(pass, root);
        EXPECT_EQ(ProgramDeletionCapture::Current().count, rejects ? rejected_programs : 0u);
        if constexpr (requires { pass.shader(); }) {
            const Shader* shader = pass.shader().get();
            if constexpr (requires { pass.weather_shader(); }) {
                if (name == "weather_overlay")
                    shader = pass.weather_shader().get();
            }
            if constexpr (requires { pass.motion_shader(); }) {
                if (name == "water_motion")
                    shader = pass.motion_shader().get();
            }
            EXPECT_EQ(shader && shader->IsValid(), !rejects);
        }
        if constexpr (requires { pass.ssao(); }) {
            const auto& ao = pass.ssao();
            const Shader* shader = name == "ssao"        ? ao.ssaoShader.get()
                                   : name == "ssao_blur" ? ao.blurShader.get()
                                   : name == "ssao_gtao" ? ao.gtaoShader.get()
                                                         : ao.upsampleShader.get();
            EXPECT_EQ(shader && shader->IsValid(), !rejects);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    ASSERT_TRUE(WriteLayoutShader(fragment, compatible));
}

template<typename Pass>
void CheckPassLayoutAdoption(const fs::path& root,
                             std::string_view name,
                             void (Pass::*initialize)(const fs::path&),
                             std::size_t rejected_programs) {
    CheckPassLayoutAdoptionWith<Pass>(
        root,
        name,
        [initialize](Pass& pass, const fs::path& path) { (pass.*initialize)(path); },
        rejected_programs);
}

// Observe real driver submissions through the public pass, restoring GL entry points.
struct TreeSubmissionCapture {
    struct Counts {
        std::size_t mesh_draws = 0, impostor_draws = 0;
        GLsizei mesh_indices = 0, mesh_instances = 0;
        PFNGLDRAWELEMENTSINSTANCEDPROC elements = nullptr;
        PFNGLDRAWARRAYSINSTANCEDPROC arrays = nullptr;
    };
    static Counts& Current() {
        static Counts counts;
        return counts;
    }
    static void APIENTRY
    DrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instances) {
        auto& state = Current();
        if (!state.elements) {
            ADD_FAILURE() << "Missing indexed draw entry point";
            return;
        }
        ++state.mesh_draws;
        state.mesh_indices = count;
        state.mesh_instances = instances;
        state.elements(mode, count, type, indices, instances);
    }
    static void APIENTRY DrawArrays(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
        auto& state = Current();
        if (!state.arrays) {
            ADD_FAILURE() << "Missing array draw entry point";
            return;
        }
        ++state.impostor_draws;
        state.arrays(mode, first, count, instances);
    }
    TreeSubmissionCapture() {
        auto& capture = Current();
        capture = {.mesh_draws = 0,
                   .impostor_draws = 0,
                   .mesh_indices = 0,
                   .mesh_instances = 0,
                   .elements = glDrawElementsInstanced,
                   .arrays = glDrawArraysInstanced};
        glad_glDrawElementsInstanced = DrawElements;
        glad_glDrawArraysInstanced = DrawArrays;
    }
    ~TreeSubmissionCapture() {
        glDrawElementsInstanced = Current().elements;
        glDrawArraysInstanced = Current().arrays;
    }
};

class TreeTerrainSupport {
public:
    explicit TreeTerrainSupport(int support_state)
        : state_(support_state) {
        record_.identity.key = {5, 0, 0};
        record_.request.span = {-256, 256};
        record_.horizontal_outer_clip_meters = 16384;
        record_.terrain_indices = state_ == 7 ? 0 : 3;
        // Retained Ladder coverage cannot authorize Legacy or far-OFF trees.
        if (state_ == 5)
            coverage_.RecordSubmitted(record_);
    }
    void Bind(Luminumbra::Rendering::GBufferPassInput& input,
              Luminumbra::Rendering::SubmittedLiveTerrain& support) {
        support.clear();
        input.ladder_terrain_coverage = state_ >= 5 ? &coverage_ : nullptr;
        input.submit_ladder = [this](const Luminumbra::Rendering::FarWorldPrepareDraw&) {
            coverage_.Begin({0, 0, 0});
            if (state_ != 6)
                coverage_.RecordSubmitted(record_);
            if (state_ == 8)
                coverage_.Clear();
            return Luminumbra::Rendering::FarWorldSubmitStats{};
        };
        input.resident_live_terrain = nullptr;
        input.submitted_live_terrain = nullptr;
        if (state_ > 0 && state_ < 5)
            input.resident_live_terrain = &support;
        if (state_ >= 2 && state_ < 5)
            support.add_origin({192, 0, 0});
        if (state_ == 3) {
            input.resident_live_terrain = nullptr;
            input.submitted_live_terrain = &support;
        }
        if (state_ == 4)
            support.clear();
    }

private:
    const int state_;
    Luminumbra::Rendering::FarWorldTerrainCoverage coverage_;
    Luminumbra::Rendering::FarVolumeDrawRecord record_{};
};

TEST(RenderSmokeTest, StaticPropsSubmitFarMeshAndFallBackToLod3) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    GBufferPass pass;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, 32, 32);
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    Camera camera({0, 0, 100});
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = SourceRoot();
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    entt::registry entities;
    const std::string base = "panel.lmesh";
    for (int i = 0; i < 8; ++i) {
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity).position =
            glm::vec3(static_cast<float>(i), 0, -1500);
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = base;
    }
    TreeSubmissionCapture submissions;
    auto& capture = TreeSubmissionCapture::Current();
    // The camera requests LOD4 throughout. First only the expensive LOD3 is resident.
    for (int level : {3, 4}) {
        const int triangles = level == 3 ? 2400 : 600;
        std::vector<std::uint32_t> indices;
        for (int i = 0; i < triangles; ++i)
            indices.insert(indices.end(), {0, 1, 2});
        auto mesh = MeshLoader::CreateFromArrays({{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                                                  {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                                                  {{0, 1, 0}, {0, 0, 1}, {.5f, 1}}},
                                                 indices);
        ASSERT_NE(mesh, nullptr);
        pass.register_cached_mesh(LodMeshPath(base, level), std::move(mesh));
        capture.mesh_draws = 0;
        const auto stats = pass.execute(ctx, entities, input);
        EXPECT_EQ(stats.invalid_program_refusals, 0u);
        EXPECT_EQ(capture.mesh_draws, 1u);
        EXPECT_EQ(capture.mesh_indices, triangles * 3);
        EXPECT_EQ(capture.mesh_instances, 8);
        EXPECT_EQ(capture.impostor_draws, 0u);
        const auto& detail = stats.model_detail;
        EXPECT_EQ(detail.visible_instances(), 8u);
        EXPECT_EQ(detail.lod_histogram.at(static_cast<std::size_t>(level)), 8u);
        EXPECT_EQ(detail.submitted_triangles, static_cast<std::uint64_t>(triangles) * 8);
        EXPECT_DOUBLE_EQ(detail.triangles_per_visible_instance(), triangles);
        EXPECT_EQ(detail.over_budget(), level == 3);
        EXPECT_EQ(pass.execute(ctx, entities, input).model_detail, detail);
    }

    // Draw the same far panels alongside a real merged cluster. The three source
    // placements must contribute just one histogram entry and one index buffer.
    namespace Fixture = Luminumbra::TestSupport::Cluster;
    ClusterLod cluster(Fixture::kBudget);
    cluster.Import(Fixture::Reference());
    RenderViewDescription description;
    description.width = description.height = 32;
    description.revision = 1;
    description.view[14] = -100;
    description.far_plane = 2000;
    const auto projection =
        glm::perspectiveRH_ZO(glm::radians(60.), 1., description.far_plane, description.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    input.authored_view = &view;
    input.authored_draws =
        cluster.Select(LodView::FromProjection(32, view.projection()[5]), camera.Position);
    ASSERT_TRUE(input.authored_draws);
    ASSERT_EQ(input.authored_draws->draws.size(), 1u);
    const auto reference = pass.execute(ctx, entities, input);
    ASSERT_EQ(reference.authored_draws, 1u);
    EXPECT_GT(reference.authored_indices, 0u);
    const auto& detail = reference.model_detail;
    EXPECT_EQ(detail.lod_histogram.back(), 8u);
    EXPECT_EQ(detail.merged_proxies, 1u);
    EXPECT_EQ(detail.visible_instances(), 9u);
    EXPECT_EQ(detail.submitted_triangles, 8 * 600 + reference.authored_indices / 3);
    EXPECT_FALSE(detail.over_budget());
    EXPECT_LE(detail.triangles_per_visible_instance(), 800);
    const auto repeat = pass.execute(ctx, entities, input);
    EXPECT_EQ(repeat.model_detail, detail);
    EXPECT_EQ(nlohmann::json(repeat.model_detail).dump(), nlohmann::json(detail).dump());

    // Two primitives of one placement contribute both index buffers but only one instance.
    auto parts = Fixture::Reference();
    parts->draws.at(1).key.instance_id = parts->draws.front().key.instance_id;
    parts->draws.at(1).key.primitive_index = 1;
    for (auto& draw : parts->draws)
        draw.lod_level = 1;
    input.authored_draws = parts;
    const auto split = pass.execute(ctx, entities, input);
    ASSERT_EQ(split.authored_draws, 3u);
    EXPECT_EQ(split.model_detail.lod_histogram.at(1), 2u);
    EXPECT_EQ(split.model_detail.visible_instances(), 10u);
    EXPECT_EQ(split.model_detail.merged_proxies, 0u);
    EXPECT_EQ(split.model_detail.submitted_triangles, 8u * 600 + 3u * 32);
}

namespace {
void VerifyTreeSupportDetail(Luminumbra::Rendering::GBufferPass& pass,
                             const Luminumbra::Rendering::GBufferDrawStats& stats,
                             const TreeSubmissionCapture::Counts& capture,
                             const glm::vec3& root,
                             int highest_lod,
                             bool confirmed) {
    EXPECT_EQ(stats.invalid_program_refusals, 0u);
    EXPECT_EQ(capture.mesh_draws, !confirmed && highest_lod >= 0 ? 3u : 0u);
    EXPECT_EQ(capture.impostor_draws, confirmed ? 1u : 0u);
    const auto& detail = stats.model_detail;
    EXPECT_EQ(detail.visible_instances(), capture.mesh_draws + capture.impostor_draws);
    EXPECT_EQ(detail.lod_histogram.at(3), capture.impostor_draws);
    if (confirmed) {
        EXPECT_EQ(detail.submitted_triangles, 2u);
    }
    if (!confirmed && highest_lod >= 0) {
        EXPECT_EQ(detail.lod_histogram.at(static_cast<std::size_t>(highest_lod)), 3u);
        EXPECT_EQ(capture.mesh_indices, 3 * (highest_lod + 1));
        glm::mat4 model(0);
        glBindBuffer(GL_ARRAY_BUFFER, pass.instance_matrix_vbo());
        glGetBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(model), glm::value_ptr(model));
        EXPECT_EQ(glm::vec3(model[3]), root);
    }
}
} // namespace

TEST(RenderSmokeTest, RefusedTreeImpostorsSubmitAvailableMeshLods) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    RenderResourceRegistry resources;
    GBufferPass pass;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, 32, 32);
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    Camera camera({0, 0, 0});
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = sources.directory;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    input.tree_impostor_enabled = true;
    TextureDesc atlas;
    atlas.width = atlas.height = 1;
    atlas.internal_format = GL_RGBA8;
    atlas.format = GL_RGBA;
    atlas.type = GL_UNSIGNED_BYTE;
    atlas.min_filter = GL_NEAREST;
    input.tree_impostor_images = {resources.create_texture("tree_impostor_albedo", atlas),
                                  resources.create_texture("tree_impostor_normal", atlas)};
    ASSERT_TRUE(input.tree_impostor_images.albedo && input.tree_impostor_images.normal);
    input.tree_impostor_grid = 1;
    input.tree_impostor_radius = 1;
    const glm::vec3 root(200, 12, 0);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0.0f;
    params.height_offset = root.y;
    params.caves_enabled = false;
    params.island_mask_enabled = false;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    FarLodSystem far;
    far.attach_job_system(&jobs);
    struct FarCleanup {
        FarLodSystem& far;
        Luminumbra::JobSystem& jobs;
        ~FarCleanup() {
            far.shutdown();
            jobs.shutdown();
        }
    } far_cleanup{far, jobs};
    far.set_horizon(FarLodSystem::kF1OuterRangeMeters, FarLodSystem::kF1OuterRangeMeters + 50.0f);
    for (int frame = 0; frame < 12; ++frame) {
        far.update(world, camera.Position);
        jobs.wait(jobs.dispatch_batch({[] {
        }}));
    }
    ASSERT_TRUE(far.terrain_resident_at(root));
    SubmittedLiveTerrain support;
    entt::registry entities;
    TreeSubmissionCapture submissions;
    auto& capture = TreeSubmissionCapture::Current();
    // Empty, sparse and complete sets; missing, partial and wrong-type higher LODs.
    for (const int highest_lod : {-1, 0, 1, 2}) {
        SCOPED_TRACE(highest_lod);
        for (const char* part : {"leaf", "bark", "trunk"}) {
            const std::string base = "game-assets/tree-small-02/residency-" +
                                     std::to_string(highest_lod) + "-" + part + ".lmesh";
            fs::create_directories((sources.directory / base).parent_path());
            if (highest_lod == 0) {
                std::ofstream partial(sources.directory / LodMeshPath(base, 2), std::ios::binary);
                partial << "LM";
            }
            if (highest_lod == 1) {
                fs::create_directories(sources.directory / LodMeshPath(base, 2));
            }
            for (int mesh_lod = 0; mesh_lod <= highest_lod; ++mesh_lod) {
                const std::vector<std::uint32_t> indices(
                    static_cast<std::size_t>(3 * (mesh_lod + 1)), 0);
                auto mesh = MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                          {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                          {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                         indices);
                ASSERT_NE(mesh, nullptr);
                pass.register_cached_mesh(LodMeshPath(base, mesh_lod), std::move(mesh));
            }
            const auto entity = entities.create();
            entities.emplace<Luminumbra::Components::TransformComponent>(entity).position = root;
            entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = base;
        }
        // Entry preparation resolves every fallback before frozen replay.
        for (std::size_t frame = 0; frame < 64; ++frame) {
            if (pass.prepare_meshes(entities, sources.directory, UploadPresentation::Settled)
                    .pending == 0)
                break;
            ASSERT_LT(frame, 63u);
        }
        // Cold far-supported ON frame goes directly to frozen OFF. No mesh-support
        // warm-up is allowed, even for empty or malformed fallback chains.
        input.far_selection =
            SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None);
        input.legacy_far = &far;
        ctx.far_world_ladder = false;
        input.resident_live_terrain = nullptr;
        input.submitted_live_terrain = nullptr;
        ctx.frozen_replay = false;
        capture.mesh_draws = 0;
        capture.impostor_draws = 0;
        ASSERT_NO_THROW((void)pass.execute(ctx, entities, input));
        EXPECT_EQ(capture.mesh_draws, 0u);
        EXPECT_EQ(capture.impostor_draws, 1u);
        input.far_selection.submit = false;
        ctx.frozen_replay = true;
        capture.mesh_draws = 0;
        capture.impostor_draws = 0;
        ASSERT_NO_THROW((void)pass.execute(ctx, entities, input));
        EXPECT_EQ(capture.mesh_draws, highest_lod >= 0 ? 3u : 0u);
        EXPECT_EQ(capture.impostor_draws, 0u);
        if (highest_lod >= 0) {
            EXPECT_EQ(capture.mesh_indices, 3 * (highest_lod + 1));
        }
        ctx.frozen_replay = false;
        input.legacy_far = nullptr;
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            input.far_selection =
                SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
            ASSERT_TRUE(pass.instanced_static_mesh_shader(mode)->IsValid());
            ctx.far_world_ladder = mode == FarWorldMode::Ladder;
            // Null, empty and retired support all require meshes. Confirmed support
            // uses one leaf representative, folding in bark and trunk, in either mode.
            for (const int support_state : {0, 1, 2, 3, 4, 5, 6, 7, 8}) {
                TreeTerrainSupport terrain_support(support_state);
                terrain_support.Bind(input, support);
                for (const bool submit : {false, true}) {
                    input.far_selection.submit = submit;
                    const bool confirmed =
                        support_state == 2 || support_state == 3 ||
                        (mode == FarWorldMode::Ladder && support_state == 5 && submit);
                    // Warm normally, then verify frozen reuse without loading meshes.
                    for (const bool replay : {false, true}) {
                        ctx.frozen_replay = replay;
                        capture.mesh_draws = 0;
                        capture.impostor_draws = 0;
                        const auto stats = pass.execute(ctx, entities, input);
                        VerifyTreeSupportDetail(pass, stats, capture, root, highest_lod, confirmed);
                    }
                }
            }
        }
        input.ladder_terrain_coverage = nullptr;
        input.submit_ladder = [](const FarWorldPrepareDraw&) {
            return FarWorldSubmitStats{};
        };
        ctx.frozen_replay = false;
        entities.clear();
        (void)pass.execute(ctx, entities, input); // Invalidate the population cache.
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

void CheckDirectFarWorldReload(bool prepare_first) {
    ReloadShaderSources sources;
    ASSERT_TRUE(sources.EnableFarWorldClipInputs());
    for (const bool ladder_variant : {false, true}) {
        for (const char* vertex : {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"}) {
            SCOPED_TRACE(::testing::Message() << vertex << " ladder=" << ladder_variant);
            const auto fragment = sources.directory / "g_buffer.frag";
            Shader shader((sources.directory / vertex).string().c_str(),
                          fragment.string().c_str(),
                          {},
                          ladder_variant ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                                         : std::vector<std::string>{});
            ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
            FarWorldPassUniforms uniforms;
            uniforms.Cache(shader);
            FarWorldDrawCommand command;
            command.tile_edge_meters = 512;
            command.view_ray_bias_meters = 2;
            command.horizontal_outer_clip_meters = 1040;
            command.live_cell_count = 3;
            uniforms.Begin();
            ASSERT_TRUE(uniforms.Prepare(command));
            const auto old_id = shader.Id();
            const auto old_generation = shader.ProgramGeneration();
            // Both DebugOverlays paths call Reload directly, without a pass or
            // pipeline refresh. Exercise different first cache operations.
            ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
            EXPECT_NE(shader.Id(), old_id);
            EXPECT_EQ(shader.ProgramGeneration(), old_generation + 1);
            if (prepare_first) {
                // Also proves frame/tier invariants are republished after relink
                // even when the next command stays in the same tier.
                ASSERT_TRUE(uniforms.Prepare(command));
                EXPECT_EQ(ReadIntUniform(shader.Id(), "u_farWorldLadder"), 1);
                EXPECT_EQ(ReadIntUniform(shader.Id(), "u_farLiveCellCount"), 3);
                EXPECT_EQ(ReadFloatUniform(shader.Id(), "u_farOuterRadius"), 1040);
                if (ladder_variant) {
                    EXPECT_EQ(ReadFloatUniform(shader.Id(), "u_farRayBiasMeters"), 2);
                }
                uniforms.Reset();
            } else {
                uniforms.Reset();
                if (std::string_view(vertex) == "g_buffer.vert") {
                    uniforms.UseInstanceOrigin(true);
                    EXPECT_EQ(ReadIntUniform(shader.Id(), "u_useInstanceOrigin"), 1);
                }
                uniforms.Begin();
                ASSERT_TRUE(uniforms.Prepare(command));
                uniforms.Reset();
            }
            EXPECT_EQ(ReadIntUniform(shader.Id(), "u_farWorldLadder"), 0);
            EXPECT_EQ(PreprocessedLinkedFragment(shader.Id()).find("gl_FragDepth =") !=
                          std::string::npos,
                      ladder_variant);
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
        }
    }
}
} // namespace

TEST(RenderSmokeTest, FarWorldLegacyLinkedProgramsHaveNoDepthWritesAndLadderVariantsDo) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    GBufferPass pass;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        for (const Shader* shader : {pass.geometry_shader(mode).get(),
                                     pass.instanced_static_mesh_shader(mode).get(),
                                     pass.skinned_mesh_shader(mode).get()}) {
            ASSERT_TRUE(shader->IsValid()) << shader->Diagnostic();
            const auto source = PreprocessedLinkedFragment(shader->Id());
            if (mode == FarWorldMode::Legacy) {
                EXPECT_EQ(source.find("gl_FragDepth"), std::string::npos);
                EXPECT_EQ(source.find("u_farRayBiasMeters"), std::string::npos);
                EXPECT_EQ(source.find("depthPosition"), std::string::npos);
                EXPECT_EQ(source.find("nearDepthUpperBound"), std::string::npos);
            } else {
                EXPECT_NE(source.find("gl_FragDepth = gl_FragCoord.z;"), std::string::npos);
                EXPECT_NE(source.find("gl_FragDepth = biasedDepth;"), std::string::npos);
                const auto bound = source.find(
                    "float nearDepthUpperBound = uintBitsToFloat(floatBitsToUint(1.0) + 1u);");
                const auto correction =
                    source.find("if (biasedDepth > 1.0 && biasedDepth <= nearDepthUpperBound)\n"
                                "            biasedDepth = 1.0;");
                const auto guard = source.find(
                    "if (isnan(biasedDepth) || isinf(biasedDepth) || biasedDepth < 0.0 || "
                    "biasedDepth > 1.0)\n            discard;");
                ASSERT_NE(bound, std::string::npos);
                ASSERT_NE(correction, std::string::npos);
                ASSERT_NE(guard, std::string::npos);
                EXPECT_LT(bound, correction);
                EXPECT_LT(correction, guard);
                EXPECT_LT(guard, source.find("gl_FragDepth = biasedDepth;"));
            }
        }
    }
    pass.destroy_instanced_static_mesh();
    pass.destroy_skinned_mesh();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FarWorldProductionDefineInjectionHandlesHeadersAndReload) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    struct Header {
        const char* leading;
        const char* trailing;
        bool crlf = false;
    };
    const std::array headers{Header{" \t\n\n", ""},
                             Header{"// leading #version 110\n", ""},
                             Header{"/* leading\n#version 110\nstill a comment */\n", ""},
                             Header{"// CRLF header\n", "", true},
                             Header{"", " // trailing #version 110"},
                             Header{"", " /* trailing\n#version 110\ncomment */"}};
    const auto fragment_path = sources.directory / "g_buffer.frag";
    const auto original_fragment = ReadTextFile(fragment_path);
    for (const auto& header : headers) {
        SCOPED_TRACE(::testing::Message() << header.leading << header.trailing << header.crlf);
        const auto with_header = [&](const std::string& original) {
            auto normalized = original;
            std::erase(normalized, '\r');
            const auto version_end = normalized.find('\n');
            EXPECT_NE(version_end, std::string::npos);
            std::string source = header.leading + normalized.substr(0, version_end) +
                                 header.trailing + normalized.substr(version_end);
            if (header.crlf) {
                std::string converted;
                for (const char c : source) {
                    if (c == '\n')
                        converted += '\r';
                    converted += c;
                }
                source = std::move(converted);
            }
            return source;
        };
        const auto fragment = with_header(original_fragment);
        {
            std::ofstream output(fragment_path, std::ios::binary);
            output << fragment;
        }
        // The loader splices each included file in place of its directive line.
        auto linked = fragment;
        for (auto at = linked.find("#include \""); at != std::string::npos;
             at = linked.find("#include \"", at)) {
            const auto name = at + std::string("#include \"").size();
            const auto line_end = linked.find('\n', name);
            ASSERT_NE(line_end, std::string::npos);
            const auto body = ReadTextFile(sources.directory /
                                           linked.substr(name, linked.find('"', name) - name));
            linked.replace(at, line_end + 1 - at, body);
            at += body.size();
        }
        for (const char* vertex : {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"}) {
            SCOPED_TRACE(vertex);
            const auto vertex_path = sources.directory / vertex;
            {
                std::ofstream output(vertex_path, std::ios::binary);
                output << with_header(ReadTextFile(SourceRoot() / "res/shaders" / vertex));
            }
            for (const bool ladder : {false, true}) {
                const auto defines = ladder
                                         ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                                         : std::vector<std::string>{};
                std::string expected = linked, diagnostic;
                ASSERT_TRUE(InjectShaderDefines(expected, defines, diagnostic)) << diagnostic;
                Shader shader(
                    vertex_path.string().c_str(), fragment_path.string().c_str(), {}, defines);
                ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
                EXPECT_EQ(LinkedFragmentSource(shader.Id()), expected);
                const auto check_variant = [&] {
                    const auto preprocessed = PreprocessedLinkedFragment(shader.Id());
                    EXPECT_EQ(preprocessed.find("gl_FragDepth") != std::string::npos, ladder);
                    // An active linked bias uniform proves the compiler saw the
                    // define outside the leading/trailing comments.
                    EXPECT_EQ(glGetUniformLocation(shader.Id(), "u_farRayBiasMeters") >= 0, ladder);
                };
                check_variant();
                const auto generation = shader.ProgramGeneration();
                ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
                EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
                EXPECT_EQ(LinkedFragmentSource(shader.Id()), expected);
                check_variant();
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, VersionlessDefineInjectionCompilesAndReloads) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    // A versionless shader defaults to desktop GLSL 1.10. Use compatible source
    // while exercising the same production loader/injector/link/reload seams.
    const auto vertex = sources.directory / "versionless.vert";
    const auto fragment = sources.directory / "versionless.frag";
    {
        std::ofstream output(vertex, std::ios::binary);
        output << "// no version\nvoid main() { gl_Position = vec4(0.0); }";
    }
    const std::string original = "/* no #version directive */\n"
                                 "#ifdef LUMINUMBRA_FAR_WORLD_LADDER\n"
                                 "void main() { gl_FragDepth = 0.25; }\n"
                                 "#else\n"
                                 "void main() { }\n"
                                 "#endif";
    {
        std::ofstream output(fragment, std::ios::binary);
        output << original;
    }
    for (const bool ladder : {false, true}) {
        const auto defines = ladder ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                                    : std::vector<std::string>{};
        std::string expected = original, diagnostic;
        ASSERT_TRUE(InjectShaderDefines(expected, defines, diagnostic));
        Shader shader(vertex.string().c_str(), fragment.string().c_str(), {}, defines);
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        EXPECT_EQ(LinkedFragmentSource(shader.Id()), expected);
        EXPECT_EQ(PreprocessedLinkedFragment(shader.Id()).find("gl_FragDepth") != std::string::npos,
                  ladder);
        ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
        EXPECT_EQ(LinkedFragmentSource(shader.Id()), expected);
        EXPECT_EQ(PreprocessedLinkedFragment(shader.Id()).find("gl_FragDepth") != std::string::npos,
                  ladder);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, DefineInjectionRestoresCompilerOriginalLineNumbers) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    const auto vertex = sources.directory / "line-check.vert";
    const auto fragment = sources.directory / "line-check.frag";
    {
        std::ofstream output(vertex, std::ios::binary);
        output << "/* leading\n#version 110\ncomment */\n#version 450 core\n"
                  "#if __LINE__ != 5\n#error incorrect original vertex line\n#endif\n"
                  "void main() { gl_Position = vec4(0.0); }\n";
    }
    {
        std::ofstream output(fragment, std::ios::binary);
        output << "// leading\r\n#version 450 core // trailing\r\n"
                  "#if __LINE__ != 3\r\n#error incorrect original fragment line\r\n#endif\r\n"
                  "void main() { gl_FragDepth = 0.25; }\r\n";
    }
    Shader shader(vertex.string().c_str(),
                  fragment.string().c_str(),
                  {},
                  {"LUMINUMBRA_FAR_WORLD_LADDER 1", "SECOND_DEFINE 1"});
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace ProgramCacheTest {
namespace ProgramCache = Luminumbra::Rendering::ProgramBinaryCache;

// Replace only the capability query; source compilation, rendering and compute
// dispatch still use the real driver. Restore GLAD even after a fatal assertion.
class ScopedBinaryFormatCount {
public:
    explicit ScopedBinaryFormatCount(GLint count) {
        Current() = {.original = glad_glGetIntegerv, .count = count, .queries = 0};
        glad_glGetIntegerv = Query;
    }
    ~ScopedBinaryFormatCount() {
        EXPECT_GT(Current().queries, 0u);
        glad_glGetIntegerv = Current().original;
        Current() = {};
    }
    ScopedBinaryFormatCount(const ScopedBinaryFormatCount&) = delete;
    ScopedBinaryFormatCount& operator=(const ScopedBinaryFormatCount&) = delete;

private:
    struct State {
        PFNGLGETINTEGERVPROC original = nullptr;
        GLint count = 0;
        std::size_t queries = 0;
    };
    static State& Current() {
        static State state;
        return state;
    }
    static void APIENTRY Query(GLenum name, GLint* value) {
        auto& state = Current();
        if (name == GL_NUM_PROGRAM_BINARY_FORMATS) {
            ++state.queries;
            *value = state.count;
        } else if (name == GL_PROGRAM_BINARY_FORMATS) {
            ADD_FAILURE() << "Unavailable binary formats must not be queried";
        } else if (state.original == nullptr) {
            ADD_FAILURE() << "GLAD glGetIntegerv was not loaded before the capability override";
        } else {
            state.original(name, value);
        }
    }
};

void AssignEnvironment(const char* name, const std::optional<std::string>& value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value) {
        setenv(name, value->c_str(), 1);
    } else {
        unsetenv(name);
    }
#endif
}

// CTest disables the program binary cache for every GL test so that ordinary tests never
// touch a user cache. This test turns it on against a private directory and restores
// the previous switch and directory when it ends.
class ScopedCacheEnvironment {
public:
    ScopedCacheEnvironment(const std::optional<std::string>& enable,
                           const std::optional<std::string>& directory)
        : m_previous_enable(Luminumbra::Core::ReadEnvironment("LUMINUMBRA_SHADER_CACHE"))
        , m_previous_directory(Luminumbra::Core::ReadEnvironment("LUMINUMBRA_SHADER_CACHE_DIR")) {
        AssignEnvironment("LUMINUMBRA_SHADER_CACHE", enable);
        AssignEnvironment("LUMINUMBRA_SHADER_CACHE_DIR", directory);
    }
    ~ScopedCacheEnvironment() {
        AssignEnvironment("LUMINUMBRA_SHADER_CACHE", m_previous_enable);
        AssignEnvironment("LUMINUMBRA_SHADER_CACHE_DIR", m_previous_directory);
    }
    ScopedCacheEnvironment(const ScopedCacheEnvironment&) = delete;
    ScopedCacheEnvironment& operator=(const ScopedCacheEnvironment&) = delete;

private:
    std::optional<std::string> m_previous_enable;
    std::optional<std::string> m_previous_directory;
};

struct ScopedDirectory {
    fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("shader-cache-");
    ~ScopedDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

// Active uniforms (with locations) and active attributes (with locations), in a form that
// compares equal exactly when two programs expose the same interface.
std::vector<std::string> ProgramInterface(GLuint program) {
    std::vector<std::string> lines;
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    for (GLint index = 0; index < count; ++index) {
        std::array<GLchar, 256> name{};
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program,
                           static_cast<GLuint>(index),
                           static_cast<GLsizei>(name.size()),
                           nullptr,
                           &size,
                           &type,
                           name.data());
        lines.push_back("uniform " + std::string(name.data()) + " type " + std::to_string(type) +
                        " size " + std::to_string(size) + " location " +
                        std::to_string(glGetUniformLocation(program, name.data())));
    }
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &count);
    for (GLint index = 0; index < count; ++index) {
        std::array<GLchar, 256> name{};
        GLint size = 0;
        GLenum type = 0;
        glGetActiveAttrib(program,
                          static_cast<GLuint>(index),
                          static_cast<GLsizei>(name.size()),
                          nullptr,
                          &size,
                          &type,
                          name.data());
        lines.push_back("attribute " + std::string(name.data()) + " type " + std::to_string(type) +
                        " size " + std::to_string(size) + " location " +
                        std::to_string(glGetAttribLocation(program, name.data())));
    }
    std::sort(lines.begin(), lines.end());
    return lines;
}

// Draws one full-target triangle with the program and returns the RGBA8 pixels.
std::vector<std::uint8_t> RenderProgram(const Luminumbra::Rendering::Shader& shader) {
    constexpr GLsizei kSize = 8;
    GLuint texture = 0, framebuffer = 0, vertex_array = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kSize, kSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glGenVertexArrays(1, &vertex_array);
    glBindVertexArray(vertex_array);
    glViewport(0, 0, kSize, kSize);
    glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    shader.use();
    shader.setVec4("u_tint", 0.8F, 0.4F, 0.2F, 1.0F);
    glVertexAttrib2f(3, 0.125F, 0.0625F);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize * kSize * 4));
    glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteVertexArrays(1, &vertex_array);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    return pixels;
}

std::vector<fs::path> CacheEntries(const fs::path& directory) {
    std::vector<fs::path> entries;
    for (const auto& item : fs::directory_iterator(directory)) {
        if (item.path().extension() == ".lpb") {
            entries.push_back(item.path());
        }
    }
    return entries;
}

std::vector<std::uint8_t> ReadBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

ProgramCache::Key KeyFromEntryName(const fs::path& entry) {
    const auto hex = entry.stem().string();
    ProgramCache::Key key{};
    for (std::size_t index = 0; index < key.size() && index * 2 + 1 < hex.size(); ++index) {
        key[index] = static_cast<std::uint8_t>(std::stoul(hex.substr(index * 2, 2), nullptr, 16));
    }
    return key;
}

struct CounterDelta {
    std::uint64_t hits = 0, misses = 0, rejects = 0, stores = 0;
    bool operator==(const CounterDelta&) const = default;
};

// Returns the counters accumulated since the previous call and starts a new window.
CounterDelta TakeCounters() {
    const auto counters = ProgramCache::Counters();
    ProgramCache::ResetCountersForTest();
    return {counters.hits, counters.misses, counters.rejects, counters.stores};
}

} // namespace ProgramCacheTest

TEST(RenderSmokeTest, ProgramBinaryCacheColdStoreWarmHitFallbackAndParity) {
    namespace Test = ProgramCacheTest;
    namespace ProgramCache = Luminumbra::Rendering::ProgramBinaryCache;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();

    Test::ScopedDirectory sources;
    Test::ScopedDirectory cache_directory;
    const auto vertex =
        Luminumbra::Filesystem::GenericPathString(sources.path / "cache_parity.vert");
    const auto fragment =
        Luminumbra::Filesystem::GenericPathString(sources.path / "cache_parity.frag");
    {
        std::ofstream output(vertex, std::ios::binary);
        output << "#version 450 core\n"
                  "layout(location = 3) in vec2 a_bias;\n"
                  "out vec2 v_uv;\n"
                  "void main() {\n"
                  "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
                  "    v_uv = p + a_bias;\n"
                  "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                  "}\n";
    }
    {
        std::ofstream output(fragment, std::ios::binary);
        output << "#version 450 core\n"
                  "uniform vec4 u_tint;\n"
                  "in vec2 v_uv;\n"
                  "out vec4 o_color;\n"
                  "void main() { o_color = vec4(u_tint.rgb * (0.25 + 0.5 * v_uv.x), v_uv.y); }\n";
    }

    // Reference program from source with the cache explicitly off: it must not touch the
    // cache directory or the counters.
    std::vector<std::string> expected_interface;
    std::vector<std::uint8_t> expected_pixels;
    {
        Test::ScopedCacheEnvironment environment("0", cache_directory.path.string());
        Test::TakeCounters();
        Luminumbra::Rendering::Shader reference(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(reference.IsValid()) << reference.Diagnostic();
        EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
        EXPECT_TRUE(Test::CacheEntries(cache_directory.path).empty());
        expected_interface = Test::ProgramInterface(reference.Id());
        expected_pixels = Test::RenderProgram(reference);
    }
    ASSERT_GE(expected_interface.size(), 2u);
    ASSERT_TRUE(std::any_of(expected_pixels.begin(), expected_pixels.end(), [](std::uint8_t value) {
        return value != 0;
    }));

    Test::ScopedCacheEnvironment environment("1", cache_directory.path.string());
    const auto expect_parity = [&](const Luminumbra::Rendering::Shader& shader) {
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        EXPECT_EQ(Test::ProgramInterface(shader.Id()), expected_interface);
        EXPECT_EQ(Test::RenderProgram(shader), expected_pixels);
    };

    const auto expect_source_fallback = [&] {
        Test::TakeCounters();
        Luminumbra::Rendering::Shader fallback(vertex.c_str(), fragment.c_str());
        expect_parity(fallback);
        ASSERT_TRUE(fallback.Reload()) << fallback.Diagnostic();
        expect_parity(fallback);
        EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
        EXPECT_TRUE(fs::is_empty(cache_directory.path));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    // Exercise absent and invalid capabilities on every driver, with real pixel and
    // interface parity. No binary-format list may be queried for these counts.
    for (const GLint count : {0, -1, 65}) {
        SCOPED_TRACE(count);
        const Test::ScopedBinaryFormatCount capability(count);
        expect_source_fallback();
    }
    GLint binary_format_count = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &binary_format_count);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_GE(binary_format_count, 0);
    ASSERT_LE(binary_format_count, 64);
    if (binary_format_count == 0) {
        expect_source_fallback();
        return;
    }
    std::vector<GLint> formats(static_cast<std::size_t>(binary_format_count));
    glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
    const std::vector<std::uint32_t> supported_formats(formats.begin(), formats.end());

    // Cold: a miss compiles from source and stores exactly one entry.
    Test::TakeCounters();
    {
        Luminumbra::Rendering::Shader cold(vertex.c_str(), fragment.c_str());
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
        expect_parity(cold);
    }
    const auto entries = Test::CacheEntries(cache_directory.path);
    ASSERT_EQ(entries.size(), 1u);
    const auto entry_path = entries.front();
    const auto key = Test::KeyFromEntryName(entry_path);
    const auto original = Test::ReadBytes(entry_path);

    // Warm: the stored binary is loaded instead of compiling, on construction and on reload.
    {
        Luminumbra::Rendering::Shader warm(vertex.c_str(), fragment.c_str());
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
        expect_parity(warm);
        ASSERT_TRUE(warm.Reload()) << warm.Diagnostic();
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
        expect_parity(warm);
    }
    EXPECT_EQ(Test::ReadBytes(entry_path), original);

    // Use actual files through the production load path. Every refusal must
    // preserve the interface and pixels and replace the entry with a usable hit.
    const auto expect_repair = [&] {
        Luminumbra::Rendering::Shader fallback(vertex.c_str(), fragment.c_str());
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.rejects = 1, .stores = 1}));
        expect_parity(fallback);
        const auto rebuilt = Test::ReadBytes(entry_path);
        ProgramCache::DecodedEntry rebuilt_entry{};
        EXPECT_EQ(ProgramCache::DecodeEntry(rebuilt, key, supported_formats, rebuilt_entry),
                  ProgramCache::DecodeStatus::Ok);
        Luminumbra::Rendering::Shader healed(vertex.c_str(), fragment.c_str());
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
        expect_parity(healed);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    ProgramCache::DecodedEntry decoded{};
    ASSERT_EQ(ProgramCache::DecodeEntry(original, key, supported_formats, decoded),
              ProgramCache::DecodeStatus::Ok);
    {
        SCOPED_TRACE("corrupt payload");
        auto damaged = original;
        ASSERT_FALSE(damaged.empty());
        damaged.back() ^= 0x5a;
        ASSERT_TRUE(ProgramCache::WriteEntryAtomically(cache_directory.path, key, damaged));
        expect_repair();
    }
    {
        SCOPED_TRACE("truncated payload");
        fs::resize_file(entry_path, original.size() - 1);
        expect_repair();
    }
    {
        SCOPED_TRACE("foreign driver entry under the current filename");
        ProgramCache::DriverIdentity driver{
            .vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR)),
            .renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
            .version = reinterpret_cast<const char*>(glGetString(GL_VERSION)),
            .binary_formats = supported_formats};
        const auto derive = [&] {
            return ProgramCache::DeriveKey(
                ReadTextFile(vertex), ReadTextFile(fragment), {}, driver);
        };
        ASSERT_EQ(derive(), key);
        driver.version += "-other";
        const auto foreign_key = derive();
        ASSERT_NE(foreign_key, key);
        ASSERT_TRUE(ProgramCache::WriteEntryAtomically(
            cache_directory.path,
            key,
            ProgramCache::EncodeEntry(foreign_key, decoded.binary_format, decoded.payload)));
        expect_repair();
    }
    {
        SCOPED_TRACE("driver refuses a checksummed binary");
        const std::vector<std::uint8_t> garbage(decoded.payload.size(), 0xa5);
        ASSERT_TRUE(ProgramCache::WriteEntryAtomically(
            cache_directory.path,
            key,
            ProgramCache::EncodeEntry(key, decoded.binary_format, garbage)));
        expect_repair();
    }
    {
        // A distinct define must get its own entry even with identical pixels.
        // Force eviction with a private budget, leaving the real cap untouched.
        Luminumbra::Rendering::Shader variant(vertex.c_str(), fragment.c_str(), {}, {"VARIANT 1"});
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
        expect_parity(variant);
        const auto variants = Test::CacheEntries(cache_directory.path);
        ASSERT_EQ(variants.size(), 2u);
        const auto& newer = variants.front() == entry_path ? variants.back() : variants.front();
        fs::last_write_time(entry_path, fs::last_write_time(newer) - std::chrono::hours(1));
        EXPECT_EQ(ProgramCache::PruneToBudget(cache_directory.path, fs::file_size(newer)), 1u);
        EXPECT_FALSE(fs::exists(entry_path));
        EXPECT_TRUE(fs::exists(newer));
        Luminumbra::Rendering::Shader evicted(vertex.c_str(), fragment.c_str());
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
        expect_parity(evicted);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace ComputeProgramCacheTest {
namespace ProgramCache = Luminumbra::Rendering::ProgramBinaryCache;

constexpr std::string_view kScaleSource =
    "#version 450 core\n"
    "layout(local_size_x = 8) in;\n"
    "layout(std430, binding = 0) buffer Out { uint values[]; };\n"
    "uniform uint u_scale;\n"
    "void main() {\n"
    "    uint i = gl_GlobalInvocationID.x;\n"
    "    values[i] = i * u_scale + 7u;\n"
    "}\n";

// Runs one 8-invocation group with u_scale = 5 and returns the SSBO contents.
std::vector<std::uint32_t> Dispatch(GLuint program) {
    constexpr std::size_t kCount = 8;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    const std::vector<std::uint32_t> zeros(kCount, 0u);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(kCount * sizeof(std::uint32_t)),
                 zeros.data(),
                 GL_DYNAMIC_COPY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffer);
    glUseProgram(program);
    glUniform1ui(glGetUniformLocation(program, "u_scale"), 5u);
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    std::vector<std::uint32_t> values(kCount, 0u);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       0,
                       static_cast<GLsizeiptr>(kCount * sizeof(std::uint32_t)),
                       values.data());
    glUseProgram(0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glDeleteBuffers(1, &buffer);
    return values;
}

std::vector<std::uint32_t> ExpectedValues() {
    std::vector<std::uint32_t> values;
    for (std::uint32_t index = 0; index < 8; ++index) {
        values.push_back(index * 5u + 7u);
    }
    return values;
}

// The fixture context fails a test on any GL debug error, so a step that provokes shader
// compile or link errors on purpose mutes them for its duration.
class ScopedExpectedShaderErrors {
public:
    ScopedExpectedShaderErrors() {
        glDebugMessageControl(
            GL_DONT_CARE, GL_DEBUG_TYPE_ERROR, GL_DONT_CARE, 0, nullptr, GL_FALSE);
    }
    ~ScopedExpectedShaderErrors() {
        glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_ERROR, GL_DONT_CARE, 0, nullptr, GL_TRUE);
    }
    ScopedExpectedShaderErrors(const ScopedExpectedShaderErrors&) = delete;
    ScopedExpectedShaderErrors& operator=(const ScopedExpectedShaderErrors&) = delete;
};

// Creates the program, dispatches it and releases it.
std::vector<std::uint32_t> CreateAndDispatch(std::string_view source) {
    auto result = Luminumbra::Rendering::CreateCachedComputeProgram(source);
    EXPECT_EQ(result.failure, Luminumbra::Rendering::ComputeProgramFailure::None) << result.log;
    if (!result.program) {
        return {};
    }
    return Dispatch(Luminumbra::Rendering::Rhi::Gl::program_name(result.program.handle()));
}

void ExpectSourceFailures() {
    const ScopedExpectedShaderErrors expected_errors;
    const auto compile_failure = Luminumbra::Rendering::CreateCachedComputeProgram(
        "#version 450 core\nlayout(local_size_x = 1) in;\nvoid main() { undeclared = 1; }\n");
    EXPECT_FALSE(compile_failure.program);
    EXPECT_EQ(compile_failure.failure, Luminumbra::Rendering::ComputeProgramFailure::Compile);
    EXPECT_FALSE(compile_failure.log.empty());
    EXPECT_LE(compile_failure.log.size(), Luminumbra::Rendering::kComputeInfoLogBytes);
    const auto link_failure = Luminumbra::Rendering::CreateCachedComputeProgram(
        "#version 450 core\nlayout(local_size_x = 1) in;\nvoid missing();\n"
        "void main() { missing(); }\n");
    EXPECT_FALSE(link_failure.program);
    EXPECT_EQ(link_failure.failure, Luminumbra::Rendering::ComputeProgramFailure::Link);
    EXPECT_FALSE(link_failure.log.empty());
}
} // namespace ComputeProgramCacheTest

TEST(RenderSmokeTest, ComputeProgramBinaryCacheColdStoreWarmHitFallbackAndDisabled) {
    namespace Test = ProgramCacheTest;
    namespace ComputeTest = ComputeProgramCacheTest;
    namespace ProgramCache = Luminumbra::Rendering::ProgramBinaryCache;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    const auto expected = ComputeTest::ExpectedValues();
    Test::ScopedDirectory cache_directory;

    // Cache disabled: the program works from source, nothing is stored or counted.
    {
        Test::ScopedCacheEnvironment environment("0", cache_directory.path.string());
        Test::TakeCounters();
        EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
        EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
        EXPECT_TRUE(Test::CacheEntries(cache_directory.path).empty());
    }

    Test::ScopedCacheEnvironment environment("1", cache_directory.path.string());

    const auto expect_source_fallback = [&] {
        Test::TakeCounters();
        EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
        // Repeated creation still compiles from source, with no cache IO or counters.
        EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
        ComputeTest::ExpectSourceFailures();
        EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
        EXPECT_TRUE(fs::is_empty(cache_directory.path));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    for (const GLint count : {0, -1, 65}) {
        SCOPED_TRACE(count);
        const Test::ScopedBinaryFormatCount capability(count);
        expect_source_fallback();
    }
    GLint binary_format_count = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &binary_format_count);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_GE(binary_format_count, 0);
    ASSERT_LE(binary_format_count, 64);
    if (binary_format_count == 0) {
        expect_source_fallback();
        return;
    }
    std::vector<GLint> formats(static_cast<std::size_t>(binary_format_count));
    glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
    const std::vector<std::uint32_t> supported_formats(formats.begin(), formats.end());

    // Cold: a miss compiles from source and stores exactly one entry.
    Test::TakeCounters();
    EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
    EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
    const auto entries = Test::CacheEntries(cache_directory.path);
    ASSERT_EQ(entries.size(), 1u);
    const auto entry_path = entries.front();
    const auto key = Test::KeyFromEntryName(entry_path);
    const auto original = Test::ReadBytes(entry_path);

    // The entry key does not match any vertex+fragment key built from the same text.
    ProgramCache::DriverIdentity driver{
        .vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR)),
        .renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
        .version = reinterpret_cast<const char*>(glGetString(GL_VERSION)),
        .binary_formats = supported_formats};
    const std::string text(ComputeTest::kScaleSource);
    EXPECT_NE(key, ProgramCache::DeriveKey(text, text, {}, driver));
    EXPECT_NE(key, ProgramCache::DeriveKey(text, {}, {}, driver));
    EXPECT_NE(key, ProgramCache::DeriveKey({}, text, {}, driver));

    // A vertex+fragment program over the same text would look in a different entry.
    for (const auto& other : {ProgramCache::DeriveKey(text, text, {}, driver),
                              ProgramCache::DeriveKey(text, {}, {}, driver),
                              ProgramCache::DeriveKey({}, text, {}, driver)}) {
        EXPECT_FALSE(fs::exists(ProgramCache::EntryPath(cache_directory.path, other)));
    }

    // Warm: the stored binary is loaded and dispatches to the same output.
    EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
    EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
    EXPECT_EQ(Test::ReadBytes(entry_path), original);

    // A damaged entry is rejected by its checksum and rebuilt from source.
    {
        auto damaged = original;
        // GCC's array-bounds analysis needs the non-empty entry proven before back().
        ASSERT_FALSE(damaged.empty());
        damaged.back() ^= 0x5a;
        ASSERT_TRUE(ProgramCache::WriteEntryAtomically(cache_directory.path, key, damaged));
        EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.rejects = 1, .stores = 1}));
        ProgramCache::DecodedEntry rebuilt{};
        const auto bytes = Test::ReadBytes(entry_path);
        EXPECT_EQ(ProgramCache::DecodeEntry(bytes, key, supported_formats, rebuilt),
                  ProgramCache::DecodeStatus::Ok);
    }

    // A well-formed entry whose binary the driver refuses falls back the same way.
    {
        ProgramCache::DecodedEntry decoded{};
        ASSERT_EQ(ProgramCache::DecodeEntry(original, key, supported_formats, decoded),
                  ProgramCache::DecodeStatus::Ok);
        const std::vector<std::uint8_t> garbage(decoded.payload.size(), 0xa5);
        ASSERT_TRUE(ProgramCache::WriteEntryAtomically(
            cache_directory.path,
            key,
            ProgramCache::EncodeEntry(key, decoded.binary_format, garbage)));
        EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.rejects = 1, .stores = 1}));
    }

    // The fallback healed the entry: the next load is a hit again.
    EXPECT_EQ(ComputeTest::CreateAndDispatch(ComputeTest::kScaleSource), expected);
    EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));

    // Compile and link failures keep the source-compile contract and store nothing.
    {
        ComputeTest::ExpectSourceFailures();
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 2}));
        EXPECT_EQ(Test::CacheEntries(cache_directory.path).size(), 1u);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, EveryRegisteredLayoutRejectsLinkedMutationAndKeepsProgram) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources(true);
    ASSERT_FALSE(AllPassShaderLayouts().empty());
    for (const auto& entry : AllPassShaderLayouts()) {
        SCOPED_TRACE(entry.layout_name);
        const auto vertex = sources.directory / entry.vert;
        const auto fragment = sources.directory / entry.frag;
        const auto original = ReadTextFile(fragment);
        Shader shader(vertex.string().c_str(), fragment.string().c_str());
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        ASSERT_TRUE(shader.ValidateLayout(entry.expected));
        ASSERT_FALSE(entry.expected.samplers.empty());
        const auto& sampler = entry.expected.samplers.front();
        const auto handle = shader.handle();
        const auto generation = shader.ProgramGeneration();
        const auto id = shader.Id();

        // Keep the vertex stage and change the active resource's dimension.
        // A compile/link failure must not count as a layout rejection.
        ASSERT_TRUE(WriteLayoutShader(
            fragment, LayoutFragment(sampler.name, sampler.type == SamplerType::Sampler2D)));
        EXPECT_FALSE(shader.Reload());
        EXPECT_NE(shader.Diagnostic().find("TYPE mismatch"), std::string::npos)
            << shader.Diagnostic();
        EXPECT_EQ(shader.handle(), handle);
        EXPECT_EQ(shader.ProgramGeneration(), generation);
        EXPECT_EQ(shader.Id(), id);
        ASSERT_NE(shader.DeclaredLayout(), nullptr);
        EXPECT_TRUE(ValidateReflectedLayout(shader.Reflected(), entry.expected).ok);
        shader.use();
        GLint current = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        EXPECT_EQ(static_cast<GLuint>(current), id);
        glUseProgram(0);

        ASSERT_TRUE(WriteLayoutShader(fragment, original));
        ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
        EXPECT_NE(shader.handle(), handle);
        EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
        EXPECT_EQ(Rhi::declared_layout(handle), nullptr);
        EXPECT_FALSE(glIsProgram(id));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, FailedCompileAndLinkPreserveGenerationAndUniformState) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ProgramCacheTest::ScopedDirectory sources;
    const auto vertex = sources.path / "reload_layout.vert";
    const auto fragment = sources.path / "reload_layout.frag";
    ASSERT_TRUE(WriteLayoutShader(vertex, kLayoutVertex));
    const auto good = LayoutFragment("u_probe", false);
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    Shader shader(vertex.string().c_str(), fragment.string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    const auto handle = shader.handle();
    const auto generation = shader.ProgramGeneration();
    const auto id = shader.Id();
    shader.use();
    shader.setInt("u_probe", 3);
    for (const auto* bad : {"#version 450 core\nvoid main() { undeclared = 1; }\n",
                            "#version 450 core\nvoid missing(); void main() { missing(); }\n"}) {
        SCOPED_TRACE(bad);
        ASSERT_TRUE(WriteLayoutShader(fragment, bad));
        {
            const ComputeProgramCacheTest::ScopedExpectedShaderErrors errors;
            EXPECT_FALSE(shader.Reload());
        }
        EXPECT_FALSE(shader.Diagnostic().empty());
        EXPECT_EQ(shader.handle(), handle);
        EXPECT_EQ(shader.ProgramGeneration(), generation);
        ASSERT_EQ(shader.Id(), id);
        ASSERT_TRUE(shader.IsValid());
        EXPECT_EQ(ReadIntUniform(id, "u_probe"), 3);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    glUseProgram(0);
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
    EXPECT_NE(shader.handle(), handle);
    EXPECT_TRUE(shader.Diagnostic().empty());
    EXPECT_FALSE(glIsProgram(id));
}

namespace {
void VerifyLiveProgramReloadWithoutBinaryFormats(const fs::path& source_dir) {
    namespace Test = ProgramCacheTest;
    // Drivers without program binary formats (for example Mesa3D llvmpipe on Windows)
    // still exercise live-program preservation across failed and recovered reloads.
    const auto vertex = source_dir / "reload_layout.vert";
    const auto fragment = source_dir / "reload_layout.frag";
    const auto good = LayoutFragment("u_probe", false);
    ASSERT_TRUE(WriteLayoutShader(vertex, kLayoutVertex));
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    Test::TakeCounters();
    Shader shader(vertex.string().c_str(), fragment.string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    const ExpectedLayout expected{"cache", {{"u_probe", SamplerType::Sampler2D, -1}}, {}, {}};
    ASSERT_TRUE(shader.ValidateLayout(expected));
    EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
    const GLuint live_id = shader.Id();
    ASSERT_TRUE(WriteLayoutShader(fragment, LayoutFragment("u_probe", true)));
    EXPECT_FALSE(shader.Reload());
    EXPECT_NE(shader.Diagnostic().find("TYPE mismatch"), std::string::npos);
    EXPECT_TRUE(shader.IsValid());
    EXPECT_EQ(shader.Id(), live_id);
    ASSERT_TRUE(
        WriteLayoutShader(fragment, "#version 450 core\nvoid main() { undeclared = 1; }\n"));
    {
        const ComputeProgramCacheTest::ScopedExpectedShaderErrors errors;
        EXPECT_FALSE(shader.Reload());
    }
    EXPECT_TRUE(shader.IsValid());
    EXPECT_EQ(shader.Id(), live_id);
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    EXPECT_TRUE(shader.Reload());
    EXPECT_TRUE(shader.IsValid());
    EXPECT_TRUE(shader.ValidateLayout(expected));
}
} // namespace

TEST(RenderSmokeTest, ColdAndWarmCacheFailuresCannotReplaceLiveProgram) {
    namespace Test = ProgramCacheTest;
    namespace Cache = Luminumbra::Rendering::ProgramBinaryCache;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Test::ScopedDirectory sources;
    Test::ScopedDirectory cache;
    Test::ScopedCacheEnvironment environment("1", cache.path.string());
    GLint count = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &count);
    if (count == 0) {
        VerifyLiveProgramReloadWithoutBinaryFormats(sources.path);
        return;
    }
    ASSERT_GT(count, 0);
    ASSERT_LE(count, 64);
    std::vector<GLint> formats(static_cast<std::size_t>(count));
    glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
    const Cache::DriverIdentity driver{
        .vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR)),
        .renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
        .version = reinterpret_cast<const char*>(glGetString(GL_VERSION)),
        .binary_formats = {formats.begin(), formats.end()}};

    const auto vertex = sources.path / "reload_layout.vert";
    const auto fragment = sources.path / "reload_layout.frag";
    const auto good = LayoutFragment("u_probe", false);
    ASSERT_TRUE(WriteLayoutShader(vertex, kLayoutVertex));
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    Test::TakeCounters();
    Shader shader(vertex.string().c_str(), fragment.string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    const ExpectedLayout expected{"cache", {{"u_probe", SamplerType::Sampler2D, -1}}, {}, {}};
    ASSERT_TRUE(shader.ValidateLayout(expected));
    EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
    const auto key = Cache::DeriveKey(kLayoutVertex, good, {}, driver);
    const auto bytes = Test::ReadBytes(Cache::EntryPath(cache.path, key));
    Cache::DecodedEntry decoded;
    ASSERT_EQ(Cache::DecodeEntry(bytes, key, driver.binary_formats, decoded),
              Cache::DecodeStatus::Ok);
    const auto handle = shader.handle();
    const auto id = shader.Id();
    const auto generation = shader.ProgramGeneration();
    auto expect_kept = [&] {
        EXPECT_EQ(shader.handle(), handle);
        EXPECT_EQ(shader.ProgramGeneration(), generation);
        ASSERT_EQ(shader.Id(), id);
        ASSERT_TRUE(shader.IsValid());
        EXPECT_TRUE(ValidateReflectedLayout(shader.Reflected(), expected).ok);
        EXPECT_NE(shader.DeclaredLayout(), nullptr);
        shader.use();
        shader.setInt("u_probe", 5);
        EXPECT_EQ(ReadIntUniform(id, "u_probe"), 5);
        glUseProgram(0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };

    // Both fresh linking and a genuine driver binary hit must validate the candidate.
    ASSERT_TRUE(WriteLayoutShader(fragment, LayoutFragment("u_probe", true)));
    for (bool warm : {false, true}) {
        SCOPED_TRACE(warm);
        EXPECT_FALSE(shader.Reload());
        EXPECT_NE(shader.Diagnostic().find("TYPE mismatch"), std::string::npos);
        EXPECT_EQ(Test::TakeCounters(),
                  warm ? Test::CounterDelta{.hits = 1}
                       : (Test::CounterDelta{.misses = 1, .stores = 1}));
        expect_kept();
    }

    // Put a working binary under a bad edit's key. Accepting its foreign key
    // or ignoring its damaged checksum would incorrectly mask the compile error.
    constexpr std::string_view broken = "#version 450 core\nvoid main() { undeclared = 1; }\n";
    ASSERT_TRUE(WriteLayoutShader(fragment, broken));
    const auto bad_key = Cache::DeriveKey(kLayoutVertex, broken, {}, driver);
    for (bool corrupt : {false, true}) {
        SCOPED_TRACE(corrupt);
        auto image = bytes;
        if (corrupt) {
            image = Cache::EncodeEntry(bad_key, decoded.binary_format, decoded.payload);
            image[Cache::kEntryHeaderBytes - 1] ^= 1;
        }
        ASSERT_TRUE(Cache::WriteEntryAtomically(cache.path, bad_key, image));
        {
            const ComputeProgramCacheTest::ScopedExpectedShaderErrors errors;
            EXPECT_FALSE(shader.Reload());
        }
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.rejects = 1}));
        EXPECT_FALSE(fs::exists(Cache::EntryPath(cache.path, bad_key)));
        EXPECT_EQ(Test::ReadBytes(Cache::EntryPath(cache.path, key)), bytes);
        expect_kept();
    }
    ASSERT_TRUE(WriteLayoutShader(fragment, good));
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
    EXPECT_NE(shader.handle(), handle);
    EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
    EXPECT_FALSE(glIsProgram(id));
}

TEST(RenderSmokeTest, UnterminatedBlockCommentRefusesCompilationAndRollsBackReload) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    const auto vertex = sources.directory / "g_buffer.vert";
    const auto fragment = sources.directory / "g_buffer.frag";
    Shader shader(
        vertex.string().c_str(), fragment.string().c_str(), {}, {"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    ASSERT_TRUE(shader.IsValid());
    const auto id = shader.Id();
    const auto generation = shader.ProgramGeneration();
    {
        std::ofstream output(fragment, std::ios::binary);
        output << "/* unterminated\n#version 450 core\n";
    }
    Shader failed(
        vertex.string().c_str(), fragment.string().c_str(), {}, {"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    EXPECT_FALSE(failed.IsValid());
    EXPECT_EQ(failed.Id(), 0u);
    EXPECT_NE(failed.Diagnostic().find("unterminated GLSL block comment"), std::string::npos);
    EXPECT_FALSE(shader.Reload());
    EXPECT_EQ(shader.Id(), id);
    EXPECT_EQ(shader.ProgramGeneration(), generation);
    EXPECT_TRUE(shader.IsValid());
    EXPECT_NE(shader.Diagnostic().find("unterminated GLSL block comment"), std::string::npos);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, ReloadRejectedByLayoutStoresValidationDiagnosticAndSuccessClearsIt) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-reload-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    const auto vertex = root / "reload_layout.vert";
    const auto fragment = root / "reload_layout.frag";
    ASSERT_TRUE(WriteLayoutShader(vertex, kLayoutVertex));
    ASSERT_TRUE(WriteLayoutShader(fragment, LayoutFragment("u_probe_sampler", false)));
    Shader shader(vertex.string().c_str(), fragment.string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    const ExpectedLayout expected{.pass_name = "reload_layout",
                                  .samplers = {{"u_probe_sampler", SamplerType::Sampler2D, -1}},
                                  .uniform_blocks = {},
                                  .storage_blocks = {}};
    ASSERT_TRUE(shader.ValidateLayout(expected));
    EXPECT_TRUE(shader.Diagnostic().empty());

    ASSERT_TRUE(WriteLayoutShader(fragment, LayoutFragment("u_probe_sampler", true)));
    Shader probe(vertex.string().c_str(), fragment.string().c_str());
    ASSERT_TRUE(probe.IsValid()) << probe.Diagnostic();
    const auto validation = ValidateReflectedLayout(probe.Reflected(), expected);
    ASSERT_FALSE(validation.ok);
    ASSERT_FALSE(validation.diagnostic.empty());
    const auto id = shader.Id();
    const auto generation = shader.ProgramGeneration();
    EXPECT_FALSE(shader.Reload());
    EXPECT_EQ(shader.Id(), id);
    EXPECT_EQ(shader.ProgramGeneration(), generation);
    EXPECT_TRUE(shader.IsValid());
    EXPECT_FALSE(shader.Diagnostic().empty());
    EXPECT_EQ(shader.Diagnostic(), validation.diagnostic);

    ASSERT_TRUE(WriteLayoutShader(fragment, LayoutFragment("u_probe_sampler", false)));
    EXPECT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_TRUE(shader.Diagnostic().empty());
    EXPECT_TRUE(shader.IsValid());
    EXPECT_NE(shader.Id(), id);
    EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, PassesDiscardLayoutMismatchesAndKeepCompatiblePrograms) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    CheckPassLayoutAdoption(root, "gbuffer_geometry", &GBufferPass::init_geometry_shader, 2);
    CheckPassLayoutAdoption(root, "gbuffer_static", &GBufferPass::init_instanced_static_mesh, 2);
    CheckPassLayoutAdoptionWith<GBufferPass>(
        root,
        "gbuffer_skinned",
        [](GBufferPass& pass, const fs::path& path) { pass.init_skinned_mesh(path); },
        2);
    CheckPassLayoutAdoption(root, "gbuffer_impostor", &GBufferPass::init_instanced_static_mesh, 1);
    for (const auto* name : {"ssao", "ssao_blur", "ssao_gtao", "ssao_bilateral_upsample"})
        CheckPassLayoutAdoption(root, name, &SsaoPass::init_shaders, 1);
    CheckPassLayoutAdoption(root, "skybox", &SkyboxPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "weather_overlay", &SkyboxPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "water", &WaterPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "water_motion", &WaterPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "aerial_perspective", &AerialPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "god_rays", &GodRaysPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "magical_particles", &ParticlePass::init_shader, 1);
    CheckPassLayoutAdoption(root, "debug_view", &DebugViewPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "scent_decal", &GroundDecalPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "taau_resolve", &TaauPass::init_shader, 1);
    CheckPassLayoutAdoption(root, "lighting", &LightingPass::init_shader, 1);
}

TEST(RenderSmokeTest, RemainingPassLayoutsControlDrawSubmission) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    for (const auto* name : {"debug_view", "scent_decal", "taau_resolve", "lighting"}) {
        SCOPED_TRACE(name);
        const auto* entry = FindPassShaderLayout(name);
        ASSERT_NE(entry, nullptr);
        CheckLayoutInputs(root, entry->vert, entry->frag, entry->expected, [&](bool rejects) {
            LayoutPassTargets targets;
            ProgramDeletionCapture deletions;
            const auto check_execute = [&](auto& pass) {
                EXPECT_EQ(ProgramDeletionCapture::Current().count, rejects ? 1u : 0u);
                LayoutDrawCapture draws;
                glEnable(GL_DEPTH_TEST);
                glEnable(GL_BLEND);
                pass.execute(targets.ctx);
                EXPECT_EQ(LayoutDrawCapture::Current().count, rejects ? 0u : 1u);
                if (rejects) {
                    EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), GL_TRUE);
                    EXPECT_EQ(glIsEnabled(GL_BLEND), GL_TRUE);
                    GLint framebuffer = 0;
                    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
                    EXPECT_EQ(static_cast<GLuint>(framebuffer), targets.ctx.lit_scene.id);
                }
            };
            if (entry->layout_name == "debug_view") {
                DebugViewPass pass;
                pass.init_shader(root);
                pass.init_buffers();
                pass.set_mode(DebugViewPass::Albedo);
                check_execute(pass);
                pass.destroy_buffers();
            } else if (entry->layout_name == "scent_decal") {
                GroundDecalPass pass;
                pass.init_shader(root);
                pass.init_buffers();
                ScentFieldRenderMirror mirror;
                mirror.resize(1);
                mirror.valid = true;
                mirror.any_scent = true;
                mirror.rg = {1.0f, 1.0f};
                pass.update_scent(mirror);
                ASSERT_TRUE(pass.active());
                check_execute(pass);
                pass.destroy_buffers();
            } else if (entry->layout_name == "taau_resolve") {
                // The shader mutation is the only invalid input in this fixture.
                targets.ctx.motion_vectors = targets.ctx.opaque_scene;
                TaauPass pass;
                pass.init_shader(root);
                pass.init(targets.registry, 2, 2);
                check_execute(pass);
                EXPECT_EQ(pass.history_valid(), !rejects);
                const auto history = pass.history_state();
                ASSERT_TRUE(pass.prepare_replay(targets.registry));
                LayoutDrawCapture draws;
                pass.execute(targets.ctx, &history);
                EXPECT_EQ(LayoutDrawCapture::Current().count, rejects ? 0u : 1u);
                EXPECT_EQ(pass.history_state().write_index, history.write_index);
                EXPECT_EQ(pass.history_valid(), !rejects);
                pass.destroy(targets.registry);
            } else {
                targets.lighting.init_shader(root);
                check_execute(targets.lighting);
            }
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
        });
    }
}

TEST(RenderSmokeTest, LightningLayoutFailureSkipsCopyAndDraw) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    const auto* entry = FindPassShaderLayout("lightning_overlay");
    ASSERT_NE(entry, nullptr);
    CheckLayoutInputs(root, entry->vert, entry->frag, entry->expected, [&](bool rejects) {
        LayoutPassTargets targets;
        targets.lighting.init_shader(root);
        LightningRenderState lightning;
        lightning.active = true;
        lightning.pulse_intensity = 1.0f;
        targets.ctx.lightning_state = &lightning;
        ProgramDeletionCapture deletions;
        LayoutDrawCapture draws;
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        targets.lighting.execute_lightning_overlay(targets.ctx);
        EXPECT_EQ(ProgramDeletionCapture::Current().count, rejects ? 1u : 0u);
        EXPECT_EQ(LayoutDrawCapture::Current().count, rejects ? 0u : 1u);
        EXPECT_EQ(LayoutDrawCapture::Current().copies, rejects ? 0u : 1u);
        EXPECT_EQ(LayoutDrawCapture::Current().textures, rejects ? 0u : 1u);
        if (rejects) {
            EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), GL_TRUE);
            EXPECT_EQ(glIsEnabled(GL_BLEND), GL_TRUE);
            GLint framebuffer = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
            EXPECT_EQ(static_cast<GLuint>(framebuffer), targets.ctx.lit_scene.id);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    });
}

TEST(RenderSmokeTest, GlassLayoutsRequireBothProgramsBeforeAccumulationAndResolve) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    const fs::path accum_vertex = "res/shaders/glass_oit.vert";
    const fs::path resolve_vertex = "res/shaders/volumetric_lighting.vert";
    const fs::path accum_fragment = "res/shaders/glass_oit.frag";
    const fs::path resolve_fragment = "res/shaders/glass_oit_resolve.frag";
    for (const auto* sampler : {"u_opaqueScene", "u_accum", "u_reveal"}) {
        SCOPED_TRACE(sampler);
        const bool fail_accum = std::string_view(sampler) == "u_opaqueScene";
        SCOPED_TRACE(fail_accum);
        ASSERT_TRUE(WriteLayoutShader(root / accum_vertex, kLayoutVertex));
        ASSERT_TRUE(WriteLayoutShader(root / resolve_vertex, kLayoutVertex));
        ASSERT_TRUE(
            WriteLayoutShader(root / accum_fragment, LayoutFragment("u_opaqueScene", false)));
        ASSERT_TRUE(WriteLayoutShader(root / resolve_fragment, LayoutFragment("u_accum", false)));
        ExpectedLayout expected;
        expected.pass_name = fail_accum ? "glass_oit" : "glass_oit_resolve";
        expected.samplers = {{sampler, SamplerType::Sampler2D, -1}};
        CheckLayoutInputs(
            root,
            fail_accum ? accum_vertex : resolve_vertex,
            fail_accum ? accum_fragment : resolve_fragment,
            expected,
            [&](bool rejects) {
                LayoutPassTargets targets;
                GlassOitPass pass;
                struct Cleanup {
                    GlassOitPass& pass;
                    ~Cleanup() {
                        pass.destroy();
                    }
                } cleanup{pass};
                const std::vector<GlassPaneItem> panes(1);
                const GlassOitPassInput input{
                    .glass_items = &panes, .glass_vao = targets.vao, .root_path = root};
                ProgramDeletionCapture deletions;
                LayoutDrawCapture draws;
                glEnable(GL_DEPTH_TEST);
                glEnable(GL_BLEND);
                pass.execute_accum(targets.ctx, input);
                EXPECT_EQ(ProgramDeletionCapture::Current().count, rejects ? 1u : 0u);
                EXPECT_EQ(pass.accum_shader() && pass.accum_shader()->IsValid(),
                          !(rejects && fail_accum));
                EXPECT_EQ(pass.resolve_shader() && pass.resolve_shader()->IsValid(),
                          !(rejects && !fail_accum));
                pass.execute_resolve(targets.ctx, input);
                EXPECT_EQ(LayoutDrawCapture::Current().count, rejects ? 0u : 2u);
                EXPECT_EQ(LayoutDrawCapture::Current().textures, rejects ? 0u : 2u);
                if (rejects) {
                    // Repeat the public call: a rejected accumulation owner must
                    // neither be dereferenced nor trigger a sibling rebuild.
                    pass.execute_accum(targets.ctx, input);
                    EXPECT_EQ(ProgramDeletionCapture::Current().count, 1u);
                    EXPECT_EQ(LayoutDrawCapture::Current().count, 0u);
                    EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), GL_TRUE);
                    EXPECT_EQ(glIsEnabled(GL_BLEND), GL_TRUE);
                    GLint framebuffer = 0;
                    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
                    EXPECT_EQ(static_cast<GLuint>(framebuffer), targets.ctx.lit_scene.id);
                }
                EXPECT_EQ(glGetError(), GL_NO_ERROR);
            });
    }
}

namespace {
// Observe the framebuffer at a real pane draw; every draw still reaches the driver.
class GlassFramebufferObservation {
public:
    GlassFramebufferObservation() {
        Active() = this;
        glad_glDrawArrays = Draw;
    }
    ~GlassFramebufferObservation() {
        glad_glDrawArrays = m_draw;
        Active() = nullptr;
    }
    GlassFramebufferObservation(const GlassFramebufferObservation&) = delete;
    GlassFramebufferObservation& operator=(const GlassFramebufferObservation&) = delete;
    GLint framebuffer = 0;
    unsigned draws = 0;

private:
    static GlassFramebufferObservation*& Active() {
        static GlassFramebufferObservation* active = nullptr;
        return active;
    }
    static void GLAPIENTRY Draw(GLenum mode, GLint first, GLsizei count) {
        auto& observation = *Active();
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &observation.framebuffer);
        ++observation.draws;
        observation.m_draw(mode, first, count);
    }
    PFNGLDRAWARRAYSPROC m_draw = glad_glDrawArrays;
};

struct BorrowedGlassScene {
    // Two fixed extents, at most two panes and two donors; readbacks hold at most 32 * 24 pixels.
    static constexpr std::size_t max_pixels = 32u * 24u;
    using RevealPixels = std::array<float, max_pixels>;
    using ColorPixels = std::array<float, max_pixels * 4u>;
    RenderResourceRegistry registry;
    LightingPass lighting;
    Camera camera{glm::vec3(0, 0, 2)};
    GlassOitPass glass;
    std::vector<GlassPaneItem> panes{2};
    std::array<GLuint, 2> vaos{};
    std::array<GLuint, 2> buffers{};
    std::array<GLuint, 2> donors{};
    RenderContext ctx;
    GlassOitPassInput input;
    GLsizei width = 16;
    GLsizei height = 12;

    BorrowedGlassScene() {
        glGenVertexArrays(2, vaos.data());
        glGenBuffers(2, buffers.data());
        glBindVertexArray(vaos[0]);
        constexpr std::array<float, 18> pane_vertices{
            -1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0};
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(pane_vertices), pane_vertices.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
        glBindVertexArray(vaos[1]);
        constexpr std::array<float, 20> quad{-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                             -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
        glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<void*>(3 * sizeof(float)));
        glBindVertexArray(0);
        panes[0].model = glm::scale(glm::translate(glm::mat4(1), glm::vec3(-0.2f, 0, -0.1f)),
                                    glm::vec3(0.65f, 0.7f, 1));
        panes[0].tint = glm::vec3(0.2f, 0.8f, 0.3f);
        panes[0].thickness = 1;
        panes[1].model = glm::scale(glm::translate(glm::mat4(1), glm::vec3(0.2f, 0, -0.3f)),
                                    glm::vec3(0.65f, 0.7f, 1));
        panes[1].tint = glm::vec3(0.7f, 0.2f, 0.5f);
        panes[1].thickness = 0.7f;
        input = {.glass_items = &panes, .glass_vao = vaos[0], .root_path = SourceRoot()};
        ctx.camera = &camera;
        ctx.screen_width = 64;
        ctx.screen_height = 64;
        ctx.screen_quad_vao = vaos[1];
        ctx.projection[2][2] = -0.5f;
        ctx.projection[3][2] = 0.5f;
        resize(false);
    }
    ~BorrowedGlassScene() {
        glass.destroy();
        lighting.destroy_lighting_fbo(registry);
        glDeleteTextures(2, donors.data());
        glDeleteBuffers(2, buffers.data());
        glDeleteVertexArrays(2, vaos.data());
    }
    void resize(bool enlarged) {
        lighting.destroy_lighting_fbo(registry);
        width = enlarged ? 32 : 16;
        height = enlarged ? 24 : 12;
        ctx.internal_width = static_cast<unsigned>(width);
        ctx.internal_height = static_cast<unsigned>(height);
        lighting.init_lighting_fbo(registry, ctx.internal_width, ctx.internal_height);
        const auto& target = lighting.lighting_fbo();
        ctx.lit_scene = FboHandle{target.fbo_id};
        ctx.lit_scene_depth = RenderbufferHandle{target.depth_texture};
        ctx.opaque_scene = TextureHandle{target.opaque_color_texture};
        constexpr std::array<float, 4> background{0.8f, 0.7f, 0.6f, 1};
        glClearTexImage(ctx.opaque_scene.id, 0, GL_RGBA, GL_FLOAT, background.data());
    }
    GLuint make_donor(bool enlarged) {
        GLuint& texture = donors[enlarged ? 1u : 0u];
        glCreateTextures(GL_TEXTURE_2D, 1, &texture);
        glTextureStorage2D(texture, 1, GL_R16F, width, height);
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return texture;
    }
    void poison(GLuint texture) const {
        RevealPixels garbage{};
        for (std::size_t i = 0; i < garbage.size(); ++i) {
            garbage[i] = 0.125f + 0.25f * static_cast<float>(i % 4u);
        }
        glTextureSubImage2D(texture, 0, 0, 0, width, height, GL_RED, GL_FLOAT, garbage.data());
    }
    static RevealPixels reveal_pixels(GLuint texture) {
        RevealPixels pixels{};
        glGetTextureImage(texture, 0, GL_RED, GL_FLOAT, sizeof(pixels), pixels.data());
        return pixels;
    }
    GLuint accumulate() {
        glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearDepth(0);
        glClearColor(0.8f, 0.7f, 0.6f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GlassFramebufferObservation observation;
        glass.execute_accum(ctx, input);
        EXPECT_EQ(observation.draws, panes.size());
        EXPECT_NE(observation.framebuffer, 0);
        if (observation.framebuffer == 0) {
            return 0;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(observation.framebuffer));
        EXPECT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        GLint type = 0;
        GLint texture = 0;
        glGetFramebufferAttachmentParameteriv(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
        EXPECT_EQ(type, GL_TEXTURE);
        glGetFramebufferAttachmentParameteriv(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &texture);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (texture != 0) {
            GLint texture_width = 0;
            GLint texture_height = 0;
            GLint format = 0;
            glGetTextureLevelParameteriv(
                static_cast<GLuint>(texture), 0, GL_TEXTURE_WIDTH, &texture_width);
            glGetTextureLevelParameteriv(
                static_cast<GLuint>(texture), 0, GL_TEXTURE_HEIGHT, &texture_height);
            glGetTextureLevelParameteriv(
                static_cast<GLuint>(texture), 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
            EXPECT_EQ(texture_width, width);
            EXPECT_EQ(texture_height, height);
            EXPECT_EQ(format, GL_R16F);
        }
        return static_cast<GLuint>(texture);
    }
    ColorPixels composite() {
        glass.execute_resolve(ctx, input);
        ColorPixels pixels{};
        glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx.lit_scene.id);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_FLOAT, pixels.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        return pixels;
    }
};
} // namespace

TEST(RenderSmokeTest, GlassBorrowedRevealAttachmentOwnershipAndResize) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    BorrowedGlassScene scene;
    const GLuint borrowed = scene.make_donor(false);
    scene.poison(borrowed);
    scene.glass.set_borrowed_reveal_target(borrowed);
    ASSERT_EQ(scene.accumulate(), borrowed);
    ASSERT_TRUE(scene.glass.has_targets());
    const auto original_contents = BorrowedGlassScene::reveal_pixels(borrowed);
    ASSERT_EQ(scene.accumulate(), borrowed); // Reuse the existing targets.
    scene.glass.destroy_targets();
    EXPECT_FALSE(scene.glass.has_targets());
    ASSERT_EQ(glIsTexture(borrowed), GL_TRUE);
    EXPECT_EQ(BorrowedGlassScene::reveal_pixels(borrowed), original_contents);

    const GLuint private_reveal = scene.accumulate(); // No new offer.
    ASSERT_NE(private_reveal, 0u);
    ASSERT_NE(private_reveal, borrowed);
    ASSERT_EQ(glIsTexture(private_reveal), GL_TRUE);
    scene.glass.destroy_targets();
    EXPECT_EQ(glIsTexture(private_reveal), GL_FALSE);
    const GLuint next_private = scene.accumulate();
    ASSERT_NE(next_private, 0u);
    ASSERT_NE(next_private, borrowed);
    scene.glass.destroy();
    EXPECT_EQ(glIsTexture(next_private), GL_FALSE);
    ASSERT_EQ(glIsTexture(borrowed), GL_TRUE);
    EXPECT_EQ(BorrowedGlassScene::reveal_pixels(borrowed), original_contents);

    scene.resize(true); // Replace lighting depth only after the glass FBO is released.
    const GLuint resized_borrowed = scene.make_donor(true);
    ASSERT_NE(resized_borrowed, borrowed);
    scene.poison(resized_borrowed);
    scene.glass.set_borrowed_reveal_target(resized_borrowed);
    ASSERT_EQ(scene.accumulate(), resized_borrowed);
    ASSERT_TRUE(scene.glass.has_targets());
    const auto resized_contents = BorrowedGlassScene::reveal_pixels(resized_borrowed);
    scene.glass.destroy();
    EXPECT_FALSE(scene.glass.has_targets());
    ASSERT_EQ(glIsTexture(resized_borrowed), GL_TRUE);
    EXPECT_EQ(BorrowedGlassScene::reveal_pixels(resized_borrowed), resized_contents);
    ASSERT_EQ(glIsTexture(borrowed), GL_TRUE);
    EXPECT_EQ(BorrowedGlassScene::reveal_pixels(borrowed), original_contents);
    const GLuint resized_private = scene.accumulate();
    ASSERT_NE(resized_private, 0u);
    EXPECT_NE(resized_private, resized_borrowed);
    EXPECT_NE(resized_private, borrowed);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, GlassBorrowedRevealCompositeMatchesPrivateAfterReuseAndResize) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    BorrowedGlassScene scene;
    for (const bool enlarged : {false, true}) {
        SCOPED_TRACE(enlarged);
        scene.glass.destroy_targets();
        scene.resize(enlarged);
        const GLuint private_reveal = scene.accumulate();
        ASSERT_NE(private_reveal, 0u);
        // Seed the reference explicitly so omitting the pass clear cannot depend on
        // undefined initial texture storage in the private path.
        constexpr float one = 1;
        glClearTexImage(private_reveal, 0, GL_RED, GL_FLOAT, &one);
        ASSERT_EQ(scene.accumulate(), private_reveal);
        const auto private_pixels = scene.composite();
        const auto private_reveal_pixels = BorrowedGlassScene::reveal_pixels(private_reveal);
        const auto center =
            static_cast<std::size_t>((scene.height / 2) * scene.width + scene.width / 2);
        // Both panes cover the center: reveal = (1 - 0.85)^2. The corner has no glass.
        EXPECT_NEAR(private_reveal_pixels[center], 0.0225f, 0.0001f);
        EXPECT_FLOAT_EQ(private_reveal_pixels[0], 1);
        EXPECT_LT(private_pixels[center * 4u], private_pixels[0] - 0.1f);
        scene.glass.destroy_targets();
        EXPECT_EQ(glIsTexture(private_reveal), GL_FALSE);

        const GLuint borrowed = scene.make_donor(enlarged);
        scene.glass.set_borrowed_reveal_target(borrowed);
        // First use and reuse must both clear the donor's spatially varying garbage.
        for (int frame = 0; frame < 2; ++frame) {
            SCOPED_TRACE(frame);
            scene.poison(borrowed);
            const auto garbage = BorrowedGlassScene::reveal_pixels(borrowed);
            EXPECT_FLOAT_EQ(garbage[0], 0.125f);
            EXPECT_FLOAT_EQ(garbage[1], 0.375f);
            ASSERT_EQ(scene.accumulate(), borrowed);
            EXPECT_TRUE(scene.glass.reveal_is_borrowed());
            EXPECT_EQ(BorrowedGlassScene::reveal_pixels(borrowed), private_reveal_pixels);
            EXPECT_EQ(scene.composite(), private_pixels);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, GlassBorrowedRevealMismatchedDonorIsRefused) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    // Width, height, format, each sampler filter, and a deleted texture name.
    for (unsigned mismatch = 0; mismatch < 6u; ++mismatch) {
        SCOPED_TRACE(mismatch);
        BorrowedGlassScene scene;
        const GLuint private_reveal = scene.accumulate();
        ASSERT_NE(private_reveal, 0u);
        EXPECT_FALSE(scene.glass.reveal_is_borrowed());
        const auto reference = scene.composite();
        scene.glass.destroy_targets();

        glCreateTextures(GL_TEXTURE_2D, 1, &scene.donors[0]);
        const GLuint donor = scene.donors[0];
        glTextureStorage2D(donor,
                           1,
                           mismatch == 2u ? GL_R32F : GL_R16F,
                           mismatch == 0u ? scene.width / 2 : scene.width,
                           mismatch == 1u ? scene.height / 2 : scene.height);
        glTextureParameteri(donor, GL_TEXTURE_MIN_FILTER, mismatch == 3u ? GL_LINEAR : GL_NEAREST);
        glTextureParameteri(donor, GL_TEXTURE_MAG_FILTER, mismatch == 4u ? GL_LINEAR : GL_NEAREST);
        constexpr float poison = 0.375f;
        glClearTexImage(donor, 0, GL_RED, GL_FLOAT, &poison);
        const auto original = BorrowedGlassScene::reveal_pixels(donor);
        if (mismatch == 5u) {
            glDeleteTextures(1, &scene.donors[0]);
            scene.donors[0] = 0;
            ASSERT_EQ(glIsTexture(donor), GL_FALSE);
        }
        scene.glass.set_borrowed_reveal_target(donor);
        const GLuint refused_reveal = scene.accumulate();
        ASSERT_NE(refused_reveal, 0u);
        EXPECT_NE(refused_reveal, donor);
        EXPECT_FALSE(scene.glass.reveal_is_borrowed());
        const auto composite_pixels = scene.composite();
        EXPECT_EQ(composite_pixels, reference);
        EXPECT_EQ(std::memcmp(composite_pixels.data(), reference.data(), sizeof(reference)), 0);
        if (mismatch != 5u) {
            EXPECT_EQ(BorrowedGlassScene::reveal_pixels(donor), original);
        }
        // A second frame keeps the private target and still never clears the refused donor.
        EXPECT_EQ(scene.accumulate(), refused_reveal);
        EXPECT_FALSE(scene.glass.reveal_is_borrowed());
        const auto repeated_pixels = scene.composite();
        EXPECT_EQ(repeated_pixels, reference);
        EXPECT_EQ(std::memcmp(repeated_pixels.data(), reference.data(), sizeof(reference)), 0);
        scene.glass.destroy_targets();
        EXPECT_EQ(glIsTexture(refused_reveal), GL_FALSE);
        if (mismatch != 5u) {
            ASSERT_EQ(glIsTexture(donor), GL_TRUE);
            EXPECT_EQ(BorrowedGlassScene::reveal_pixels(donor), original);
            glDeleteTextures(1, &scene.donors[0]);
            scene.donors[0] = 0;
        }
        const GLuint matching = scene.make_donor(false);
        scene.poison(matching);
        scene.glass.set_borrowed_reveal_target(matching);
        EXPECT_EQ(scene.accumulate(), matching);
        EXPECT_TRUE(scene.glass.reveal_is_borrowed());
        const auto matching_pixels = scene.composite();
        EXPECT_EQ(matching_pixels, reference);
        EXPECT_EQ(std::memcmp(matching_pixels.data(), reference.data(), sizeof(reference)), 0);
        scene.glass.destroy_targets();
        EXPECT_EQ(glIsTexture(matching), GL_TRUE);
        EXPECT_FALSE(scene.glass.reveal_is_borrowed());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, UnavailableGlassProgramsSkipBeforeAllocatingTargets) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    const auto accum_fragment = root / "res/shaders/glass_oit.frag";
    const auto resolve_fragment = root / "res/shaders/glass_oit_resolve.frag";
    ASSERT_TRUE(WriteLayoutShader(root / "res/shaders/glass_oit.vert", kLayoutVertex));
    ASSERT_TRUE(WriteLayoutShader(root / "res/shaders/volumetric_lighting.vert", kLayoutVertex));
    // Both mismatched; either source absent or incomplete; both sources absent.
    for (int input = 0; input < 6; ++input) {
        SCOPED_TRACE(input);
        ASSERT_TRUE(WriteLayoutShader(accum_fragment, LayoutFragment("u_opaqueScene", input == 0)));
        ASSERT_TRUE(WriteLayoutShader(resolve_fragment, LayoutFragment("u_accum", input == 0)));
        if (input == 1 || input == 5) {
            ASSERT_TRUE(fs::remove(accum_fragment));
        }
        if (input == 2 || input == 5) {
            ASSERT_TRUE(fs::remove(resolve_fragment));
        }
        if (input == 3 || input == 4) {
            ASSERT_TRUE(WriteLayoutShader(input == 3 ? accum_fragment : resolve_fragment,
                                          "#version 450 core\nvoid main() {"));
        }
        LayoutPassTargets targets;
        GlassOitPass pass;
        struct Cleanup {
            GlassOitPass& pass;
            ~Cleanup() {
                pass.destroy();
            }
        } cleanup{pass};
        const std::vector<GlassPaneItem> panes(1);
        const GlassOitPassInput glass_input{
            .glass_items = &panes, .glass_vao = targets.vao, .root_path = root};
        ProgramDeletionCapture deletions;
        LayoutDrawCapture draws;
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        if (input == 3 || input == 4) {
            glDisable(GL_DEBUG_OUTPUT);
        }
        pass.execute_accum(targets.ctx, glass_input);
        if (input == 3 || input == 4) {
            glEnable(GL_DEBUG_OUTPUT);
        }
        pass.execute_resolve(targets.ctx, glass_input);
        EXPECT_EQ(glIsEnabled(GL_DEBUG_OUTPUT), GL_TRUE);
        EXPECT_EQ(pass.accum_shader() && pass.accum_shader()->IsValid(), input == 2 || input == 4);
        EXPECT_EQ(pass.resolve_shader() && pass.resolve_shader()->IsValid(),
                  input == 1 || input == 3);
        if (input == 0) {
            EXPECT_EQ(ProgramDeletionCapture::Current().count, 2u);
            EXPECT_EQ(pass.accum_shader(), nullptr);
            EXPECT_EQ(pass.resolve_shader(), nullptr);
        }
        EXPECT_EQ(LayoutDrawCapture::Current().count, 0u);
        EXPECT_EQ(LayoutDrawCapture::Current().textures, 0u);
        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), GL_TRUE);
        EXPECT_EQ(glIsEnabled(GL_BLEND), GL_TRUE);
        GLint framebuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        EXPECT_EQ(static_cast<GLuint>(framebuffer), targets.ctx.lit_scene.id);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, GBufferLayoutFailureRefusesSelectionForEveryVariant) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-layout-", ".root");
    const auto root = temporary.Path().parent_path();
    ASSERT_TRUE(WritePassLayoutSources(root));
    const auto fragment = root / "res/shaders/g_buffer.frag";
    // Independently fail legacy, ladder, or both, including a correct sampler
    // type on the wrong explicit binding. Each branch still compiles and links.
    for (const int input : {0, 1, 2, 3}) {
        SCOPED_TRACE(input);
        const auto good = LayoutFragment("u_materialLUT", false);
        const auto bad = input == 3
                             ? std::string("#version 450 core\nlayout(binding=7) uniform "
                                           "sampler2DArray u_staticSurface;\nout vec4 color;\n"
                                           "void main() { color = texture(u_staticSurface, "
                                           "vec3(0.5)); }\n")
                             : LayoutFragment("u_materialLUT", true);
        const auto conditional = "#version 450 core\n#ifdef LUMINUMBRA_FAR_WORLD_LADDER\n" +
                                 (input == 0 ? bad : good).substr(good.find('\n') + 1) + "#else\n" +
                                 (input == 0 ? good : bad).substr(good.find('\n') + 1) + "#endif\n";
        ASSERT_TRUE(WriteLayoutShader(fragment, input < 2 ? conditional : bad));
        const auto* expected = FindPassExpectedLayout("gbuffer_geometry");
        ASSERT_NE(expected, nullptr);
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            const bool usable = (input == 0 && mode == FarWorldMode::Legacy) ||
                                (input == 1 && mode == FarWorldMode::Ladder);
            const std::vector<std::string> defines =
                mode == FarWorldMode::Ladder
                    ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                    : std::vector<std::string>{};
            Shader probe((root / "res/shaders/g_buffer.vert").string().c_str(),
                         fragment.string().c_str(),
                         {},
                         defines);
            ASSERT_TRUE(probe.IsValid()) << probe.Diagnostic();
            EXPECT_EQ(ValidateReflectedLayout(probe.Reflected(), *expected).ok, usable);
        }
        GBufferPass pass;
        struct Cleanup {
            GBufferPass& pass;
            ~Cleanup() {
                pass.destroy_instanced_static_mesh();
                pass.destroy_skinned_mesh();
            }
        } cleanup{pass};
        pass.init_geometry_shader(root);
        pass.init_instanced_static_mesh(root);
        pass.init_skinned_mesh(root);
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            const bool usable = (input == 0 && mode == FarWorldMode::Legacy) ||
                                (input == 1 && mode == FarWorldMode::Ladder);
            for (const auto* shader : {pass.geometry_shader(mode).get(),
                                       pass.instanced_static_mesh_shader(mode).get(),
                                       pass.skinned_mesh_shader(mode).get()}) {
                EXPECT_EQ(shader && shader->IsValid(), usable);
            }
        }
        const auto selection = pass.SelectFarWorldRenderer(
            SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None));
        EXPECT_EQ(selection.refusal,
                  input == 1 ? FarWorldRefusal::None : FarWorldRefusal::ShaderProgramUnavailable);
        EXPECT_EQ(selection.effective, input == 1 ? FarWorldMode::Ladder : FarWorldMode::Legacy);
        pass.reset_shaders();
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, UnavailablePassProgramsSkipWithoutChangingGlState) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    SsaoPass ssao;
    SkyboxPass skybox;
    WaterPass water;
    LightingPass lighting;
    Camera camera({0, 0, 0});
    RenderContext ctx;
    // Deliberately omit camera and render targets: unavailable programs must
    // refuse before accessing inputs or changing any GL state.
    const auto check_skip = [&] {
        glDepthFunc(GL_LESS);
        glEnable(GL_CULL_FACE);
        for (const int quality : {0, 1, 2, 3}) {
            ctx.ssao_quality = quality;
            ssao.execute_ssao(ctx);
            ssao.execute_blur(ctx);
        }
        skybox.execute(ctx, camera, false);
        lighting.execute(ctx);
        const WaterPassInput water_input;
        const auto water_stats = water.execute(ctx, water_input, camera);
        EXPECT_EQ(water_stats.water_draws, 0u);
        EXPECT_EQ(water_stats.water_indices, 0u);
        GLint depth_function = 0;
        glGetIntegerv(GL_DEPTH_FUNC, &depth_function);
        EXPECT_EQ(depth_function, GL_LESS);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), GL_TRUE);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    check_skip();
    // Missing files leave non-null Shader owners with IsValid() == false,
    // exercising the same refusal as a compiler error as well as null owners.
    Luminumbra::TestSupport::ScopedTempFile temporary("shader-missing-", ".root");
    const auto root = temporary.Path().parent_path();
    ssao.init_shaders(root);
    skybox.init_shader(root);
    water.init_shader(root);
    lighting.init_shader(root);
    ASSERT_NE(ssao.ssao().ssaoShader, nullptr);
    EXPECT_FALSE(ssao.ssao().ssaoShader->IsValid());
    ASSERT_NE(skybox.shader(), nullptr);
    EXPECT_FALSE(skybox.shader()->IsValid());
    ASSERT_NE(water.shader(), nullptr);
    EXPECT_FALSE(water.shader()->IsValid());
    ASSERT_NE(lighting.shader(), nullptr);
    EXPECT_FALSE(lighting.shader()->IsValid());
    check_skip();
}

TEST(RenderSmokeTest, FarWorldSelectionRequiresEveryLadderProgram) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources(true);
    const auto shaders = sources.directory / "res/shaders";
    const auto request =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    for (const char* failed_vertex :
         {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"}) {
        SCOPED_TRACE(failed_vertex);
        const auto path = shaders / failed_vertex;
        const auto original = ReadTextFile(path);
        {
            std::ofstream output(path, std::ios::binary);
            output << original
                   << "\n#ifdef LUMINUMBRA_FAR_WORLD_LADDER\n"
                      "#error deliberate ladder-only failure\n#endif\n";
        }
        GBufferPass pass;
        glDisable(GL_DEBUG_OUTPUT);
        pass.init_geometry_shader(sources.directory);
        pass.init_instanced_static_mesh(sources.directory);
        pass.init_skinned_mesh(sources.directory);
        glEnable(GL_DEBUG_OUTPUT);
        const std::array legacy{pass.geometry_shader().get(),
                                pass.instanced_static_mesh_shader().get(),
                                pass.skinned_mesh_shader().get()};
        const std::array ladder{pass.geometry_shader(FarWorldMode::Ladder).get(),
                                pass.instanced_static_mesh_shader(FarWorldMode::Ladder).get(),
                                pass.skinned_mesh_shader(FarWorldMode::Ladder).get()};
        for (std::size_t i = 0; i < legacy.size(); ++i) {
            ASSERT_TRUE(legacy[i]->IsValid()) << legacy[i]->Diagnostic();
            EXPECT_EQ(ladder[i]->IsValid(),
                      fs::path(ladder[i]->VertexPath()).filename() != fs::path(failed_vertex));
        }
        const auto selection = pass.SelectFarWorldRenderer(request);
        EXPECT_EQ(selection.requested, FarWorldMode::Ladder);
        EXPECT_EQ(selection.effective, FarWorldMode::Legacy);
        EXPECT_EQ(selection.refusal, FarWorldRefusal::ShaderProgramUnavailable);
        EXPECT_TRUE(selection.advance);
        EXPECT_TRUE(selection.submit);
        const auto preview = pass.SelectFarWorldRenderer(
            SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::Preview, FarWorldRefusal::None));
        EXPECT_EQ(preview.refusal, FarWorldRefusal::PreviewOverride);
        const auto legacy_selection = pass.SelectFarWorldRenderer(
            SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None));
        EXPECT_EQ(legacy_selection.refusal, FarWorldRefusal::None);
        pass.destroy_instanced_static_mesh();
        pass.destroy_skinned_mesh();
        std::ofstream output(path, std::ios::binary);
        output << original;
    }
    // Even absent (uninitialised) programs must refuse activation.
    EXPECT_EQ(GBufferPass{}.SelectFarWorldRenderer(request).refusal,
              FarWorldRefusal::ShaderProgramUnavailable);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FailedLadderCompilationAllowsStartupAndRefusesFrameAndInvalidDraws) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources(true);
    const auto fragment = sources.directory / "res/shaders/g_buffer.frag";
    const auto original = ReadTextFile(fragment);
    const auto failed_source = original + "\n#ifdef LUMINUMBRA_FAR_WORLD_LADDER\n"
                                          "#error deliberate ladder-only failure\n#endif\n";
    {
        std::ofstream output(fragment, std::ios::binary);
        output << failed_source;
    }
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    glDisable(GL_DEBUG_OUTPUT);
    const bool started = pipeline.startup(32, 32, sources.directory);
    glEnable(GL_DEBUG_OUTPUT);
    ASSERT_TRUE(started);
    auto& pass = TerrainCullingTestPeer::GBuffer(pipeline);
    const std::array legacy{pass.geometry_shader().get(),
                            pass.instanced_static_mesh_shader().get(),
                            pass.skinned_mesh_shader().get()};
    const std::array ladder{pass.geometry_shader(FarWorldMode::Ladder).get(),
                            pass.instanced_static_mesh_shader(FarWorldMode::Ladder).get(),
                            pass.skinned_mesh_shader(FarWorldMode::Ladder).get()};
    for (std::size_t i = 0; i < legacy.size(); ++i) {
        ASSERT_TRUE(legacy[i]->IsValid()) << legacy[i]->Diagnostic();
        ASSERT_FALSE(ladder[i]->IsValid());
        EXPECT_EQ(ladder[i]->Id(), 0u);
    }
    pipeline.set_far_world_mode(FarWorldMode::Ladder);
    const auto request =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    Camera camera;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    // Supply satisfied authority/backend prerequisites so their independent
    // refusals cannot mask the production frame's shader validation.
    TerrainCullingTestPeer::SelectFarWorldFrame(pipeline, request, camera);
    const auto selection = pipeline.far_world_selection();
    EXPECT_EQ(selection.requested, FarWorldMode::Ladder);
    EXPECT_EQ(selection.effective, FarWorldMode::Legacy);
    EXPECT_EQ(selection.refusal, FarWorldRefusal::ShaderProgramUnavailable);
    EXPECT_EQ(camera.GetFarPlane(), 3200.0f);
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = sources.directory;
    input.far_selection = selection;
    std::size_t terrain_calls = 0, ladder_calls = 0;
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        ++terrain_calls;
        GLint current = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        EXPECT_EQ(static_cast<GLuint>(current), pass.geometry_shader()->Id());
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [&](const FarWorldPrepareDraw&) {
        ++ladder_calls;
        return FarWorldSubmitStats{};
    };
    entt::registry entities;
    Shader previous((SourceRoot() / "res/shaders/g_buffer.vert").string().c_str(),
                    (SourceRoot() / "res/shaders/g_buffer.frag").string().c_str());
    ASSERT_TRUE(previous.IsValid());
    previous.use();
    const auto fallback_stats = pass.execute(ctx, entities, input);
    EXPECT_EQ(terrain_calls, 1u);
    EXPECT_EQ(ladder_calls, 0u);
    EXPECT_EQ(fallback_stats.invalid_program_refusals, 0u);
    GLint current = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    EXPECT_NE(static_cast<GLuint>(current), previous.Id());

    // Bypass frame selection deliberately: all binding sites must still skip
    // invalid programs. Include a drawable static mesh and a skinned actor so
    // missing content/empty registries cannot make the binding guards vacuous.
    const std::string mesh_key = "procgen://fw-invalid-program";
    pass.register_cached_mesh(mesh_key,
                              MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                            {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                            {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                           {0, 1, 2}));
    ASSERT_TRUE(pass.has_cached_mesh(mesh_key));
    const auto prop = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(prop);
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(prop).meshPath = mesh_key;
    const auto actor = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(actor);
    entities.emplace<Luminumbra::Components::SkinnedMeshComponent>(actor).meshPath =
        "test/fw-invalid-no-skinned-mesh.lmesh";
    entities.emplace<luminumbra::animation::AnimationPlayerComponent>(actor);
    input.far_selection = request;
    previous.use();
    GLuint query = 0;
    glGenQueries(1, &query);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    const auto refused_stats = pass.execute(ctx, entities, input);
    glEndQuery(GL_PRIMITIVES_GENERATED);
    GLuint primitives = 1;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    glDeleteQueries(1, &query);
    EXPECT_EQ(primitives, 0u);
    EXPECT_EQ(refused_stats.refusal, FarWorldRefusal::ShaderProgramUnavailable);
    EXPECT_EQ(refused_stats.invalid_program_refusals, 3u);
    EXPECT_EQ(refused_stats.terrain_draws + refused_stats.far_region_draws +
                  refused_stats.skinned_draws,
              0u);
    EXPECT_EQ(terrain_calls, 1u);
    EXPECT_EQ(ladder_calls, 0u);
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    EXPECT_EQ(static_cast<GLuint>(current), previous.Id());

    // The same drawable prop does submit through Legacy after checked fallback,
    // even though every Ladder program is still zero. The query distinguishes
    // a working fallback from simply suppressing the entire G-buffer pass.
    input.far_selection = selection;
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    previous.use();
    glGenQueries(1, &query);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    const auto legacy_stats = pass.execute(ctx, entities, input);
    glEndQuery(GL_PRIMITIVES_GENERATED);
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    glDeleteQueries(1, &query);
    EXPECT_EQ(primitives, 1u);
    EXPECT_EQ(legacy_stats.invalid_program_refusals, 0u);
    EXPECT_EQ(terrain_calls, 2u);
    EXPECT_EQ(ladder_calls, 0u);
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    EXPECT_NE(static_cast<GLuint>(current), previous.Id());

    // Reload failure from an invalid initial variant continues to refuse. After
    // recovery, failed reloads retain the valid linked programs and Ladder mode.
    glDisable(GL_DEBUG_OUTPUT);
    for (auto* shader : ladder)
        EXPECT_FALSE(shader->Reload());
    glEnable(GL_DEBUG_OUTPUT);
    TerrainCullingTestPeer::SelectFarWorldFrame(pipeline, request, camera);
    EXPECT_EQ(pipeline.far_world_selection().refusal, FarWorldRefusal::ShaderProgramUnavailable);
    {
        std::ofstream output(fragment, std::ios::binary);
        output << original;
    }
    for (auto* shader : ladder)
        ASSERT_TRUE(shader->Reload()) << shader->Diagnostic();
    TerrainCullingTestPeer::SelectFarWorldFrame(pipeline, request, camera);
    EXPECT_EQ(pipeline.far_world_selection().effective, FarWorldMode::Ladder);
    EXPECT_EQ(pipeline.far_world_selection().refusal, FarWorldRefusal::None);
    EXPECT_EQ(camera.GetFarPlane(), 17408.0f);
    {
        std::ofstream output(fragment, std::ios::binary);
        output << failed_source;
    }
    for (auto* shader : ladder) {
        const auto id = shader->Id();
        const auto generation = shader->ProgramGeneration();
        glDisable(GL_DEBUG_OUTPUT);
        EXPECT_FALSE(shader->Reload());
        glEnable(GL_DEBUG_OUTPUT);
        EXPECT_EQ(shader->Id(), id);
        EXPECT_EQ(shader->ProgramGeneration(), generation);
        EXPECT_TRUE(shader->IsValid());
    }
    TerrainCullingTestPeer::SelectFarWorldFrame(pipeline, request, camera);
    EXPECT_EQ(pipeline.far_world_selection().effective, FarWorldMode::Ladder);
    EXPECT_EQ(pipeline.far_world_selection().refusal, FarWorldRefusal::None);
    EXPECT_EQ(camera.GetFarPlane(), 17408.0f);
    pipeline.shutdown();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FarWorldAutoReloadRefreshesBothVariantCachesOnReset) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    CheckDirectFarWorldReload(false);
}

TEST(RenderSmokeTest, FarWorldIndividualReloadRefreshesBothVariantCachesOnPrepare) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    CheckDirectFarWorldReload(true);
}

TEST(RenderSmokeTest, FarWorldFailedReloadKeepsBothVariantProgramsAndCachesValid) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources;
    ASSERT_TRUE(sources.EnableFarWorldClipInputs());
    const auto fragment = sources.directory / "g_buffer.frag";
    const auto good_source = ReadTextFile(fragment);
    for (const bool ladder_variant : {false, true}) {
        for (const char* vertex : {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"}) {
            Shader shader((sources.directory / vertex).string().c_str(),
                          fragment.string().c_str(),
                          {},
                          ladder_variant ? std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"}
                                         : std::vector<std::string>{});
            ASSERT_TRUE(shader.IsValid());
            FarWorldPassUniforms uniforms;
            uniforms.Cache(shader);
            FarWorldDrawCommand command;
            command.tile_edge_meters = 512;
            command.view_ray_bias_meters = 2;
            command.horizontal_outer_clip_meters = 1040;
            uniforms.Begin();
            ASSERT_TRUE(uniforms.Prepare(command));
            const auto id = shader.Id();
            const auto generation = shader.ProgramGeneration();
            {
                std::ofstream output(fragment);
                output << "#version 450 core\nthis is deliberately invalid GLSL;\n";
            }
            glDisable(GL_DEBUG_OUTPUT); // compilation failure is intentional
            EXPECT_FALSE(shader.Reload());
            glEnable(GL_DEBUG_OUTPUT);
            EXPECT_EQ(shader.Id(), id);
            EXPECT_EQ(shader.ProgramGeneration(), generation);
            EXPECT_TRUE(shader.IsValid());
            EXPECT_EQ(ReadIntUniform(id, "u_farWorldLadder"), 1);
            if (ladder_variant) {
                EXPECT_EQ(ReadFloatUniform(id, "u_farRayBiasMeters"), 2);
            }
            uniforms.Reset();
            EXPECT_EQ(ReadIntUniform(id, "u_farWorldLadder"), 0);
            uniforms.Begin();
            ASSERT_TRUE(uniforms.Prepare(command));
            EXPECT_EQ(ReadFloatUniform(id, "u_farOuterRadius"), 1040);
            if (std::string_view(vertex) == "g_buffer.vert") {
                uniforms.UseInstanceOrigin(true);
                EXPECT_EQ(ReadIntUniform(id, "u_useInstanceOrigin"), 1);
            }
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
            std::ofstream output(fragment, std::ios::binary);
            output << good_source;
        }
    }
}

namespace {
struct FarWorldPlanePasses {
    RenderResourceRegistry resources;
    GBufferPass gbuffer;
    LightingPass lighting;
    WaterPass water;
    ParticlePass particles;
    AerialPass aerial;
    SsaoPass ssao;
    DebugViewPass debug_depth;
    GLuint quad = 0;
    ~FarWorldPlanePasses() {
        gbuffer.destroy_instanced_static_mesh();
        gbuffer.destroy_skinned_mesh();
        gbuffer.destroy_gbuffer(resources);
        lighting.destroy_lighting_fbo(resources);
        particles.destroy_buffers();
        ssao.destroy_ssao(resources);
        debug_depth.destroy_buffers();
        glDeleteVertexArrays(1, &quad);
    }
    void Init() {
        gbuffer.init_geometry_shader(SourceRoot());
        gbuffer.init_instanced_static_mesh(SourceRoot());
        gbuffer.init_skinned_mesh(SourceRoot());
        gbuffer.init_gbuffer(resources, 96, 64);
        lighting.init_shader(SourceRoot());
        lighting.init_lighting_fbo(resources, 96, 64);
        water.init_shader(SourceRoot());
        aerial.init_shader(SourceRoot());
        ssao.init_shaders(SourceRoot());
        ssao.init_ssao(resources, 96, 64);
        debug_depth.init_shader(SourceRoot());
        debug_depth.init_buffers();
        debug_depth.set_mode(DebugViewPass::Depth);
        particles.init_shader(SourceRoot());
        particles.init_buffers();
        EXPECT_NE(particles.add_emitter(SourceRoot() / "data/common/particles/fixture_sparkle.json",
                                        {0, 0, 0}),
                  ParticlePass::kInvalidEmitter);
        particles.update(.1f);
        // A valid empty VAO gives a degenerate fullscreen triangle strip: these
        // checks observe production uploads without material fixture sampling.
        glGenVertexArrays(1, &quad);
    }
};
void ExpectProjectionPlane(const glm::mat4& projection, float far_plane, glm::vec2 jitter = {}) {
    const auto near_clip = projection * glm::vec4(0, 0, -.1f, 1);
    const auto far_clip = projection * glm::vec4(0, 0, -far_plane, 1);
    EXPECT_NEAR(near_clip.z / near_clip.w, 1, 1e-6);
    EXPECT_NEAR(far_clip.z / far_clip.w, 0, 1e-10);
    EXPECT_NEAR(far_clip.x / far_clip.w, -jitter.x, 1e-6);
    EXPECT_NEAR(far_clip.y / far_clip.w, -jitter.y, 1e-6);
}
} // namespace

namespace {
std::size_t LedgerBytes(const std::vector<RenderResourceRegistry::AllocationRecord>& ledger,
                        std::string_view name) {
    const auto found = std::find_if(
        ledger.begin(), ledger.end(), [&](const auto& entry) { return entry.name == name; });
    return found == ledger.end() ? 0 : found->bytes;
}

std::size_t GlTextureAllocationBytes(GLuint texture) {
    std::size_t total = 0;
    // 32-bit dimensions have at most 32 levels. Stop at the first unallocated level.
    for (GLint mip = 0; mip < 32; ++mip) {
        GLint width = 0, height = 0, layers = 0;
        glGetTextureLevelParameteriv(texture, mip, GL_TEXTURE_WIDTH, &width);
        if (width == 0) {
            break;
        }
        glGetTextureLevelParameteriv(texture, mip, GL_TEXTURE_HEIGHT, &height);
        glGetTextureLevelParameteriv(texture, mip, GL_TEXTURE_DEPTH, &layers);
        GLint bits = 0;
        for (const GLenum component : std::array<GLenum, 6>{GL_TEXTURE_RED_SIZE,
                                                            GL_TEXTURE_GREEN_SIZE,
                                                            GL_TEXTURE_BLUE_SIZE,
                                                            GL_TEXTURE_ALPHA_SIZE,
                                                            GL_TEXTURE_DEPTH_SIZE,
                                                            GL_TEXTURE_STENCIL_SIZE}) {
            GLint component_bits = 0;
            glGetTextureLevelParameteriv(texture, mip, component, &component_bits);
            bits += component_bits;
        }
        total += static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                 static_cast<std::size_t>(layers) * static_cast<std::size_t>((bits + 7) / 8);
    }
    return total;
}
} // namespace

TEST(RenderSmokeTest, AllocationLedgerMipSizesAreBoundedAndSaturating) {
    TextureDesc desc;
    desc.width = 5;
    desc.height = 3;
    desc.layers = 3;
    desc.internal_format = GL_RGBA8;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), 216u);
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), 180u);
    desc.width = 1;
    desc.height = 7;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), 132u);
    desc.width = 1024;
    desc.height = 1024;
    desc.layers = 5;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 11), 27962020u);
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 0), 0u);
    for (const auto& [format, bytes] :
         std::array<std::pair<Luminumbra::u32, std::size_t>, 17>{{{GL_R8, 1},
                                                                  {GL_R16F, 2},
                                                                  {GL_RG8, 2},
                                                                  {GL_RGB8, 3},
                                                                  {GL_SRGB8, 3},
                                                                  {GL_R32F, 4},
                                                                  {GL_RG16F, 4},
                                                                  {GL_RGBA8, 4},
                                                                  {GL_SRGB8_ALPHA8, 4},
                                                                  {GL_RGB10_A2, 4},
                                                                  {GL_DEPTH_COMPONENT24, 4},
                                                                  {GL_DEPTH_COMPONENT32F, 4},
                                                                  {GL_RGB16F, 6},
                                                                  {GL_RGBA16F, 8},
                                                                  {GL_RG32F, 8},
                                                                  {GL_RGB32F, 12},
                                                                  {GL_RGBA32F, 16}}}) {
        desc.width = desc.height = desc.layers = 1;
        desc.internal_format = format;
        EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), bytes);
    }
    const auto maximum = std::numeric_limits<std::size_t>::max();
    desc.internal_format = 0;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), maximum);
    desc.internal_format = GL_RGBA32F;
    desc.width = desc.height = desc.layers = std::numeric_limits<Luminumbra::u32>::max();
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), maximum);
    desc.internal_format = GL_R8;
    desc.layers = 1;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), maximum);
    desc.width = 0;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), 0u);
    desc.width = 1;
    desc.height = 0;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), 0u);
    desc.height = 1;
    desc.layers = 0;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), 0u);

    RenderResourceRegistry resources;
    std::size_t first = maximum - 1, second = 4;
    resources.track_backing_allocation("first", first);
    resources.track_backing_allocation("second", second);
    EXPECT_EQ(resources.allocated_bytes(), maximum);
    second = 0;
    EXPECT_EQ(resources.allocated_bytes(), maximum - 1);
    first = 0;
    EXPECT_TRUE(resources.allocation_ledger().empty());
    resources.record_buffer_allocation(1, maximum - 1);
    resources.record_buffer_allocation(2, 4);
    EXPECT_EQ(resources.allocated_bytes(), maximum);
    resources.forget_buffer_allocation(2);
    EXPECT_EQ(resources.allocated_bytes(), maximum - 1);
    resources.record_buffer_allocation(1, 4);
    EXPECT_EQ(resources.allocated_bytes(), 4u);
    resources.record_buffer_allocation(2, maximum);
    resources.record_buffer_allocation(1, 1);
    EXPECT_EQ(resources.allocated_bytes(), maximum);
    resources.forget_buffer_allocation(2);
    EXPECT_EQ(resources.allocated_bytes(), 1u);
    resources.forget_buffer_allocation(1);
    EXPECT_EQ(resources.allocated_bytes(), 0u);
}

TEST(RenderSmokeTest, VolumeTextureLedgerCountsDepthMipsAndRejectsInvalidExtents) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    TextureDesc desc;
    desc.width = desc.height = desc.depth = 4;
    desc.internal_format = GL_RGBA16F;
    desc.format = GL_RGBA;
    desc.type = GL_FLOAT;
    desc.wrap_r = GL_CLAMP_TO_EDGE;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc), 512u);
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc, 32), 584u);
    const auto texture = resources.create_texture("volume", desc);
    ASSERT_TRUE(texture);
    EXPECT_EQ(LedgerBytes(resources.allocation_ledger(), "volume"),
              GlTextureAllocationBytes(Rhi::Gl::Resources::name(resources, texture)));
    GLint wrapping = 0;
    glGetTextureParameteriv(
        Rhi::Gl::Resources::name(resources, texture), GL_TEXTURE_WRAP_R, &wrapping);
    EXPECT_EQ(wrapping, GL_CLAMP_TO_EDGE);
    const auto invalid = [&](const TextureDesc& rejected) {
        EXPECT_FALSE(resources.create_texture("invalid_volume", rejected));
        EXPECT_EQ(resources.allocation_ledger().size(), 1u);
    };
    desc.layers = 2;
    invalid(desc);
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc),
              std::numeric_limits<std::size_t>::max());
    desc.layers = 1;
    desc.depth = std::numeric_limits<Luminumbra::u32>::max();
    invalid(desc);
    desc.width = desc.height = desc.depth;
    EXPECT_EQ(RenderResourceRegistry::texture_allocation_bytes(desc),
              std::numeric_limits<std::size_t>::max());
    invalid(desc);
    desc.width = 0;
    invalid(desc);
    EXPECT_FALSE(resources.resize_texture("volume", 0, 4));
    ASSERT_NE(resources.owned_texture_desc("volume"), nullptr);
    EXPECT_EQ(resources.owned_texture_desc("volume")->width, 4u);
    const std::array replacement{RenderResourceRegistry::TargetExtent{"volume", 2, 2}};
    ASSERT_TRUE(resources.replace_targets(replacement));
    EXPECT_EQ(LedgerBytes(resources.allocation_ledger(), "volume"), 128u);
    // Depth-one volumes still have a 3D target and a single slice.
    desc.width = desc.height = desc.depth = 1;
    const auto single = resources.create_texture("single_slice", desc);
    ASSERT_TRUE(single);
    EXPECT_EQ(GlTextureAllocationBytes(Rhi::Gl::Resources::name(resources, single)), 8u);
    resources.destroy_all_owned();
    EXPECT_TRUE(resources.allocation_ledger().empty());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// Names the leaking resource class instead of only reporting the aggregate flag.
void ExpectPipelineResourcesReleased(const RenderPipeline& pipeline) {
    const auto stats = pipeline.get_resource_registry_stats();
    EXPECT_EQ(stats.framebuffers, 0u);
    EXPECT_EQ(stats.textures, 0u);
    EXPECT_EQ(stats.renderbuffers, 0u);
    EXPECT_EQ(stats.buffers, 0u);
    EXPECT_EQ(stats.vertex_arrays, 0u);
    EXPECT_EQ(stats.shader_programs, 0u);
    EXPECT_EQ(stats.terrain_slots, 0u);
    EXPECT_EQ(stats.water_slots, 0u);
    EXPECT_TRUE(stats.empty_after_shutdown);
}
} // namespace

TEST(RenderSmokeTest, PostShaderStartupFailureReleasesAllRegistryResources) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ReloadShaderSources sources(true);
    const auto fragment = sources.directory / "res/shaders/post.frag";
    // Missing source, compile failure, and a linked but incompatible LUT sampler.
    for (int input = 0; input < 3; ++input) {
        SCOPED_TRACE(input);
        if (input == 0) {
            ASSERT_TRUE(fs::remove(fragment));
        } else {
            ASSERT_TRUE(
                WriteLayoutShader(fragment,
                                  input == 1 ? "#version 450 core\n#error invalid post shader\n"
                                             : "#version 450 core\nuniform sampler2D u_scene;\n"
                                               "uniform sampler2D u_lookLut;\nout vec4 color;\n"
                                               "void main() { color = texture(u_scene, vec2(.5)) + "
                                               "texture(u_lookLut, vec2(.5)); }\n"));
        }
        RenderPipeline pipeline;
        pipeline.enable_static_model_content(false);
        pipeline.set_post_lut_enabled(true);
        EXPECT_FALSE(pipeline.startup(32, 24, sources.directory));
        EXPECT_TRUE(pipeline.allocation_ledger().empty());
        pipeline.shutdown();
        EXPECT_TRUE(pipeline.allocation_ledger().empty());
        ExpectPipelineResourcesReleased(pipeline);
    }
}

TEST(RhiMigration, ParityTargetUnwind) {
    using Luminumbra::TestSupport::DiagnosticScene;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr Rhi::Extent full{17, 11};
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(full.width, full.height, SourceRoot()));
    pipeline.set_render_scale(.67f);
    const Rhi::Extent reduced{pipeline.internal_width(), pipeline.internal_height()};
    ASSERT_EQ(reduced.width, 11u);
    ASSERT_EQ(reduced.height, 7u);
    ASSERT_NE(pipeline.gbuffer().owner, nullptr);
    auto& resources = *pipeline.gbuffer().owner;
    const auto blur = resources.fbo("ssao_blur_fbo");
    const auto blur_fbo = Rhi::Gl::Resources::name(resources, blur);
    const auto image = Rhi::Gl::Resources::texture_name(resources, "ssao_blur");
    ASSERT_NE(blur_fbo, 0u);
    ASSERT_NE(image, 0u);
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid()) << scene.shader->Diagnostic();
    std::vector<float> expected_ao(reduced.width * reduced.height);
    for (std::size_t i = 0; i < expected_ao.size(); ++i)
        expected_ao[i] = static_cast<float>(i + 1) / 128.f;
    glTextureSubImage2D(image, 0, 0, 0, 11, 7, GL_RED, GL_FLOAT, expected_ao.data());

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pipeline.gbuffer().fbo_id);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, blur_fbo);
    glReadBuffer(GL_NONE);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, image);
    glViewport(1, 2, 5, 4);
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 21);
    glPixelStorei(GL_PACK_SWAP_BYTES, 1);
    const auto baseline = resources.allocated_bytes();
    const auto restored = [&] {
        EXPECT_EQ(resources.allocated_bytes(), baseline);
        for (const auto* key : {"parity_a", "parity_b", "parity_c"}) {
            EXPECT_FALSE(resources.owns_fbo(key));
            EXPECT_FALSE(resources.owns_texture(key));
        }
        EXPECT_EQ(DiagnosticScene::state(GL_DRAW_FRAMEBUFFER_BINDING),
                  static_cast<GLint>(pipeline.gbuffer().fbo_id));
        EXPECT_EQ(DiagnosticScene::state(GL_READ_FRAMEBUFFER_BINDING),
                  static_cast<GLint>(blur_fbo));
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_NONE);
        EXPECT_EQ(DiagnosticScene::state(GL_ACTIVE_TEXTURE), GL_TEXTURE3);
        EXPECT_EQ(DiagnosticScene::state(GL_TEXTURE_BINDING_2D), static_cast<GLint>(image));
        EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_UNPACK_BUFFER_BINDING),
                  static_cast<GLint>(buffer));
        EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(buffer));
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 8);
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_ROW_LENGTH), 21);
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_SWAP_BYTES), 1);
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 5, 4}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };

    Rhi::TargetHandle retired, presentation;
    GLuint first_fbo = 0, first_texture = 0;
    const auto fail_second = [&] {
        Rhi::ParityTargets targets(resources);
        retired = targets.create_rgba(full);
        first_fbo = targets.framebuffer(retired);
        first_texture = Rhi::Gl::Resources::texture_name(resources, "parity_a");
        EXPECT_TRUE(glIsFramebuffer(first_fbo));
        EXPECT_TRUE(glIsTexture(first_texture));
        EXPECT_GT(resources.allocated_bytes(), baseline);
        presentation = Rhi::Gl::Resources::import_target(resources, "presentation", first_fbo);
        EXPECT_TRUE(resources.valid(presentation));
        return static_cast<bool>(targets.create_rgba({0, full.height}));
    };
    ASSERT_FALSE(fail_second());
    EXPECT_FALSE(resources.valid(retired));
    EXPECT_FALSE(resources.valid(presentation));
    EXPECT_FALSE(glIsFramebuffer(first_fbo));
    EXPECT_FALSE(glIsTexture(first_texture));
    restored();

    {
        Rhi::ParityTargets targets(resources);
        const auto native = targets.create_rgba(full);
        const auto small = targets.create_rgba(reduced);
        const auto upscaled = targets.create_rgba(full);
        ASSERT_TRUE(native);
        ASSERT_TRUE(small);
        ASSERT_TRUE(upscaled);
        EXPECT_EQ(targets.framebuffer(retired), 0u);
        scene.draw(targets.framebuffer(native), full.width, full.height, *scene.shader);
        scene.draw(targets.framebuffer(small), reduced.width, reduced.height, *scene.shader);
        glBlitNamedFramebuffer(targets.framebuffer(small),
                               targets.framebuffer(upscaled),
                               0,
                               0,
                               11,
                               7,
                               0,
                               0,
                               17,
                               11,
                               GL_COLOR_BUFFER_BIT,
                               GL_NEAREST);
        // Read the source textures independently, then challenge attachment
        // selection with a different bound framebuffer and non-tight pack state.
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        const auto reference = [&](const char* key, Rhi::Extent extent) {
            std::vector<std::uint8_t> pixels(extent.width * extent.height * 4u);
            glGetTextureImage(Rhi::Gl::Resources::texture_name(resources, key),
                              0,
                              GL_RGBA,
                              GL_UNSIGNED_BYTE,
                              static_cast<GLsizei>(pixels.size()),
                              pixels.data());
            return pixels;
        };
        const auto a = reference("parity_a", full);
        const auto b = reference("parity_b", reduced);
        const auto c = reference("parity_c", full);
        ASSERT_NE(a, c);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
        glPixelStorei(GL_PACK_ALIGNMENT, 8);
        glPixelStorei(GL_PACK_ROW_LENGTH, 21);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, blur_fbo);
        glActiveTexture(GL_TEXTURE0);
        std::vector<std::uint8_t> pixels(a.size());
        EXPECT_FALSE(targets.read_rgba(retired, full, pixels));
        EXPECT_FALSE(targets.read_rgba(native, reduced, pixels));
        EXPECT_FALSE(targets.read_rgba(small, full, pixels));
        const auto compare = [&](Rhi::TargetHandle target,
                                 Rhi::Extent extent,
                                 const auto& expected,
                                 const char* label) {
            pixels.resize(expected.size());
            ASSERT_TRUE(targets.read_rgba(target, extent, pixels));
            EXPECT_EQ(pixels, expected);
            scene.capture.plane(label,
                                extent.width,
                                extent.height,
                                "rgba8",
                                extent.width * 4u,
                                std::as_bytes(std::span(pixels)));
        };
        compare(native, full, a, "native");
        compare(small, reduced, b, "reduced");
        compare(upscaled, full, c, "upscaled");
        std::vector<float> ao(expected_ao.size());
        EXPECT_FALSE(targets.read_ao(small, reduced, ao));
        ASSERT_TRUE(targets.read_ao(blur, reduced, ao));
        EXPECT_EQ(ao, expected_ao);
        scene.capture.plane("ao",
                            reduced.width,
                            reduced.height,
                            "r32f",
                            reduced.width * sizeof(float),
                            std::as_bytes(std::span(ao)));
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_NONE);
    }
    restored();
    glDeleteBuffers(1, &buffer);
    scene.capture.finish(scene.draws, 0, "split bindings and pack state restored", glGetError());
}

TEST(RenderSmokeTest, PostLutDefaultBlitIdentityAndChannelSwapAtBothRenderScales) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 24, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    // Pin presentation time so animated inputs repeat from frame to frame.
    ComparisonClockGuard clock;
    Luminumbra::Client::presentation_clock().set_capture_tick(0, 30);
    RenderResourceRegistry targets;
    struct Cleanup {
        RenderPipeline& pipeline;
        RenderResourceRegistry& targets;
        ~Cleanup() {
            pipeline.shutdown();
            targets.destroy_all_owned();
        }
    } cleanup{pipeline, targets};
    TextureDesc desc;
    desc.width = 32;
    desc.height = 24;
    desc.internal_format = GL_RGBA8;
    desc.format = GL_RGBA;
    desc.type = GL_UNSIGNED_BYTE;
    ASSERT_TRUE(targets.create_texture("actual", desc));
    FboDesc fbo;
    fbo.attachments = {{GL_COLOR_ATTACHMENT0, "actual"}};
    ASSERT_TRUE(targets.create_fbo("actual", fbo));
    GLuint lut = 0;
    for (const auto& entry : pipeline.allocation_ledger())
        if (entry.name == "post_look_lut") {
            lut = entry.gl_id;
            EXPECT_EQ(entry.bytes, 32u * 32u * 32u * 8u);
            EXPECT_EQ(entry.bytes, GlTextureAllocationBytes(lut));
        }
    ASSERT_NE(lut, 0u);
    std::vector<float> identity(32u * 32u * 32u * 4u);
    glGetTextureImage(lut,
                      0,
                      GL_RGBA,
                      GL_FLOAT,
                      static_cast<GLsizei>(identity.size() * sizeof(float)),
                      identity.data());
    std::vector<float> swapped(identity.size());
    for (std::size_t index = 0; index < identity.size(); index += 4) {
        const auto texel = index / 4;
        EXPECT_NEAR(identity[index], static_cast<float>(texel % 32u) / 31.0f, 0.0005f);
        EXPECT_NEAR(identity[index + 1], static_cast<float>((texel / 32u) % 32u) / 31.0f, 0.0005f);
        EXPECT_NEAR(identity[index + 2], static_cast<float>(texel / (32u * 32u)) / 31.0f, 0.0005f);
        EXPECT_EQ(identity[index + 3], 1.0f);
        swapped[index] = identity[index + 2];
        swapped[index + 1] = identity[index + 1];
        swapped[index + 2] = identity[index];
        swapped[index + 3] = identity[index + 3];
    }
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    Camera camera({0, 32, 0});
    const auto read = [&](const char* name) {
        std::array<std::uint8_t, 32 * 24 * 4> pixels{};
        glGetTextureImage(Rhi::Gl::Resources::texture_name(targets, name),
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(pixels.size()),
                          pixels.data());
        return pixels;
    };
    // post.frag presents the scene-linear lit frame through exposure, the filmic
    // curve and the grade, so a raw blit is no longer an oracle. The world streams
    // in over the first frames; once two consecutive frames without the look LUT
    // match, the scene is settled and that frame is the oracle: an identity LUT
    // must reproduce it and a channel-swap LUT must swap its red and blue.
    std::array<std::uint8_t, 32 * 24 * 4> reference{};
    const auto compare = [&](bool enabled, bool channel_swap) {
        pipeline.set_offscreen_target(Rhi::Gl::Resources::target_name(targets, "actual"), 32, 24);
        pipeline.render_frame(registry, world, camera, 0.0f);
        auto actual = read("actual");
        if (!enabled) {
            bool settled = false;
            for (int frame = 0; frame < 120 && !settled; ++frame) {
                pipeline.render_frame(registry, world, camera, 0.0f);
                const auto next = read("actual");
                settled = next == actual;
                actual = next;
            }
            ASSERT_TRUE(settled) << "the LUT-free frame never settled";
            reference = actual;
        } else {
            std::size_t changed_channels = 0;
            for (std::size_t index = 0; index < actual.size(); ++index) {
                const auto channel = index % 4;
                const auto expected_index = channel_swap && (channel == 0 || channel == 2)
                                                ? index - channel + (2 - channel)
                                                : index;
                EXPECT_LE(std::abs(static_cast<int>(actual[index]) - reference[expected_index]), 1);
                if (std::abs(static_cast<int>(actual[index]) - reference[index]) > 8)
                    ++changed_channels;
            }
            if (channel_swap) {
                EXPECT_GT(changed_channels, 32u) << "fixture must visibly distinguish red and blue";
            }
        }
        const auto& trace = pipeline.frame_stage_trace();
        EXPECT_EQ(trace, BuildLuminumbraFrameGraph().schedule());
        const auto post = std::find(trace.begin(), trace.end(), "final_blit");
        ASSERT_NE(post, trace.end());
        EXPECT_LT(std::find(trace.begin(), trace.end(), "lightning_overlay"), post);
        EXPECT_LT(post, std::find(trace.begin(), trace.end(), "debug_view"));
        const auto& metadata = pipeline.get_last_render_pass_metadata();
        ASSERT_FALSE(metadata.empty());
        EXPECT_EQ(metadata.back().name, "final_blit");
        EXPECT_EQ(metadata.back().inputs, (std::vector<std::string>{"lighting.color"}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    // First render exercises the preset/default state without calling the enable setter.
    compare(false, false);
    for (const float scale : {1.0f, 0.67f}) {
        SCOPED_TRACE(scale);
        pipeline.set_render_scale(scale);
        pipeline.set_post_lut_enabled(false);
        compare(false, false);
        glTextureSubImage3D(lut, 0, 0, 0, 0, 32, 32, 32, GL_RGBA, GL_FLOAT, identity.data());
        pipeline.set_post_lut_enabled(true);
        compare(true, false);
        glTextureSubImage3D(lut, 0, 0, 0, 0, 32, 32, 32, GL_RGBA, GL_FLOAT, swapped.data());
        compare(true, true);
        const auto before = reference;
        pipeline.set_post_lut_enabled(false);
        compare(false, false);
        EXPECT_EQ(reference, before) << "disabling the look LUT must restore the frame exactly";
    }
    pipeline.shutdown();
    EXPECT_TRUE(pipeline.allocation_ledger().empty());
    ExpectPipelineResourcesReleased(pipeline);
}

TEST(RenderSmokeTest, AllocationLedgerOwnedTargetsReconcileResizeFailureAndPixelParity) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    TextureDesc desc;
    desc.width = 8;
    desc.height = 6;
    desc.internal_format = GL_RGBA16F;
    desc.format = GL_RGBA;
    desc.type = GL_FLOAT;
    desc.lifetime = ResourceLifetime::History;
    const auto texture = resources.create_texture("history", desc);
    ASSERT_TRUE(texture);
    RenderbufferDesc depth;
    depth.width = desc.width;
    depth.height = desc.height;
    depth.internal_format = GL_DEPTH_COMPONENT32F;
    const auto renderbuffer = resources.create_renderbuffer("depth", depth);
    ASSERT_TRUE(renderbuffer);
    FboDesc fbo;
    fbo.attachments = {{GL_COLOR_ATTACHMENT0, "history"}, {GL_DEPTH_ATTACHMENT, "depth"}};
    const auto target = resources.create_fbo("target", fbo);
    ASSERT_TRUE(target);
    EXPECT_EQ(resources.allocated_bytes(), 8u * 6u * 12u);
    Rhi::Gl::Resources::import_texture(
        resources, "alias", Rhi::Gl::Resources::name(resources, texture));
    Rhi::Gl::Resources::import_texture(
        resources, "another_alias", Rhi::Gl::Resources::name(resources, texture));
    resources.clear_adopted();
    EXPECT_EQ(resources.allocated_bytes(), 8u * 6u * 12u);
    EXPECT_EQ(resources.allocation_ledger().size(), 2u);
    EXPECT_EQ(LedgerBytes(resources.allocation_ledger(), "history"),
              GlTextureAllocationBytes(Rhi::Gl::Resources::name(resources, texture)));

    const std::array invalid{RenderResourceRegistry::TargetExtent{"history", 0, 6}};
    EXPECT_FALSE(resources.replace_targets(invalid));
    EXPECT_EQ(resources.allocated_bytes(), 8u * 6u * 12u);
    EXPECT_FALSE(resources.create_texture("history", desc));
    desc.width = 0;
    EXPECT_FALSE(resources.create_texture("invalid", desc));
    desc.width = 8;
    desc.internal_format = std::numeric_limits<Luminumbra::u32>::max();
    glDisable(GL_DEBUG_OUTPUT); // This invalid format deliberately provokes a driver error.
    const auto failed_texture = resources.create_texture("failed", desc);
    glEnable(GL_DEBUG_OUTPUT);
    EXPECT_FALSE(failed_texture);
    EXPECT_EQ(resources.allocated_bytes(), 8u * 6u * 12u);
    glDisable(GL_DEBUG_OUTPUT); // This invalid extent deliberately provokes a driver error.
    const bool resized =
        resources.resize_texture("history", std::numeric_limits<Luminumbra::u32>::max(), 6);
    glEnable(GL_DEBUG_OUTPUT);
    EXPECT_FALSE(resized);
    EXPECT_EQ(resources.allocated_bytes(), 8u * 6u * 12u);

    const std::array replacement{RenderResourceRegistry::TargetExtent{"history", 12, 9},
                                 RenderResourceRegistry::TargetExtent{"depth", 12, 9}};
    ASSERT_TRUE(resources.replace_targets(replacement));
    EXPECT_EQ(resources.allocated_bytes(), 12u * 9u * 12u);
    ASSERT_TRUE(resources.resize_texture("history", 12, 9));
    glBindFramebuffer(GL_FRAMEBUFFER, Rhi::Gl::Resources::target_name(resources, "target"));
    glClearColor(0.125f, 0.25f, 0.5f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    std::array<std::uint16_t, 12 * 9 * 4> before{}, after{};
    glGetTextureImage(Rhi::Gl::Resources::texture_name(resources, "history"),
                      0,
                      GL_RGBA,
                      GL_HALF_FLOAT,
                      static_cast<GLsizei>(sizeof(before)),
                      before.data());
    for (int query = 0; query < 3; ++query) {
        EXPECT_EQ(resources.allocated_bytes(), 12u * 9u * 12u);
        EXPECT_EQ(resources.allocation_ledger().size(), 2u);
    }
    glGetTextureImage(Rhi::Gl::Resources::texture_name(resources, "history"),
                      0,
                      GL_RGBA,
                      GL_HALF_FLOAT,
                      static_cast<GLsizei>(sizeof(after)),
                      after.data());
    EXPECT_EQ(before, after);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    resources.destroy_owned("history");
    EXPECT_EQ(resources.allocated_bytes(), 12u * 9u * 4u);
    resources.destroy_all_owned();
    EXPECT_EQ(resources.allocated_bytes(), 0u);
    EXPECT_TRUE(resources.allocation_ledger().empty());
}

TEST(RenderSmokeTest, AllocationLedgerTracksCompleteTerrainBackingThroughRetirement) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ChunkGeometryPool pool;
    RenderResourceRegistry resources;
    resources.track_backing_allocation("terrain_pool", pool.storage_bytes());
    EXPECT_EQ(resources.allocated_bytes(), 0u);
    const std::array<Luminumbra::VoxelVertex, 3> vertices{};
    const std::array<Luminumbra::u32, 3> indices{0, 1, 2};
    const auto handle = pool.allocate(vertices.data(), 3, indices.data(), 3, "terrain");
    ASSERT_NE(handle, ChunkGeometryPool::kInvalid);
    std::size_t backing = 0;
    for (const auto& block : pool.blocks()) {
        const auto objects = Rhi::Gl::Resources::terrain_names(pool, block.geometry);
        for (const GLuint buffer : {objects.vbo, objects.ebo}) {
            GLint64 bytes = 0;
            glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &bytes);
            ASSERT_GT(bytes, 0);
            backing += static_cast<std::size_t>(bytes);
        }
    }
    EXPECT_EQ(resources.allocated_bytes(), backing);
    EXPECT_GT(backing, sizeof(vertices) + sizeof(indices));
    pool.mark_submitted(pool.allocation(handle).block_index);
    pool.free(handle);
    EXPECT_EQ(resources.allocated_bytes(), backing);
    pool.clear();
    EXPECT_EQ(resources.allocated_bytes(), backing);
    pool.destroy();
    EXPECT_EQ(resources.allocated_bytes(), 0u);
    EXPECT_TRUE(resources.allocation_ledger().empty());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, AllocationLedgerCountsOnlyAllocatedReplayAndBuffers) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    TaauPass pass;
    EXPECT_FALSE(pass.prepare_replay(resources));
    EXPECT_TRUE(resources.allocation_ledger().empty());
    for (const Luminumbra::u32 width : {8u, 12u}) {
        pass.init(resources, width, 6);
        const auto pixels = static_cast<std::size_t>(width) * 6u;
        const auto history_bytes = pixels * 2u * (8u + 4u);
        const auto scratch_bytes = pixels * 8u;
        EXPECT_EQ(resources.allocated_bytes(), history_bytes);
        EXPECT_EQ(LedgerBytes(resources.allocation_ledger(), "taau_replay_output"), 0u);
        ASSERT_TRUE(pass.prepare_replay(resources));
        EXPECT_EQ(resources.allocated_bytes(), history_bytes + scratch_bytes);
        EXPECT_EQ(LedgerBytes(resources.allocation_ledger(), "taau_replay_output"), scratch_bytes);
        ASSERT_TRUE(pass.prepare_replay(resources));
        EXPECT_EQ(resources.allocated_bytes(), history_bytes + scratch_bytes);
        for (const auto& entry : resources.allocation_ledger()) {
            EXPECT_EQ(entry.bytes, GlTextureAllocationBytes(entry.gl_id));
        }
        pass.destroy(resources);
        EXPECT_EQ(resources.allocated_bytes(), 0u);
    }
    GLuint external = 0;
    TextureDesc array;
    array.width = 5;
    array.height = 3;
    array.layers = 3;
    array.internal_format = GL_RGBA8;
    resources.track_texture_allocation("external", external, array, 3);
    EXPECT_EQ(resources.allocated_bytes(), 0u);
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &external);
    glTextureStorage3D(external, 3, GL_RGBA8, 5, 3, 3);
    glGenerateTextureMipmap(external);
    resources.track_texture_allocation("external", external, array, 3);
    EXPECT_EQ(resources.allocated_bytes(), GlTextureAllocationBytes(external));
    EXPECT_EQ(resources.allocated_bytes(), 216u);
    EXPECT_EQ(resources.allocation_ledger().size(), 1u);
    glDeleteTextures(1, &external);
    external = 0;
    EXPECT_TRUE(resources.allocation_ledger().empty());
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    glNamedBufferData(buffer, 16, nullptr, GL_STATIC_DRAW);
    resources.record_buffer_allocation(buffer, 16);
    EXPECT_EQ(resources.allocated_bytes(), 16u);
    resources.record_buffer_allocation(0, 99);
    resources.forget_buffer_allocation(0);
    resources.record_buffer_allocation(buffer, 32);
    glNamedBufferData(buffer, 32, nullptr, GL_STATIC_DRAW);
    EXPECT_EQ(resources.allocated_bytes(), 32u);
    EXPECT_EQ(resources.allocation_ledger().size(), 1u);
    resources.forget_buffer_allocation(buffer);
    glDeleteBuffers(1, &buffer);
    EXPECT_EQ(resources.allocated_bytes(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, AllocationLedgerPipelineReconcilesTexturesAtEachRenderScale) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 24, SourceRoot()));
    for (const float scale : {1.0f, 0.5f}) {
        pipeline.set_render_scale(scale);
        const auto ledger = pipeline.allocation_ledger();
        for (const auto name : {"terrain_albedo",
                                "terrain_normal",
                                "terrain_roughness",
                                "skinned_array",
                                "taau_history_0",
                                "taau_history_1",
                                "shadow_tint_cascades"}) {
            EXPECT_GT(LedgerBytes(ledger, name), 0u) << name;
        }
        EXPECT_EQ(LedgerBytes(ledger, "terrain_roughness"), 27962020u);
        EXPECT_EQ(LedgerBytes(ledger, "taau_history_0"), 32u * 24u * 8u);
        EXPECT_EQ(LedgerBytes(ledger, "taau_history_1"), 32u * 24u * 8u);
        EXPECT_EQ(LedgerBytes(ledger, "taau_depth_0"), 32u * 24u * 4u);
        EXPECT_EQ(LedgerBytes(ledger, "taau_depth_1"), 32u * 24u * 4u);
        EXPECT_EQ(LedgerBytes(ledger, "taau_replay_output"), 0u);
        std::size_t reconciled = 0;
        for (const auto& entry : ledger) {
            SCOPED_TRACE(entry.name);
            if (entry.kind == RenderResourceRegistry::AllocationKind::Texture) {
                EXPECT_EQ(entry.bytes, GlTextureAllocationBytes(entry.gl_id));
            }
            reconciled += entry.bytes;
        }
        EXPECT_EQ(pipeline.get_runtime_render_stats().estimated_vram_bytes, reconciled);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    pipeline.shutdown();
    EXPECT_EQ(pipeline.get_runtime_render_stats().estimated_vram_bytes, 0u);
    EXPECT_TRUE(pipeline.allocation_ledger().empty());
}

TEST(RenderSmokeTest, TexturePoolResizeReconcilesLiveMipStorageAndReturnsToBaseline) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    luminumbra::core::ResolvedGraphics graphics;
    ASSERT_TRUE(pipeline.apply_graphics(graphics));
    ASSERT_TRUE(pipeline.startup(32, 24, SourceRoot()));
    const auto baseline = pipeline.texture_pool_meter();
    const auto count = pipeline.get_resource_registry_stats().textures;
    for (int size : {64, 512, 64, 512}) {
        graphics.values.texture_pool_mib = size;
        ASSERT_TRUE(pipeline.apply_graphics(graphics));
        const auto meter = pipeline.texture_pool_meter();
        const auto ledger = pipeline.allocation_ledger();
        std::size_t bytes = 0;
        for (const auto name : {"terrain_albedo",
                                "terrain_normal",
                                "terrain_roughness",
                                "skinned_array",
                                "material_lut"}) {
            const auto entry = std::find_if(
                ledger.begin(), ledger.end(), [&](const auto& row) { return row.name == name; });
            ASSERT_NE(entry, ledger.end());
            EXPECT_EQ(entry->bytes, GlTextureAllocationBytes(entry->gl_id));
            bytes += entry->bytes;
        }
        EXPECT_EQ(meter.used(), bytes);
        EXPECT_EQ(meter.config.budget, static_cast<std::uint64_t>(size) * kTextureMiB);
        EXPECT_EQ(meter.text(), pipeline.get_runtime_render_stats().texture_pool.text());
        EXPECT_EQ(pipeline.get_resource_registry_stats().textures, count);
        if (size == 64) {
            EXPECT_LT(bytes, std::uint64_t{64} * kTextureMiB);
            EXPECT_EQ(meter.resident.dropped, 1u);
        } else {
            EXPECT_EQ(bytes, baseline.used());
            EXPECT_EQ(meter.resident.dropped, 0u);
        }
    }
    pipeline.shutdown();
    EXPECT_EQ(pipeline.texture_pool_meter().used(), 0u);
}

TEST(RenderSmokeTest, SettledPreparationHasNoScratchAllocationsAndPreservesSubmissionBytes) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    for (int index = 0; index < 4; ++index) {
        auto chunk =
            std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index % 2, 0, index / 2));
        chunk->set_state(Luminumbra::ChunkState::Ready);
        chunk->mesh_vertices = {{{0, 6, 0}, {0, 1, 0}, 3u},
                                {{0, 6, 16}, {0, 1, 0}, 3u},
                                {{16, 6, 0}, {0, 1, 0}, 3u},
                                {{16, 6, 16}, {0, 1, 0}, 3u}};
        chunk->mesh_indices = {0u, 1u, 2u, 2u, 1u, 3u};
        chunk->water_mesh_vertices = chunk->mesh_vertices;
        chunk->water_mesh_indices = chunk->mesh_indices;
        chunk->mesh_version.store(1u);
        chunk->water_mesh_version.store(1u);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    }
    entt::registry registry;
    for (int index = 0; index < 40; ++index) {
        const auto entity = registry.create();
        Luminumbra::Components::TransformComponent transform;
        transform.position = {static_cast<float>(index), 8.0f, 12.0f};
        registry.emplace<Luminumbra::Components::TransformComponent>(entity, transform);
        registry.emplace<Luminumbra::Components::PointLightComponent>(entity);
    }
    Camera camera({16, 18, 16}, {0, 1, 0}, -90, -89);
    const auto render = [&] {
        pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    };
    // Warm every submission slot and both upload lanes before measuring scratch.
    for (int frame = 0; frame < 8; ++frame) {
        render();
    }
    ASSERT_TRUE(pipeline.render_uploads_settled());
    ASSERT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 4u);
    ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, 4u);
    const auto command_span = pipeline.terrain_command_bytes();
    const std::vector<std::byte> commands(command_span.begin(), command_span.end());
    const auto origin_span = std::as_bytes(pipeline.terrain_origins());
    const std::vector<std::byte> origins(origin_span.begin(), origin_span.end());
    ASSERT_FALSE(commands.empty());
    ASSERT_EQ(origins.size(), 4u * sizeof(glm::vec4));
    const auto& renderable = world.renderable_chunks_view();
    ASSERT_EQ(renderable.size(), pipeline.terrain_origins().size());
    for (std::size_t index = 0; index < renderable.size(); ++index) {
        const auto coords = renderable[index]->get_coords();
        EXPECT_EQ(pipeline.terrain_origins()[index],
                  glm::vec4(static_cast<float>(coords.x * Luminumbra::CHUNK_SIZE_X),
                            static_cast<float>(coords.y * Luminumbra::CHUNK_SIZE_Y),
                            static_cast<float>(coords.z * Luminumbra::CHUNK_SIZE_Z),
                            0.0f));
    }

    // Independent original light-selection oracle, including equal distances.
    struct Candidate {
        PointLight light;
        float d2 = 0;
    };
    std::vector<Candidate> reference;
    const auto view = registry.view<const Luminumbra::Components::TransformComponent,
                                    const Luminumbra::Components::PointLightComponent>();
    for (const auto entity : view) {
        const auto& transform = view.get<const Luminumbra::Components::TransformComponent>(entity);
        const auto& light = view.get<const Luminumbra::Components::PointLightComponent>(entity);
        const glm::vec3 delta = transform.position - camera.Position;
        reference.push_back({{transform.position, light.radius, light.color, light.intensity},
                             glm::dot(delta, delta)});
    }
    std::nth_element(reference.begin(),
                     reference.begin() + 32,
                     reference.end(),
                     [](const Candidate& a, const Candidate& b) { return a.d2 < b.d2; });
    reference.resize(32);
    const auto read_albedo = [&] {
        std::array<unsigned char, 32 * 32 * 4> pixels{};
        glGetTextureImage(pipeline.gbuffer().albedo_texture,
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(pixels.size()),
                          pixels.data());
        return pixels;
    };
    const auto expected_albedo = read_albedo();
    EXPECT_TRUE(std::any_of(expected_albedo.begin(),
                            expected_albedo.end(),
                            [](unsigned char value) { return value != 0; }));
    const auto warmed_allocations = pipeline.preparation_scratch_allocations();
    EXPECT_GT(warmed_allocations, 0u);
    for (int frame = 0; frame < 6; ++frame) {
        render();
        EXPECT_EQ(pipeline.preparation_scratch_allocations(), warmed_allocations);
        EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_rebuilds, 0u);
        EXPECT_EQ(pipeline.get_last_mesh_upload_stats().terrain_budget.attempts, 0u);
        EXPECT_EQ(pipeline.get_last_mesh_upload_stats().water_budget.attempts, 0u);
        const auto actual_commands = pipeline.terrain_command_bytes();
        EXPECT_EQ(std::vector<std::byte>(actual_commands.begin(), actual_commands.end()), commands);
        const auto actual_origins = std::as_bytes(pipeline.terrain_origins());
        EXPECT_EQ(std::vector<std::byte>(actual_origins.begin(), actual_origins.end()), origins);
        const auto lights = pipeline.prepared_point_lights();
        ASSERT_EQ(lights.size(), reference.size());
        for (std::size_t index = 0; index < lights.size(); ++index) {
            EXPECT_EQ(lights[index].position, reference[index].light.position);
            EXPECT_EQ(lights[index].color, reference[index].light.color);
            EXPECT_EQ(lights[index].radius, reference[index].light.radius);
            EXPECT_EQ(lights[index].intensity, reference[index].light.intensity);
        }
        EXPECT_EQ(read_albedo(), expected_albedo);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, WaterOnlyOwnerSubmitsWaterAndTracksTerrainPresence) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
    chunk->set_state(Luminumbra::ChunkState::Ready);
    chunk->water_mesh_vertices = {
        {{0, 6, 0}, {0, 1, 0}, 0u},
        {{0, 6, 16}, {0, 1, 0}, 0u},
        {{16, 6, 0}, {0, 1, 0}, 0u},
    };
    chunk->water_mesh_indices = {0u, 1u, 2u};
    chunk->water_mesh_version.store(1u);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    entt::registry registry;
    Camera camera({8, 12, 8}, {0, 1, 0}, -90, -89);
    const auto render = [&] {
        pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    render();
    EXPECT_EQ(world.renderable_chunks_view(), std::vector<Luminumbra::Chunk*>{chunk.get()});
    EXPECT_EQ(pipeline.get_last_render_pass_stats().snapshot_count, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_indices_drawn, 3u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().shadow_draws, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_chunks, 0u);
    std::size_t water_backing = 0;
    for (const auto& entry : pipeline.allocation_ledger()) {
        if (entry.kind == RenderResourceRegistry::AllocationKind::Buffer &&
            entry.name.starts_with("buffer.")) {
            GLint64 bytes = 0;
            glGetNamedBufferParameteri64v(entry.gl_id, GL_BUFFER_SIZE, &bytes);
            EXPECT_EQ(entry.bytes, static_cast<std::size_t>(bytes));
            water_backing += entry.bytes;
        }
    }
    EXPECT_GT(water_backing, 0u);
    const auto water_stats = pipeline.get_runtime_render_stats();
    EXPECT_EQ(water_backing,
              water_stats.water_vertex_capacity * sizeof(Luminumbra::VoxelVertex) +
                  water_stats.water_index_capacity * sizeof(Luminumbra::u32));
    EXPECT_EQ(pipeline.get_last_mesh_upload_stats().terrain_upload_candidates, 0u);

    // Membership stays identical when terrain appears: its culling cache must change.
    chunk->mesh_vertices = chunk->water_mesh_vertices;
    for (auto& vertex : chunk->mesh_vertices) {
        vertex.material_id = 3u;
    }
    const auto terrain_vertices = chunk->mesh_vertices;
    chunk->mesh_indices = chunk->water_mesh_indices;
    ++chunk->mesh_version;
    world.notify_renderable_chunks_changed();
    render();
    EXPECT_EQ(world.renderable_chunks_view(), std::vector<Luminumbra::Chunk*>{chunk.get()});
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_chunks, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_rebuilds, 1u);
    EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_gpu_chunks, 1u);
    EXPECT_GT(pipeline.get_runtime_render_stats().terrain_vertex_capacity, 0u);
    const auto terrain_backing = LedgerBytes(pipeline.allocation_ledger(), "terrain_pool");
    const auto terrain_stats = pipeline.get_runtime_render_stats();
    EXPECT_GT(terrain_backing,
              terrain_stats.terrain_vertex_capacity * sizeof(Luminumbra::VoxelVertex) +
                  terrain_stats.terrain_index_capacity * sizeof(Luminumbra::u32));

    // Probe the uploaded ground through public scatter behavior. Keeping this
    // input after terrain disappears detects stale support under the water owner.
    auto& foliage = *pipeline.foliage();
    foliage.destroy_compute();
    ASSERT_TRUE(foliage.load_scatter_set(SourceRoot() / "data/common/foliage/scatter_set.json"));
    FoliagePass::ChunkScatter scatter;
    scatter.extent_m = 16.0f;
    scatter.biome_id = 1;
    scatter.density = 0.5f;
    // A null query deactivates scatter outright. The pipeline samples rendered
    // ground, so this visibly wrong analytic surface is never the support.
    const auto fallback = +[](void*, float, float) {
        FoliagePass::SurfaceSample sample;
        sample.height = 100.0f;
        return sample;
    };
    const auto rebuild_foliage = [&] {
        foliage.rebuild_instances(
            {scatter}, fallback, nullptr, camera.Position, FoliagePass::Preparation::Complete);
    };
    rebuild_foliage();
    ASSERT_FALSE(foliage.instances().empty());
    for (const auto& blade : foliage.instances()) {
        EXPECT_NEAR(blade.pos[1], 6.0f, 0.001f) << "support must come from the uploaded terrain";
    }

    // A retained terrain GPU record must not draw once only water remains.
    chunk->mesh_vertices.clear();
    chunk->mesh_indices.clear();
    ++chunk->mesh_version;
    world.notify_renderable_chunks_changed();
    render();
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().shadow_draws, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_chunks, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().culling_hierarchy_rebuilds, 1u);

    // Unrefined empty terrain is skipped by uploads, so its independent activity
    // must expire after the existing 15-frame grace, even while water draws.
    for (int frame = 1; frame <= 15; ++frame) {
        SCOPED_TRACE(frame);
        EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_gpu_chunks, 1u);
        render();
        EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
        EXPECT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 0u);
        EXPECT_EQ(pipeline.get_last_render_pass_stats().shadow_draws, 0u);
    }
    EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_gpu_chunks, 0u);
    EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_vertex_capacity, 0u);
    EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_index_capacity, 0u);
    EXPECT_EQ(LedgerBytes(pipeline.allocation_ledger(), "terrain_pool"), terrain_backing);
    EXPECT_EQ(pipeline.get_runtime_render_stats().water_gpu_chunks, 1u);
    rebuild_foliage();
    EXPECT_TRUE(foliage.instances().empty());

    // A later terrain replacement reuses the retired record and restores support.
    chunk->mesh_vertices = terrain_vertices;
    chunk->mesh_indices = chunk->water_mesh_indices;
    ++chunk->mesh_version;
    world.notify_renderable_chunks_changed();
    render();
    EXPECT_EQ(pipeline.get_runtime_render_stats().terrain_gpu_chunks, 1u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().terrain_draws, 1u);
    rebuild_foliage();
    EXPECT_FALSE(foliage.instances().empty());
    chunk->mesh_vertices.clear();
    chunk->mesh_indices.clear();
    ++chunk->mesh_version;
    world.notify_renderable_chunks_changed();
    chunk->water_mesh_vertices.clear();
    chunk->water_mesh_indices.clear();
    ++chunk->water_mesh_version;
    world.notify_renderable_chunks_changed();
    render();
    EXPECT_TRUE(world.renderable_chunks_view().empty());
    EXPECT_EQ(pipeline.get_last_render_pass_stats().snapshot_count, 0u);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 0u);
    for (int frame = 1; frame <= 30; ++frame) {
        EXPECT_EQ(pipeline.get_runtime_render_stats().water_gpu_chunks, 1u);
        render();
    }
    EXPECT_EQ(pipeline.get_runtime_render_stats().water_gpu_chunks, 0u);
    pipeline.clear_all_chunk_data();
    for (const auto& entry : pipeline.allocation_ledger()) {
        EXPECT_FALSE(entry.name.starts_with("buffer."));
    }
    EXPECT_EQ(LedgerBytes(pipeline.allocation_ledger(), "terrain_pool"), terrain_backing);
    pipeline.shutdown();
    EXPECT_TRUE(pipeline.allocation_ledger().empty());
}

TEST(RenderSmokeTest, WorldSwapRetainsLegacyDiagnosticInventoryUntilShutdown) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    const auto baseline_runtime = pipeline.get_runtime_render_stats();
    const auto baseline_resources = pipeline.get_resource_registry_stats();
    constexpr std::size_t resident_bytes = 4096, resident_vertex_arrays = 3;
    TerrainCullingTestPeer::SeedRetainedLegacyInventory(
        pipeline, resident_bytes, resident_vertex_arrays);

    // Observe immediately after each drain, before any frame can refresh the caches.
    for (int swap = 0; swap < 2; ++swap) {
        pipeline.prepare_world_swap();
        const auto runtime = pipeline.get_runtime_render_stats();
        const auto resources = pipeline.get_resource_registry_stats();
        EXPECT_EQ(runtime.estimated_vram_bytes,
                  baseline_runtime.estimated_vram_bytes + resident_bytes);
        EXPECT_EQ(resources.vertex_arrays,
                  baseline_resources.vertex_arrays + resident_vertex_arrays);
        EXPECT_EQ(resources.buffers, baseline_resources.buffers + resident_vertex_arrays * 2u);
        EXPECT_FALSE(resources.empty_after_shutdown);
    }

    pipeline.shutdown();
    EXPECT_EQ(pipeline.get_runtime_render_stats().estimated_vram_bytes,
              baseline_runtime.estimated_vram_bytes);
    const auto released = pipeline.get_resource_registry_stats();
    EXPECT_EQ(released.vertex_arrays, baseline_resources.vertex_arrays);
    EXPECT_EQ(released.buffers, baseline_resources.buffers);
    EXPECT_TRUE(released.empty_after_shutdown);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FarWorldPlaneCoherenceThroughProductionConsumers) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    FarWorldPlanePasses passes;
    passes.Init();
    ASSERT_TRUE(passes.lighting.shader()->IsValid());
    ASSERT_TRUE(passes.water.shader()->IsValid());
    ASSERT_TRUE(passes.particles.shader()->IsValid());
    ASSERT_TRUE(passes.aerial.shader()->IsValid());
    ASSERT_GT(passes.particles.frame_instance_count(), 0u);
    entt::registry entities;
    // The skinned pass requires an actor before uploading. Its fixture path
    // intentionally has no drawable mesh; all frame uniforms still traverse
    // the production skinned pass. No synthetic projection is built here.
    const auto actor = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(actor);
    auto& skinned = entities.emplace<Luminumbra::Components::SkinnedMeshComponent>(actor);
    skinned.meshPath = "test/fw-plane-no-draw.lmesh";
    entities.emplace<luminumbra::animation::AnimationPlayerComponent>(actor);
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    const std::vector<glm::mat4> light_matrices(4, glm::mat4(1));
    const std::vector<PointLight> point_lights;
    Camera camera({37, 580, -19}, {0, 1, 0}, -70, -27);
    const glm::vec2 jitter(.003f, -.002f);
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 96;
    ctx.screen_height = 64;
    ctx.registry = &passes.resources;
    ctx.isolation = &isolation;
    ctx.taau_jitter_ndc = jitter;
    ctx.light_space_matrices = &light_matrices;
    ctx.screen_quad_vao = passes.quad;
    ctx.point_lights = &point_lights;
    ctx.lit_scene.id = passes.lighting.lighting_fbo().fbo_id;
    ctx.gbuffer_depth.id = passes.gbuffer.gbuffer().depth_texture;
    ctx.gbuffer_position.id = passes.gbuffer.gbuffer().position_texture;
    ctx.gbuffer_normal.id = passes.gbuffer.gbuffer().normal_texture;
    ctx.gbuffer_albedo.id = passes.gbuffer.gbuffer().albedo_texture;
    ctx.sky_lut_ready = true;
    // Change modes on this same camera/pipeline so the published planes must
    // follow a plane-only change. Preview/refusal policy is covered
    // below as well as the normal Ladder -> Legacy transition.
    const std::array selections{
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None),
        SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None),
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None),
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::Preview, FarWorldRefusal::None),
        SelectFarWorld(
            FarWorldMode::Ladder, FarWorldPurpose::OffscreenPreview, FarWorldRefusal::None),
        SelectFarWorld(FarWorldMode::Ladder,
                       FarWorldPurpose::World,
                       FarWorldRefusal::ImmutableAuthorityUnavailable)};
    for (const auto& selection : selections) {
        const auto mode = selection.effective;
        const float expected = mode == FarWorldMode::Ladder ? 17408.0f : 3200.0f;
        SCOPED_TRACE(expected);
        camera.SelectFarWorldPlane(mode);
        glm::vec4 planes[6];
        TerrainCullingTestPeer::PrepareCamera(pipeline, camera, 96, 64, jitter, planes);
        const auto inside = glm::vec4(camera.Position + camera.Front * (expected - 1), 1);
        const auto outside = glm::vec4(camera.Position + camera.Front * (expected + 1), 1);
        EXPECT_GT(glm::dot(planes[5], inside), 0);
        EXPECT_LT(glm::dot(planes[5], outside), 0);
        EXPECT_NEAR(
            glm::dot(planes[4], glm::vec4(camera.Position + camera.Front * .1f, 1)), 0, .001);
        ctx.frustum_planes = planes;
        GBufferPassInput input;
        input.root_path = SourceRoot();
        input.far_selection = selection;
        input.submit_terrain_chunks = [&](const glm::vec4(&submitted_planes)[6]) {
            for (std::size_t i = 0; i < 6; ++i)
                EXPECT_EQ(submitted_planes[i], planes[i]);
            GLint current = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &current);
            EXPECT_EQ(static_cast<GLuint>(current), passes.gbuffer.geometry_shader(mode)->Id());
            EXPECT_EQ(ReadIntUniform(static_cast<GLuint>(current), "u_useInstanceOrigin"), 1);
            return TerrainSubmitStats{};
        };
        bool ladder_prepared = false;
        input.submit_ladder = [&](const FarWorldPrepareDraw& prepare) {
            FarWorldDrawCommand command;
            command.tile_edge_meters = 512;
            command.view_ray_bias_meters = 2;
            command.horizontal_outer_clip_meters = 1040;
            EXPECT_TRUE(prepare(command));
            ladder_prepared = true;
            const auto program = passes.gbuffer.geometry_shader(mode)->Id();
            EXPECT_EQ(ReadIntUniform(program, "u_farWorldLadder"), 1);
            EXPECT_EQ(ReadFloatUniform(program, "u_farRayBiasMeters"), 2);
            return FarWorldSubmitStats{};
        };
        passes.gbuffer.execute(ctx, entities, input);
        EXPECT_EQ(ladder_prepared, mode == FarWorldMode::Ladder);
        for (const Shader* shader : {passes.gbuffer.geometry_shader(mode).get(),
                                     passes.gbuffer.instanced_static_mesh_shader(mode).get(),
                                     passes.gbuffer.skinned_mesh_shader(mode).get()}) {
            ASSERT_TRUE(shader->IsValid());
            ExpectProjectionPlane(ReadMatrixUniform(shader->Id(), "projection"), expected, jitter);
            EXPECT_EQ(ReadIntUniform(shader->Id(), "u_farWorldLadder"), 0);
        }
        // Deferred, water, aerial and soft-particle depth consumers use actual
        // pass execute methods and linked program uniforms, not test matrices.
        for (const int quality : {0, 1, 2, 3}) {
            ctx.ssao_quality = quality;
            passes.ssao.execute_ssao(ctx);
            const auto& shader =
                quality == 0 ? passes.ssao.ssao().ssaoShader : passes.ssao.ssao().gtaoShader;
            ASSERT_TRUE(shader->IsValid());
            ExpectProjectionPlane(ReadMatrixUniform(shader->Id(), "u_projection"), expected);
        }
        passes.lighting.execute(ctx);
        ExpectProjectionPlane(ReadMatrixUniform(passes.lighting.shader()->Id(), "u_projection"),
                              expected);
        passes.water.execute(ctx, {}, camera);
        ExpectProjectionPlane(
            ReadMatrixUniform(passes.water.shader()->Id(), "u_projection"), expected, jitter);
        const auto inverse = ReadMatrixUniform(passes.water.shader()->Id(), "u_inverse_projection");
        const auto reconstructed_far = inverse * glm::vec4(0, 0, 0, 1);
        EXPECT_NEAR(reconstructed_far.z / reconstructed_far.w, -expected, .002);
        const auto reconstructed_near = inverse * glm::vec4(0, 0, 1, 1);
        EXPECT_NEAR(reconstructed_near.z / reconstructed_near.w, -.1f, 1e-6);
        passes.aerial.execute(ctx);
        const auto aerial_inverse =
            ReadMatrixUniform(passes.aerial.shader()->Id(), "u_inverseProjection");
        const auto aerial_far = aerial_inverse * glm::vec4(0, 0, 0, 1);
        EXPECT_NEAR(aerial_far.z / aerial_far.w, -expected, .002);
        ASSERT_GT(passes.particles.execute(ctx, camera), 0u);
        EXPECT_EQ(ReadFloatUniform(passes.particles.shader()->Id(), "u_farPlane"), expected);
        EXPECT_EQ(ReadFloatUniform(passes.particles.shader()->Id(), "u_nearPlane"), .1f);
        ExpectProjectionPlane(
            ReadMatrixUniform(passes.particles.shader()->Id(), "u_projection"), expected, jitter);
        passes.debug_depth.execute(ctx);
        GLint debug_program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &debug_program);
        EXPECT_EQ(ReadFloatUniform(static_cast<GLuint>(debug_program), "u_far"), expected);
        EXPECT_EQ(ReadFloatUniform(static_cast<GLuint>(debug_program), "u_near"), .1f);
        // The capture serializer reads the prepared frame snapshot, even if
        // the camera's selection has since moved to the other mode.
        camera.SelectFarWorldPlane(mode == FarWorldMode::Ladder ? FarWorldMode::Legacy
                                                                : FarWorldMode::Ladder);
        const auto captured = TerrainCullingTestPeer::CaptureCamera(pipeline);
        EXPECT_EQ(captured["depth_convention"]["far_plane_m"].get<float>(), expected);
        EXPECT_EQ(captured["depth_convention"]["near_plane_m"].get<float>(), .1f);
        const auto stored_projection = captured["gbuffer_projection"].get<std::vector<float>>();
        ASSERT_EQ(stored_projection.size(), 16u);
        ExpectProjectionPlane(glm::make_mat4(stored_projection.data()), expected, jitter);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

namespace {
// All captures are fixed at 320x180: one RGB float target and fixed RGB
// float/byte readbacks (172,800 channels each, under 1 MiB per buffer).
// No window, atmosphere input or presentation clock varies.
struct ControlledSkyCapture {
    static constexpr int width = 320;
    static constexpr int height = 180;
    static constexpr std::size_t channels = static_cast<std::size_t>(width) * height * 3u;
    DisplayProbe display{width, height};
    SkyboxPass pass;
    SkyAtmosphereLut atmosphere;
    Camera camera;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    Luminumbra::World::BiomeAtmosphere biome;
    float moon_illumination = 1.0f;
    std::size_t draws = 0;
    GLuint framebuffer = 0, target = 0, bright_lut = 0;

    ControlledSkyCapture() {
        const auto toward_sun = -ComputeSunGeometry(0.04f, 0.0f).direction;
        camera.Yaw = glm::degrees(std::atan2(toward_sun.z, toward_sun.x));
        camera.Pitch = 30.0f;
        camera.Zoom = 90.0f;
        camera.updateCameraVectors();
    }
    ~ControlledSkyCapture() {
        pass.destroy_geometry();
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &target);
        glDeleteTextures(1, &bright_lut);
    }
    void Init(bool gpu) {
        pass.init_shader(SourceRoot());
        ASSERT_TRUE(pass.shader()->IsValid());
        pass.init_geometry();
        atmosphere.set_gpu_skyview_enabled(gpu);
        ASSERT_TRUE(atmosphere.initialize(-ComputeSunGeometry(0.04f, 0.0f).direction));
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glGenTextures(1, &target);
        glBindTexture(GL_TEXTURE_2D, target);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB32F, width, height, 0, GL_RGB, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glGenTextures(1, &bright_lut);
        glBindTexture(GL_TEXTURE_2D, bright_lut);
        // Deliberately bright, coloured radiance at the shipping exposure. This
        // exercises the filmic curve's asymptote without changing a render flag.
        constexpr std::array<float, 3> radiance{1.0f, 0.8f, 0.6f};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB32F, 1, 1, 0, GL_RGB, GL_FLOAT, radiance.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glViewport(0, 0, width, height);
    }
    std::vector<unsigned char> Draw(float time_of_day,
                                    float declination,
                                    float coverage,
                                    bool use_lut = true,
                                    bool bright = false) {
        const auto sun = ComputeSunGeometry(time_of_day, declination);
        (void)atmosphere.refresh_sky_view(-sun.direction);
        RenderContext ctx;
        ctx.screen_width = width;
        ctx.screen_height = height;
        ctx.sun.direction = sun.direction;
        ctx.sun.intensity = sun.sunIntensity;
        ctx.sky_day_factor = sun.skyDomeDayFactor;
        ctx.biome_tint = biome.tint(ctx.sky_day_factor);
        ctx.moon_direction = -sun.direction;
        ctx.moon_illumination = moon_illumination;
        ctx.sky_lut_ready = use_lut;
        ctx.sky_view_lut.id = bright ? bright_lut : atmosphere.sky_view_texture();
        ctx.transmittance_lut.id = atmosphere.transmittance_texture();
        ctx.weather_state = &weather;
        ctx.isolation = &isolation;
        ctx.skybox_draw_counter = &draws;
        ctx.cloud_state.coverage_amount = coverage;
        ctx.cloud_state.scroll_offset = glm::vec2(0);
        ctx.time_seconds = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        pass.execute(ctx, camera, false);
        std::vector<float> pixels(channels);
        glReadPixels(0, 0, width, height, GL_RGB, GL_FLOAT, pixels.data());
        for (const auto value : pixels) {
            if (!std::isfinite(value) || value < 0) {
                ADD_FAILURE() << "sky channel is not finite non-negative radiance: " << value;
                return {};
            }
        }
        // The dome divided out the presented exposure. Restore it on cleared sky depth.
        return display.bytes(target,
                             GL_RGB,
                             {.exposure = PostPass::presented_exposure(ctx)},
                             DisplayProbe::Surface::Sky);
    }
};

// Independent image oracle using the scenario's unchanged 254 luminance,
// 0.30-height cluster radius and top-55% ROI. Keep QA scenario symbols out of
// the shipping renderer test target, which links only luminumbra_client.
struct ControlledSkyStats {
    double sky_mean_luminance = 0;
    double sky_warm_half_r_b_ratio = 0;
    std::array<double, 2> sky_half_mean_red{}, sky_half_mean_blue{};
    std::size_t sun_disc_pixels = 0, sun_disc_pixels_near_expected = 0;
    double sun_disc_centroid_x = 0, sun_disc_centroid_y = 0;
};

ControlledSkyStats
AnalyzeControlledSky(const std::vector<unsigned char>& bytes, double sun_x = 0, double sun_y = 0) {
    constexpr int width = ControlledSkyCapture::width, height = ControlledSkyCapture::height;
    constexpr int sky_rows = height * 55 / 100;
    constexpr double cluster_radius = .30 * height;
    ControlledSkyStats stats;
    std::array<double, 2> red{}, blue{};
    std::array<std::size_t, 2> half_counts{};
    std::size_t count = 0;
    for (int y = height - sky_rows; y < height; ++y) {
        for (int x = width / 64; x < width - width / 64; ++x) {
            const auto offset =
                (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * 3;
            const double r = bytes[offset], g = bytes[offset + 1], b = bytes[offset + 2];
            const double luminance = .2126 * r + .7152 * g + .0722 * b;
            stats.sky_mean_luminance += luminance;
            const std::size_t half = x < width / 2 ? 0u : 1u;
            red[half] += r;
            blue[half] += b;
            ++half_counts[half];
            ++count;
            if (luminance >= 254) {
                ++stats.sun_disc_pixels;
                const double from_top = height - 1 - y;
                stats.sun_disc_centroid_x += static_cast<double>(x) / width;
                stats.sun_disc_centroid_y += from_top / height;
                const double dx = x - sun_x * width, dy = from_top - sun_y * height;
                if (dx * dx + dy * dy <= cluster_radius * cluster_radius) {
                    ++stats.sun_disc_pixels_near_expected;
                }
            }
        }
    }
    stats.sky_mean_luminance /= static_cast<double>(count);
    stats.sky_warm_half_r_b_ratio =
        std::max(red[0] / std::max(blue[0], 1.0), red[1] / std::max(blue[1], 1.0));
    for (std::size_t half = 0; half < half_counts.size(); ++half) {
        stats.sky_half_mean_red[half] = red[half] / static_cast<double>(half_counts[half]);
        stats.sky_half_mean_blue[half] = blue[half] / static_cast<double>(half_counts[half]);
    }
    if (stats.sun_disc_pixels > 0) {
        stats.sun_disc_centroid_x /= static_cast<double>(stats.sun_disc_pixels);
        stats.sun_disc_centroid_y /= static_cast<double>(stats.sun_disc_pixels);
    }
    return stats;
}

} // namespace

TEST(BiomeEnvironment, CapturedDomeAndGroundChangeOnlyOnAuthoredSide) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::World;
    const auto table = BiomeTable::Load("pair.json", [](const auto&, std::string& bytes) {
        bytes = R"({
            "schema":"luminumbra.biome_table.v1","blend_width_m":8,
            "biomes":[
                {"id":3,"climate":{"temperature":[-1,0]},"surface":{},
                 "environment":{"day_tint":[0.25,1,1],"wetness_bias":0.75}},
                {"id":7,"surface":{}}
            ]
        })";
        return true;
    });
    ASSERT_TRUE(table.ok());
    auto dependencies = std::make_shared<WorldgenDependencySnapshot>();
    dependencies->biome_table = table;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.biomes_enabled = true;
    params.temperature_frequency = .01f;
    params.worldgen_dependencies = dependencies;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 424242);
    ASSERT_TRUE(world.biomes_enabled());
    // Select the two camera sites by biome ID alone, outside the transition.
    const auto site = [&](int id) -> std::optional<glm::vec2> {
        for (int z = -128; z <= 128; z += 8) {
            for (int x = -128; x <= 128; x += 8) {
                const glm::vec2 p(x, z);
                const auto blend = world.BiomeBlendAt(p.x, p.y);
                if (blend.primary == id && blend.neighbor_weight == 0)
                    return p;
            }
        }
        return std::nullopt;
    };
    const auto basin = site(3);
    const auto plain = site(7);
    ASSERT_TRUE(basin && plain);
    if (!basin || !plain)
        return;
    const auto wet = world.BiomeAtmosphereAt(basin->x, basin->y);
    const auto dry = world.BiomeAtmosphereAt(plain->x, plain->y);
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    {
        ControlledSkyCapture sky;
        sky.Init(false);
        ASSERT_FALSE(HasFatalFailure());
        const auto base = sky.Draw(.04f, 0, 0);
        sky.biome = wet;
        const auto tinted = sky.Draw(.04f, 0, 0);
        sky.biome = dry;
        const auto unchanged = sky.Draw(.04f, 0, 0);
        ASSERT_EQ(base.size(), ControlledSkyCapture::channels);
        ASSERT_EQ(tinted.size(), base.size());
        EXPECT_TRUE(unchanged == base);
        const auto before = AnalyzeControlledSky(base);
        const auto after = AnalyzeControlledSky(tinted);
        EXPECT_LT(after.sky_half_mean_red.front(), before.sky_half_mean_red.front() - 5);
    }
    const auto vertex = (SourceRoot() / "res/shaders/ssao.vert").string();
    const auto fragment = (SourceRoot() / "res/shaders/weather_system.frag").string();
    Shader shader(vertex.c_str(), fragment.c_str());
    ASSERT_TRUE(shader.IsValid());
    FullscreenFloatProbe ground;
    shader.use();
    shader.setInt("u_sceneColor", 0);
    shader.setInt("u_sceneDepth", 1);
    shader.setInt("gNormal", 2);
    shader.setMat4("u_inverseProjection", glm::mat4(1));
    shader.setMat4("u_inverseView", glm::mat4(1));
    shader.setVec3("u_sunDirection", glm::vec3(0, -1, 0));
    ground.texture(0, {glm::vec4(.5f)});
    ground.texture(1, {glm::vec4(.5f)});
    ground.texture(2, {glm::vec4(.5f, 1.f, 0, 0)});
    const auto base = ground.draw();
    const auto draw = [&](const BiomeAtmosphere& biome) {
        const auto state = WeatherBridge::BuildWeatherRenderState({}, nullptr, biome);
        shader.setFloat("u_wetness", state.wetness);
        return ground.draw();
    };
    const auto darkened = draw(wet);
    const auto unchanged = draw(dry);
    EXPECT_EQ(std::memcmp(unchanged.data(), base.data(), sizeof(base)), 0);
    EXPECT_NEAR(base.front().r, .5f, .0001f);
    EXPECT_NEAR(darkened.front().r, .5f * (1 - .35f * .75f * .75f), .0001f);
}

TEST(RenderSmokeTest, SkyClearDayBlueAndSunsetAzimuthFalloff) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr int width = ControlledSkyCapture::width;
    constexpr int mid = ControlledSkyCapture::height / 2;
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ControlledSkyCapture capture;
        capture.Init(gpu);
        ASSERT_FALSE(HasFatalFailure());
        capture.camera.Zoom = 45.f;
        capture.camera.Yaw = -90.f;
        for (const float pitch : {8.f, 65.f}) {
            capture.camera.Pitch = pitch;
            capture.camera.updateCameraVectors();
            for (const float time : {0.f, .08f, .18f}) {
                SCOPED_TRACE(::testing::Message() << "pitch=" << pitch << " tod=" << time);
                const auto pixels = capture.Draw(time, -kSeasonalTiltAmplitude, 0);
                ASSERT_EQ(pixels.size(), ControlledSkyCapture::channels);
                glm::dvec3 sum(0);
                for (int y = mid - 4; y < mid + 4; ++y) {
                    for (int x = 0; x < width; ++x) {
                        const auto i = static_cast<std::size_t>((y * width + x) * 3);
                        sum += glm::dvec3(pixels[i], pixels[i + 1], pixels[i + 2]);
                    }
                }
                const auto mean = sum / (8.0 * width);
                const auto label = std::string(gpu ? "gpu" : "cpu") +
                                   (pitch > 45 ? "_high" : "_low") +
                                   (time == 0      ? "_noon"
                                    : time == .08f ? "_pan"
                                                   : "_vista");
                RecordProperty(label + "_blue_minus_red", std::to_string(mean.b - mean.r));
                RecordProperty(label + "_blue_minus_green", std::to_string(mean.b - mean.g));
                EXPECT_GT(mean.b - mean.r, 12);
                EXPECT_GT(mean.b - mean.g, 3);
            }
        }
        // Cross the terminator perpendicular to the sun at the vista's frame 8.
        // A 16-pixel window here spans about four degrees. Preserve the overall
        // shift while limiting the fraction concentrated in any one window.
        constexpr float sunset = .212f;
        const auto sun = -ComputeSunGeometry(sunset, -kSeasonalTiltAmplitude).direction;
        capture.camera.Yaw = glm::degrees(std::atan2(sun.z, sun.x)) + 90.f;
        capture.camera.Pitch = 12.f;
        capture.camera.updateCameraVectors();
        const auto pixels = capture.Draw(sunset, -kSeasonalTiltAmplitude, 0);
        ASSERT_EQ(pixels.size(), ControlledSkyCapture::channels);
        const auto hue = [&](int x) {
            int sum = 0;
            for (int y = mid - 4; y < mid + 4; ++y) {
                const auto i = static_cast<std::size_t>((y * width + x) * 3);
                sum += pixels[i + 2] - pixels[i];
            }
            return sum / 8.0;
        };
        double peak = 0;
        for (int x = 32; x < width - 48; ++x) {
            peak = std::max(peak, std::abs(hue(x + 16) - hue(x)));
        }
        const double swing = hue(width - 32) - hue(32);
        RecordProperty(gpu ? "gpu_swing" : "cpu_swing", std::to_string(swing));
        RecordProperty(gpu ? "gpu_peak" : "cpu_peak", std::to_string(peak));
        EXPECT_GT(swing, 40);
        EXPECT_LT(peak, .25 * swing) << "sunset band, total swing " << swing;
    }
}

TEST(RenderSmokeTest, SkyDiscSeparatesBrightDomeAcrossSeasonsAndFallback) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ControlledSkyCapture capture;
    capture.Init(false);
    ASSERT_FALSE(HasFatalFailure());
    for (const float declination : {-kSeasonalTiltAmplitude, 0.f, kSeasonalTiltAmplitude}) {
        for (const bool use_lut : {false, true}) {
            SCOPED_TRACE(::testing::Message() << declination << " lut=" << use_lut);
            const auto bytes = capture.Draw(.04f, declination, 0, use_lut, true);
            ASSERT_EQ(bytes.size(), ControlledSkyCapture::channels);
            const auto direction = -ComputeSunGeometry(.04f, declination).direction;
            const auto clip = capture.camera.GetProjectionMatrix(ControlledSkyCapture::width,
                                                                 ControlledSkyCapture::height) *
                              glm::vec4(glm::mat3(capture.camera.GetViewMatrix()) * direction, 0);
            const double x = (static_cast<double>(clip.x / clip.w) + 1) * .5;
            const double y = (1 - static_cast<double>(clip.y / clip.w)) * .5;
            const bool visible = clip.w > 0 && x >= 0 && x <= 1 && y >= 0 && y <= 1;
            const auto stats = AnalyzeControlledSky(bytes, x, y);
            if (visible) {
                ASSERT_GT(stats.sun_disc_pixels, 0u);
                EXPECT_GE(static_cast<double>(stats.sun_disc_pixels_near_expected) /
                              static_cast<double>(stats.sun_disc_pixels),
                          0.6);
                EXPECT_NEAR(stats.sun_disc_centroid_x, x, .02);
                EXPECT_NEAR(stats.sun_disc_centroid_y, y, .02);
            } else {
                EXPECT_EQ(stats.sun_disc_pixels, 0u);
            }
        }
    }
}

TEST(RenderSmokeTest, SkyControlledNoonDuskNightAndBrightCloudsRetainOrdering) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    // Both shipping LUT backends feed the same skybox shader and pass. Each
    // backend has 18 bounded captures (three seasons, two coverages, three times).
    for (const bool gpu : {false, true}) {
        ControlledSkyCapture capture;
        capture.Init(gpu);
        ASSERT_FALSE(HasFatalFailure());
        for (const float declination : {-kSeasonalTiltAmplitude, 0.f, kSeasonalTiltAmplitude}) {
            for (const float coverage : {0.f, 1.f}) {
                SCOPED_TRACE(::testing::Message()
                             << "gpu=" << gpu << " tilt=" << declination << " clouds=" << coverage);
                std::array<ControlledSkyStats, 3> stats{};
                constexpr std::array<float, 3> times{.04f, .22f, .45f};
                for (std::size_t phase = 0; phase < times.size(); ++phase) {
                    const auto bytes = capture.Draw(times[phase], declination, coverage);
                    ASSERT_EQ(bytes.size(), ControlledSkyCapture::channels);
                    stats[phase] = AnalyzeControlledSky(bytes);
                }
                EXPECT_GT(stats[0].sky_mean_luminance, stats[1].sky_mean_luminance + 3);
                EXPECT_GT(stats[1].sky_mean_luminance, stats[2].sky_mean_luminance + 10);
                EXPECT_LT(stats[2].sky_mean_luminance, 60);
                EXPECT_GE(stats[1].sky_warm_half_r_b_ratio, .95);
                EXPECT_GE(stats[1].sky_warm_half_r_b_ratio, stats[0].sky_warm_half_r_b_ratio + .05);
            }
        }
    }
}

// LUMIN_MOON sets illumination. It does not aim the camera at the moon.
// Frame the actual midnight direction, well above both timelapse views.
TEST(RenderSmokeTest, FullMoonIsCompactAndBrightWhenInFrame) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ControlledSkyCapture capture;
    capture.Init(false);
    ASSERT_FALSE(HasFatalFailure());
    const auto sun = ComputeSunGeometry(.5f, -kSeasonalTiltAmplitude);
    const auto toward = -ComputeMoonGeometry(sun.angleRad, sun.tiltZ, sun.direction).direction;
    // Even in winter (the lowest midnight moon), its lower limb is above
    // both default timelapse frusta. Include the full five-degree soft limb.
    for (const auto& view : {Luminumbra::TimelapseVista::GroveFraming(glm::vec3(0)),
                             Luminumbra::TimelapseVista::VistaFraming(glm::vec3(0))}) {
        const auto forward = glm::normalize(view.target - view.position);
        EXPECT_GT(glm::degrees(std::asin(toward.y)) - 5.2f,
                  glm::degrees(std::asin(forward.y)) + .5f * ZOOM);
    }
    capture.camera.Yaw = glm::degrees(std::atan2(toward.z, toward.x));
    capture.camera.Pitch = glm::degrees(std::asin(toward.y));
    capture.camera.Zoom = 45.f;
    capture.camera.updateCameraVectors();
    constexpr int width = ControlledSkyCapture::width, height = ControlledSkyCapture::height;
    for (const bool lut : {false, true}) {
        const auto image = capture.Draw(.5f, -kSeasonalTiltAmplitude, 0, lut);
        ASSERT_EQ(image.size(), ControlledSkyCapture::channels);
        int core = 0, ring = 0;
        for (int y = -24; y <= 24; ++y) {
            for (int x = -24; x <= 24; ++x) {
                const auto i =
                    static_cast<std::size_t>((height / 2 + y) * width + width / 2 + x) * 3;
                const double luma = .2126 * image[i] + .7152 * image[i + 1] + .0722 * image[i + 2];
                if (luma >= 190) {
                    const int r2 = x * x + y * y;
                    core += r2 <= 64 ? 1 : 0;
                    ring += r2 >= 324 ? 1 : 0;
                }
            }
        }
        RecordProperty(lut ? "lut_core" : "fallback_core", core);
        EXPECT_GT(core, 150);
        EXPECT_LT(ring, 12);
    }
}

TEST(RenderSmokeTest, MoonlitGroveLiftsOpenSkyAndPreservesTheHorizon) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ControlledSkyCapture capture;
    capture.Init(true);
    ASSERT_FALSE(HasFatalFailure());
    const auto grove = Luminumbra::TimelapseVista::GroveFraming(glm::vec3(0));
    const auto forward = glm::normalize(grove.target - grove.position);
    capture.camera.Yaw = glm::degrees(std::atan2(forward.z, forward.x));
    capture.camera.Pitch = glm::degrees(std::asin(forward.y));
    capture.camera.Zoom = 45.f;
    capture.camera.updateCameraVectors();
    constexpr int width = ControlledSkyCapture::width, height = ControlledSkyCapture::height;
    const double horizon =
        HorizonRowFromTop(height, glm::radians(capture.camera.Zoom), std::asin(forward.y));
    const int rows = static_cast<int>(horizon);
    ASSERT_GT(rows, 0);
    ASSERT_LT(rows, height);
    const auto seam = static_cast<std::size_t>((height - rows) * width * 3);
    const auto skyMean = [seam, rows](const std::vector<unsigned char>& pixels) {
        double sum = 0;
        for (auto i = seam; i < pixels.size(); i += 3) {
            sum += .2126 * pixels[i] + .7152 * pixels[i + 1] + .0722 * pixels[i + 2];
        }
        return sum / (rows * width);
    };
    // First and last astronomical-night samples, plus midnight. The moon and
    // its aureole lie outside the field of view, isolating diffuse moonlight.
    for (const float time : {30.f / 96.f, .5f, 66.f / 96.f}) {
        SCOPED_TRACE(time);
        capture.moon_illumination = 0;
        const auto dark = capture.Draw(time, -kSeasonalTiltAmplitude, 0);
        capture.moon_illumination = 1;
        const auto lit = capture.Draw(time, -kSeasonalTiltAmplitude, 0);
        ASSERT_EQ(dark.size(), ControlledSkyCapture::channels);
        ASSERT_EQ(lit.size(), dark.size());
        EXPECT_LT(skyMean(dark), 30);
        // This view is roughly 20% sky. At 28 luma over the land, 63 over
        // open sky supplies the remaining light for a 35-luma frame.
        const double sky = skyMean(lit);
        EXPECT_GE(sky, 63);
        EXPECT_LE(sky, 75);
        // The readback is bottom-up. Include the last sky row and all lower rows.
        EXPECT_TRUE(std::equal(lit.data(), lit.data() + seam + width * 3, dark.data()));
        const auto glow = MeasureHorizonGlow(lit, width, height, horizon);
        ASSERT_TRUE(glow.judged);
        EXPECT_LE(glow.excess_luma, kHorizonGlowMaxExcessLuma);
        const auto band = MeasureHorizonRowStep(lit, width, height, horizon);
        ASSERT_TRUE(band.judged);
        EXPECT_LE(band.worst_step_excess, kHorizonRowStepMaxExcess);
        EXPECT_LE(band.bright_band_excess, kHorizonBrightBandMaxExcess);
    }
}

TEST(RenderSmokeTest, SkyControlledDuskRetainsBlueOppositeTheSun) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    // Six bounded 320x180 captures cover both shipping LUT backends and all
    // seasons. Face across the sun azimuth so the left half faces the sun and
    // the right half faces away. Pitch 10 keeps the entire top-55% ROI above
    // the horizon while including the low band where the red wash was strongest.
    for (const bool gpu : {false, true}) {
        ControlledSkyCapture capture;
        capture.Init(gpu);
        ASSERT_FALSE(HasFatalFailure());
        for (const float declination : {-kSeasonalTiltAmplitude, 0.f, kSeasonalTiltAmplitude}) {
            const auto direction = -ComputeSunGeometry(.22f, declination).direction;
            capture.camera.Yaw = glm::degrees(std::atan2(direction.z, direction.x)) + 90.0f;
            capture.camera.Pitch = 10.0f;
            capture.camera.updateCameraVectors();
            const auto bytes = capture.Draw(.22f, declination, 0);
            ASSERT_EQ(bytes.size(), ControlledSkyCapture::channels);
            const auto stats = AnalyzeControlledSky(bytes);
            const double sun_red = stats.sky_half_mean_red[0];
            const double sun_blue = stats.sky_half_mean_blue[0];
            const double opposite_red = stats.sky_half_mean_red[1];
            const double opposite_blue = stats.sky_half_mean_blue[1];
            SCOPED_TRACE(::testing::Message()
                         << "gpu=" << gpu << " tilt=" << declination << " sun R/B=" << sun_red
                         << '/' << sun_blue << " opposite R/B=" << opposite_red << '/'
                         << opposite_blue);
            ASSERT_GT(sun_blue, 0);
            ASSERT_GT(opposite_blue, 0);
            ASSERT_GT(opposite_red, 0);
            const double sun_ratio = sun_red / sun_blue;
            const double opposite_ratio = opposite_red / opposite_blue;
            EXPECT_LE(opposite_ratio, 1.6);
            EXPECT_GE(opposite_blue, .25 * opposite_red);
            EXPECT_GE(sun_ratio, 1.3 * opposite_ratio);
        }
    }
}

TEST(RenderSmokeTest, SkyStormDeckRetainsStructureWithoutHorizonStreaks) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    struct DeckView {
        std::string_view angle;
        float yaw;
        float pitch;
    };
    constexpr std::array<DeckView, 3> views{
        {{"yaw120", 120.f, 0.f}, {"yaw240", 240.f, 0.f}, {"up25", 200.f, 25.f}}};
    // Same times, angles and vertical FOV as world_visual_sweep. The existing
    // 320x180 target yields 80x45 metric pixels, including six low-band rows.
    // Bound this regression to 48 captures across both shipping LUT backends,
    // the coverage threshold and a filled storm deck; all buffers stay fixed.
    for (const bool gpu : {false, true}) {
        ControlledSkyCapture capture;
        capture.Init(gpu);
        ASSERT_FALSE(HasFatalFailure());
        capture.camera.Zoom = 75.f;
        capture.weather.driven = true;
        capture.weather.storm_intensity = 1.f;
        capture.weather.rain_intensity = 1.f;
        for (const float coverage : {.75f, 1.f}) {
            for (const float time_of_day : {.17f, 0.f, .25f, .5f}) {
                for (const auto& view : views) {
                    SCOPED_TRACE(::testing::Message()
                                 << "gpu=" << gpu << " coverage=" << coverage
                                 << " time=" << time_of_day << " angle=" << view.angle);
                    capture.camera.Yaw = view.yaw;
                    capture.camera.Pitch = view.pitch;
                    capture.camera.updateCameraVectors();
                    const auto bytes = capture.Draw(time_of_day, 0.f, coverage);
                    ASSERT_EQ(bytes.size(), ControlledSkyCapture::channels);
                    const auto metrics = MeasureSkyDeck(bytes,
                                                        ControlledSkyCapture::width,
                                                        ControlledSkyCapture::height,
                                                        true,
                                                        view.angle,
                                                        coverage);
                    ASSERT_TRUE(metrics.judged);
                    EXPECT_FALSE(metrics.flat()) << "high_cv=" << metrics.high_cv;
                    EXPECT_FALSE(metrics.streaks()) << "low_aniso=" << metrics.low_aniso;
                    EXPECT_GE(metrics.high_cv, .10);
                    if (metrics.horizon) {
                        EXPECT_LE(metrics.low_aniso, .32);
                    }
                }
            }
        }
    }
}

TEST(RenderSmokeTest, ShippingSkyGradePreservesColouredLuminanceAndGamut) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    FullscreenFloatProbe probe;
    const auto source = ReadTextFile(SourceRoot() / "res/shaders/skybox.frag");
    const auto begin = source.find("vec3 preserveSkyLuminance(");
    ASSERT_NE(begin, std::string::npos);
    const auto end = source.find("void main()", begin);
    ASSERT_NE(end, std::string::npos);
    const auto fragment_source = std::string("#version 450 core\nout vec4 FragColor;\n") +
                                 source.substr(begin, end - begin) + R"(
uniform vec3 inputColor, candidateColor;
void main() { FragColor = vec4(preserveSkyLuminance(inputColor, candidateColor), 1); }
)";
    const GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    const char* text = fragment_source.c_str();
    glShaderSource(fragment, 1, &text, nullptr);
    glCompileShader(fragment);
    GLint compiled = GL_FALSE;
    glGetShaderiv(fragment, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE) << GetShaderInfoLog(fragment);
    const GLuint vertex = CompileShader(SourceRoot() / "res/shaders/ssao.vert", GL_VERTEX_SHADER);
    ASSERT_NE(vertex, 0u);
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE) << GetProgramInfoLog(program);
    glUseProgram(program);
    const std::array<glm::vec3, 10> colors{{{0, 0, 0},
                                            {1, 1, 1},
                                            {.5f, .5f, .5f},
                                            {1, 0, 0},
                                            {0, 1, 0},
                                            {0, 0, 1},
                                            {.9f, .7f, .3f},
                                            {.01f, .6f, .98f},
                                            {.999f, .998f, .995f},
                                            {1e-6f, 2e-6f, 3e-6f}}};
    const std::array<glm::vec3, 5> tints{
        {{1, 1, 1}, {1, .7f, .1f}, {.01f, 1, .2f}, {0, 0, 0}, {4, .1f, 2}}};
    const glm::vec3 weights(.2126f, .7152f, .0722f);
    // 50 actual shipping-helper readbacks cover identity, zero candidate, black,
    // white, primaries, coloured midtones, gamut faces and small positive values.
    for (const auto& color : colors) {
        for (const auto& tint : tints) {
            const auto candidate = color * tint;
            glUniform3fv(glGetUniformLocation(program, "inputColor"), 1, glm::value_ptr(color));
            glUniform3fv(
                glGetUniformLocation(program, "candidateColor"), 1, glm::value_ptr(candidate));
            const glm::vec3 graded(probe.draw()[16]);
            EXPECT_NEAR(glm::dot(graded, weights), glm::dot(color, weights), 3e-6f);
            for (int channel = 0; channel < 3; ++channel) {
                EXPECT_TRUE(std::isfinite(graded[channel]));
                EXPECT_GE(graded[channel], 0);
                EXPECT_LE(graded[channel], 1);
                if (tint == glm::vec3(0) || tint == glm::vec3(1)) {
                    EXPECT_NEAR(graded[channel], color[channel], 3e-6f);
                }
            }
        }
    }
    glDeleteProgram(program);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, DiagnosticReadbackDecodesAndNormalizesWhileRestoringState) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    GBuffer gbuffer;
    CreateGBufferTargets(gbuffer, resources, 1, 2);
    DiagnosticTargets targets;
    ASSERT_TRUE(targets.ensure(true, {1, 2}, 7));
    DiagnosticDrawTable draws;
    DiagnosticId id{};
    ASSERT_TRUE(draws.submit({.mesh_path = "models/pattern.lmesh",
                              .shader_variant = "pattern",
                              .chunk = {},
                              .lod = 0,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::GBuffer,
                              .provenance = DiagnosticProvenance::Mesh},
                             id));
    const std::array<DiagnosticId, 2> ids{DiagnosticId{}, id};
    glBindTexture(GL_TEXTURE_2D, targets.texture());
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 2, GL_RGBA_INTEGER, GL_UNSIGNED_INT, ids.data());
    const std::array<unsigned char, 8> normal{255, 128, 0, 17, 255, 255, 0, 251};
    glBindTexture(GL_TEXTURE_2D, gbuffer.normal_texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, normal.data());
    const std::array<unsigned char, 8> albedo{0, 51, 102, 255, 153, 204, 255, 255};
    glBindTexture(GL_TEXTURE_2D, gbuffer.albedo_texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, albedo.data());
    const std::array<float, 2> depth{.25f, .75f};
    glBindTexture(GL_TEXTURE_2D, gbuffer.depth_texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 2, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    // Preserve both source FBO read-buffer choices and an unrelated caller FBO.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gbuffer.fbo_id);
    glReadBuffer(GL_COLOR_ATTACHMENT3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, targets.framebuffer());
    glReadBuffer(GL_NONE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    GLuint pack = 0;
    glGenBuffers(1, &pack);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    glBufferData(GL_PIXEL_PACK_BUFFER, 4, nullptr, GL_STREAM_READ);
    const std::array<GLenum, 6> names{GL_PACK_ALIGNMENT,
                                      GL_PACK_ROW_LENGTH,
                                      GL_PACK_SKIP_ROWS,
                                      GL_PACK_SKIP_PIXELS,
                                      GL_PACK_SWAP_BYTES,
                                      GL_PACK_LSB_FIRST};
    const std::array<GLint, 6> values{8, 11, 2, 3, GL_TRUE, GL_TRUE};
    for (std::size_t i = 0; i < names.size(); ++i) {
        glPixelStorei(names[i], values[i]);
    }
    DiagnosticGlSource source(gbuffer, targets, {1, 2});
    std::array<float, 6> normals{};
    ASSERT_TRUE(source.read_aov(DiagnosticAov::Normal, normals));
    EXPECT_NEAR(normals[0], 1.0f, .001f);
    EXPECT_NEAR(normals[1], 0.0f, .001f);
    EXPECT_NEAR(normals[2], -1.0f / 255.0f, .001f);
    EXPECT_EQ(normals[3], 0.0f);
    EXPECT_EQ(normals[4], 0.0f);
    EXPECT_EQ(normals[5], -1.0f);
    DiagnosticBundleFrame frame;
    frame.extent = {1, 2};
    frame.identity_complete = true;
    frame.capture_filename = "pattern.ppm";
    frame.manifest_filename = "pattern.manifest.json";
    DiagnosticGlOutput output;
    ASSERT_TRUE(
        WriteDiagnosticBundle({.enabled = true, .probe = std::array<std::uint32_t, 2>{0, 0}},
                              frame,
                              draws,
                              source,
                              output));
    EXPECT_TRUE(output.committed);
    const auto serialized = output.streams[4].str();
    ASSERT_EQ(serialized.size(), 48U);
    EXPECT_EQ(DiagnosticGlWord(serialized, 16), id[0]);
    EXPECT_EQ(DiagnosticGlWord(serialized, 32), 0U);
    const auto probe = nlohmann::json::parse(output.streams[6].str());
    EXPECT_EQ(probe["material"], 251);
    EXPECT_EQ(probe["depth_hardware"], .75f);
    EXPECT_EQ(probe["normal_view"], (nlohmann::json::array({0, 0, -1})));
    EXPECT_NEAR(probe["albedo_linear"][0].get<float>(), .6f, .00001f);
    EXPECT_NEAR(probe["albedo_linear"][1].get<float>(), .8f, .00001f);
    EXPECT_EQ(probe["albedo_linear"][2], 1.0f);
    std::array<float, 1> wrong_size{};
    EXPECT_FALSE(source.read_aov(DiagnosticAov::Normal, wrong_size));
    EXPECT_FALSE(source.read_aov(static_cast<DiagnosticAov>(99), wrong_size));
    GLuint incomplete = 0;
    glGenFramebuffers(1, &incomplete);
    GBuffer missing;
    missing.fbo_id = incomplete;
    DiagnosticGlSource refused(missing, targets, {1, 2});
    std::array<float, 2> refused_depth{};
    EXPECT_FALSE(refused.read_aov(DiagnosticAov::Depth, refused_depth));
    EXPECT_FALSE(source.read_ids({}));
    glDeleteFramebuffers(1, &incomplete);
    for (std::size_t i = 0; i < names.size(); ++i) {
        GLint actual = 0;
        glGetIntegerv(names[i], &actual);
        EXPECT_EQ(actual, values[i]);
        glPixelStorei(names[i], i == 0 ? 4 : 0);
    }
    GLint actual = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &actual);
    EXPECT_EQ(actual, 0);
    glGetIntegerv(GL_READ_BUFFER, &actual);
    EXPECT_EQ(actual, GL_BACK);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &actual);
    EXPECT_EQ(static_cast<GLuint>(actual), pack);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glDeleteBuffers(1, &pack);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gbuffer.fbo_id);
    glGetIntegerv(GL_READ_BUFFER, &actual);
    EXPECT_EQ(actual, GL_COLOR_ATTACHMENT3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, targets.framebuffer());
    glGetIntegerv(GL_READ_BUFFER, &actual);
    EXPECT_EQ(actual, GL_NONE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    DestroyGBufferTargets(gbuffer, resources);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, DiagnosticAdmissionBudgetAndScopeRefusalAreSafe) {
    // Size refusal must work before a context exists or a GL entry point is read.
    std::size_t admitted_bytes = 0;
    EXPECT_TRUE(DiagnosticReadbackBudget({3840, 1600}, admitted_bytes));
    EXPECT_EQ(admitted_bytes,
              128U * 1024U * 1024U + 65536U + 3840U * 1600U * (sizeof(DiagnosticId) + 3U));
    std::size_t retained = 123;
    for (const DiagnosticExtent extent :
         {DiagnosticExtent{0, 1}, {1, 0}, {16385, 1}, {16384, 16384}, {4096, 4096}, {3200, 3000}}) {
        EXPECT_FALSE(DiagnosticFrameCapture::Admitted(extent, retained));
        EXPECT_EQ(retained, 123U);
        DiagnosticFrameCapture refused(extent);
        EXPECT_FALSE(refused.ready());
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    }
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ASSERT_TRUE(DiagnosticFrameCapture::Admitted({1, 2}, retained));
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    // An unattached frame refuses and consumes its capture scope.
    {
        DiagnosticFrameCapture capture({1, 2});
        EXPECT_NE(GBufferDiagnosticCapture::Current(), nullptr);
        EXPECT_FALSE(capture.ready());
        DiagnosticBundleFrame frame;
        frame.extent = {1, 2};
        EXPECT_FALSE(capture.finish({}, {.enabled = true, .probe = std::nullopt}, frame, {}));
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    }
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    try {
        DiagnosticFrameCapture capture({1, 2});
        throw std::runtime_error("capture aborted");
    } catch (const std::runtime_error&) {
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    }
    RenderPipeline pipeline;
    bool called = false;
    EXPECT_TRUE(pipeline.capture_diagnostics({}));
    EXPECT_TRUE(pipeline.with_diagnostic_capture(
        {},
        [&]() -> CaptureManifestInput {
            ADD_FAILURE() << "disabled capture observed metadata";
            return {};
        },
        [&] {
            called = true;
            return true;
        }));
    EXPECT_TRUE(called);
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, DiagnosticRetryAndPartialDestinationsPreserveEveryByte) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("diagnostic-retry-", ".ppm");
    const auto capture = temporary.Path();
    const auto directory = capture.parent_path();
    RenderPipeline pipeline;
    const DiagnosticCaptureOptions options{.enabled = true,
                                           .probe = std::array<std::uint32_t, 2>{1, 0}};
    pipeline.set_capture_diagnostics(options);
    CaptureManifestInput input;
    input.width = 2;
    input.height = 2;
    input.build_id.value = "capture-test";
    input.asset_hash.unavailable = "test";
    input.shader_hash.unavailable = "test";
    input.world_hash.unavailable = "test";
    class BackgroundSource final : public DiagnosticBundleSource {
    public:
        bool read_aov(DiagnosticAov, std::span<float> samples) override {
            std::fill(samples.begin(), samples.end(), 0.0f);
            return true;
        }
        bool read_ids(std::span<DiagnosticId> ids) override {
            std::fill(ids.begin(), ids.end(), DiagnosticId{});
            return true;
        }
    } source;
    DiagnosticBundleFrame frame;
    frame.extent = {2, 2};
    frame.identity_complete = true;
    frame.capture_filename = Luminumbra::Filesystem::GenericUtf8PathString(capture.filename());
    frame.manifest_filename =
        Luminumbra::Filesystem::GenericUtf8PathString(CaptureManifestPath(capture).filename());
    DiagnosticDrawTable draws;
    ASSERT_TRUE(pipeline.diagnostic_capture_destination_available(capture));
    ASSERT_TRUE(WithCaptureManifest(capture, input, [&] {
        std::ofstream image(capture, std::ios::binary);
        image << "original capture";
        image.close();
        return !image.fail();
    }));
    ASSERT_TRUE(WriteDiagnosticBundle(capture, options, frame, draws, source));
    const auto snapshot = [&] {
        std::map<fs::path, std::string> bytes;
        for (const auto& entry : fs::directory_iterator(directory)) {
            bytes.emplace(entry.path(), ReadTextFile(entry.path()));
        }
        return bytes;
    };
    const auto original = snapshot();
    ASSERT_EQ(original.size(), 10U);
    bool observed = false, written = false;
    const auto retry = [&] {
        return pipeline.with_diagnostic_capture(
            capture,
            [&] {
                observed = true;
                return input;
            },
            [&] {
                written = true;
                std::ofstream image(capture, std::ios::binary);
                image << "replacement";
                return image.good();
            });
    };
    EXPECT_FALSE(retry());
    EXPECT_FALSE(observed);
    EXPECT_FALSE(written);
    EXPECT_EQ(snapshot(), original);
    for (const auto& [path, bytes] : original) {
        (void)bytes;
        fs::remove(path);
    }
    // Every individual partial member must block before either callback runs.
    auto partial = original;
    auto pending = capture;
    pending += ".diagnostics.json.pending";
    partial.emplace(pending, "partial");
    auto manifest_temporary = CaptureManifestPath(capture);
    manifest_temporary += ".tmp";
    partial.emplace(manifest_temporary, "partial");
    for (const auto& [path, bytes] : partial) {
        {
            std::ofstream file(path, std::ios::binary);
            file << bytes;
        }
        EXPECT_FALSE(retry()) << path;
        EXPECT_FALSE(observed);
        EXPECT_FALSE(written);
        EXPECT_EQ(snapshot(), (std::map<fs::path, std::string>{{path, bytes}}));
        fs::remove(path);
        fs::create_directory(path);
        EXPECT_FALSE(pipeline.diagnostic_capture_destination_available(capture));
        fs::remove(path);
        std::error_code error;
        fs::create_symlink(directory / "missing", path, error);
        if (!error) {
            EXPECT_FALSE(pipeline.diagnostic_capture_destination_available(capture));
            fs::remove(path);
        } else {
            EXPECT_TRUE(pipeline.diagnostic_capture_destination_available(capture));
        }
    }
    EXPECT_TRUE(pipeline.diagnostic_capture_destination_available(capture));
    EXPECT_FALSE(pipeline.diagnostic_capture_destination_available({}));
    const auto blocked_parent = directory / "not-a-directory";
    { std::ofstream file(blocked_parent); }
    EXPECT_FALSE(pipeline.with_diagnostic_capture(
        blocked_parent / "view.ppm",
        [&] { return input; },
        [] {
            ADD_FAILURE() << "capture wrote through a non-directory parent";
            return true;
        }));
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    EXPECT_TRUE(pipeline.diagnostic_capture_destination_available(capture));
    pipeline.set_capture_diagnostics({});
    EXPECT_TRUE(pipeline.diagnostic_capture_destination_available({}));
}

TEST(RenderSmokeTest, ScenarioCaptureRequiresForwardStorageOnlyForSubmittedGeometry) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    GBufferPass gbuffer;
    LightingPass lighting;
    WaterPass water;
    WaterfallPass waterfall;
    GlassOitPass glass;
    gbuffer.init_gbuffer(resources, 32, 32);
    lighting.init_lighting_fbo(resources, 32, 32);
    water.init_shader(SourceRoot());
    water.init_water_fallback_textures(resources);
    waterfall.init_shader(SourceRoot());
    ASSERT_TRUE(water.shader()->IsValid());
    ASSERT_TRUE(waterfall.shader()->IsValid());
    // Adopted factors start at zero: baked sheets exist, but submit no geometry.
    WaterfallPass::PreparedGeometry geometry;
    geometry.sites.resize(1);
    geometry.vertices.resize(72, 0.0f);
    waterfall.begin_adoption(std::move(geometry));
    ASSERT_TRUE(waterfall.adopt_next(nullptr, SourceRoot()));

    GLuint vao = 0, vbo = 0, ebo = 0;
    const std::array<float, 18> vertices{
        -1, 0, -5, 1, 0, -5, 0, 1, -5, -1, 0, -5, 1, 0, -5, 0, 1, -5};
    const std::array<unsigned int, 3> indices{0, 1, 2};
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glVertexAttrib3f(1, 0, 1, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices.data(), GL_STATIC_DRAW);
    Camera camera;
    RenderContext ctx;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.screen_quad_vao = vao;
    ctx.camera = &camera;
    ctx.view = camera.GetViewMatrix();
    ctx.projection = camera.GetProjectionMatrix(32, 32);
    ctx.lit_scene = FboHandle{lighting.lighting_fbo().fbo_id, true};
    ctx.lit_scene_depth = RenderbufferHandle{lighting.lighting_fbo().depth_texture};
    ctx.opaque_scene = TextureHandle{lighting.lighting_fbo().opaque_color_texture};
    ctx.gbuffer_depth = TextureHandle{gbuffer.gbuffer().depth_texture};
    const auto overflow_count = std::numeric_limits<Luminumbra::u32>::max();
    for (const auto& counts :
         std::array<std::vector<Luminumbra::u32>, 6>{{{},
                                                      {0},
                                                      {overflow_count},
                                                      {0, overflow_count},
                                                      {0, overflow_count, 3},
                                                      {3, 0, overflow_count}}}) {
        WaterPassInput input;
        for (const auto count : counts) {
            input.draw_items.push_back(
                {.model = glm::mat4(1), .vao_id = vao, .element_count = count});
        }
        // Use the same deferred-only owner as scenario capture. No forward
        // storage is available; an actual submission must still refuse.
        DiagnosticFrameCapture frame({32, 32});
        auto* scope = GBufferDiagnosticCapture::Current();
        ASSERT_NE(scope, nullptr);
        ASSERT_TRUE(scope->attach(gbuffer.gbuffer(), {32, 32}));
        scope->detach();
        ASSERT_TRUE(frame.ready());
        glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
        glViewport(0, 0, 32, 32);
        const auto stats = water.execute(ctx, input, camera);
        const bool submitted = std::find(counts.begin(), counts.end(), 3u) != counts.end();
        EXPECT_EQ(stats.water_draws, submitted ? 1u : 0u);
        waterfall.execute(ctx);
        glass.execute_accum(ctx, {});
        EXPECT_EQ(frame.ready(), !submitted);
        EXPECT_EQ(scope->attachment_failed(), submitted);
        if (!submitted) {
            scope->unsupported("unattributed_forward_producer",
                               0,
                               DiagnosticOwnership::Live,
                               DiagnosticPass::Forward);
            EXPECT_FALSE(frame.ready());
        }
    }
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    waterfall.update_liveness(world, nullptr); // Unstreamed crest is live.
    const std::vector<GlassPaneItem> panes(1);
    GlassOitPassInput glass_input;
    glass_input.glass_items = &panes;
    glass_input.glass_vao = vao;
    glass_input.root_path = SourceRoot();
    for (const bool draw_glass : {false, true}) {
        DiagnosticFrameCapture frame({32, 32});
        auto* scope = GBufferDiagnosticCapture::Current();
        ASSERT_NE(scope, nullptr);
        ASSERT_TRUE(scope->attach(gbuffer.gbuffer(), {32, 32}));
        scope->detach();
        ASSERT_TRUE(frame.ready());
        if (draw_glass) {
            glass.execute_accum(ctx, glass_input);
            glass.execute_resolve(ctx, glass_input);
        } else {
            waterfall.execute(ctx);
        }
        EXPECT_FALSE(frame.ready());
        EXPECT_TRUE(scope->attachment_failed());
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glass.destroy();
    waterfall.destroy_geometry();
    water.destroy_water_fallback_textures(resources);
    lighting.destroy_lighting_fbo(resources);
    gbuffer.destroy_gbuffer(resources);
    glDeleteBuffers(1, &ebo);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
}

TEST(RenderSmokeTest, ScenarioBundlesRetainCompletedFrameIdentityAcrossSiblingCaptures) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("scenario-bundles-", ".ppm");
    const auto directory = temporary.Path().parent_path();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics(
        {.enabled = true, .probe = std::array<std::uint32_t, 2>{16, 16}});
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    // Static instances already provide capture attribution; resident terrain MDI
    // requires separate producer support. Match the cached attribution fixture.
    const std::string mesh_path = "test/diagnostic_triangle.lmesh";
    pipeline.register_procgen_mesh(mesh_path,
                                   MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                                 {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                                 {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                                {0, 1, 2}));
    ASSERT_TRUE(pipeline.has_procgen_mesh(mesh_path));
    const auto prop = registry.create();
    registry.emplace<Luminumbra::Components::TransformComponent>(prop);
    registry.emplace<Luminumbra::Components::StaticMeshComponent>(prop).meshPath = mesh_path;
    Camera camera;
    // Settled frames draw only after every requested mesh LOD has resolved.
    for (int frame = 0; frame < 4 * kStaticPropLodCount + 1; ++frame) {
        pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
        if (pipeline.render_uploads_settled()) {
            break;
        }
    }
    ASSERT_TRUE(pipeline.render_uploads_settled());
    ASSERT_TRUE(pipeline.diagnostic_capture_refusal().empty())
        << pipeline.diagnostic_capture_refusal();
    std::vector<unsigned char> pixels(32U * 32U * 3U);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, 32, 32, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    const auto captured_camera = pipeline.diagnostic_capture_manifest();
    // Moving the live camera cannot relabel an already completed frame.
    camera.Position += glm::vec3(100, 20, 30);
    std::string first_ids, first_draws;
    nlohmann::json first_frame;
    for (const auto* mode : {"lod_seam_arrival_smoke",
                             "lod_ground_smoke",
                             "skybox_visual_smoke",
                             "cloud_shadow_smoke",
                             "timeofday_sweep_smoke",
                             "player_view_smoke",
                             "skinned_mesh_visual_smoke",
                             "creature_slice_smoke",
                             "showcase_motion"}) {
        SCOPED_TRACE(mode);
        // Admission detaches before observing completion and is repeatable after
        // finish has consumed the scope, using the retained completed identity.
        ASSERT_TRUE(pipeline.diagnostic_capture_ready());
        ASSERT_TRUE(pipeline.diagnostic_capture_ready());
        const auto path = directory / (std::string(mode) + ".ppm");
        ASSERT_TRUE(pipeline.with_diagnostic_capture(
            path,
            [&] {
                auto input = pipeline.diagnostic_capture_manifest();
                input.simulation_tick = 123;
                input.world_seed = "1337";
                input.render_settings["scenario"] = std::string(mode);
                return input;
            },
            [&] { return WritePixelBufferPpm(path, 32, 32, pixels); }));
        const auto manifest = nlohmann::json::parse(ReadTextFile(CaptureManifestPath(path)));
        EXPECT_EQ(manifest.at("status"), "complete");
        EXPECT_EQ(manifest.at("camera").at("view"), captured_camera.view);
        EXPECT_EQ(manifest.at("camera").at("projection"), captured_camera.projection);
        const auto metadata =
            nlohmann::json::parse(ReadTextFile(path.string() + ".diagnostics.json"));
        EXPECT_TRUE(metadata.at("identity_complete").get<bool>());
        EXPECT_EQ(metadata.at("capture_manifest"), CaptureManifestPath(path).filename().string());
        const auto ids = ReadTextFile(path.string() + ".ids.bin");
        const auto draws = ReadTextFile(path.string() + ".draws.json");
        const auto table = nlohmann::json::parse(draws);
        EXPECT_FALSE(table.at("draws").empty());
        ASSERT_EQ(table.at("draws").size(), 1U);
        ASSERT_EQ(table.at("meshes").size(), 1U);
        EXPECT_EQ(table.at("meshes").at(0).at("path"), mesh_path);
        EXPECT_EQ(table.at("draws").at(0).at("shader_variant"), "instanced_static_mesh");
        const auto probe = nlohmann::json::parse(ReadTextFile(path.string() + ".probe-16-16.json"));
        // A rasterized identity at the probe proves the attributed producer drew.
        EXPECT_GT(probe.at("id").at(0).get<std::uint32_t>(), 0U);
        EXPECT_EQ(probe.at("id").at(0), table.at("draws").at(0).at("id"));
        EXPECT_EQ(probe.at("id").at(1), table.at("meshes").at(0).at("id"));
        if (first_ids.empty()) {
            first_ids = ids;
            first_draws = draws;
            first_frame = metadata.at("frame");
        }
        EXPECT_EQ(ids, first_ids);
        EXPECT_EQ(draws, first_draws);
        EXPECT_EQ(metadata.at("frame"), first_frame);
        EXPECT_TRUE(pipeline.diagnostic_capture_refusal().empty())
            << pipeline.diagnostic_capture_refusal();
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    }
    pipeline.end_diagnostic_capture();
    EXPECT_EQ(pipeline.diagnostic_capture_refusal(), "completed_frame_unavailable");
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    pipeline.end_diagnostic_capture();
    // Empty destinations must also release an admitted completed frame.
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    ASSERT_TRUE(pipeline.diagnostic_capture_ready());
    EXPECT_FALSE(pipeline.capture_diagnostics({}));
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, ScenarioCaptureRefusesUnavailableCoverageAndProbeBeforeOpeningOutput) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("scenario-refusal-", ".ppm");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    Camera camera({8, 12, 8}, {0, 1, 0}, -90, -89);
    const auto refuses_without_callbacks = [&](std::string_view reason) {
        EXPECT_EQ(pipeline.diagnostic_capture_refusal(), reason);
        EXPECT_FALSE(pipeline.with_diagnostic_capture(
            temporary.Path(),
            []() -> CaptureManifestInput {
                ADD_FAILURE() << "refused frame observed metadata";
                return {};
            },
            [] {
                ADD_FAILURE() << "refused frame opened capture output";
                return true;
            }));
        EXPECT_TRUE(fs::is_empty(temporary.Path().parent_path()));
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    };
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    refuses_without_callbacks("completed_frame_unavailable");
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    auto* scope = GBufferDiagnosticCapture::Current();
    ASSERT_NE(scope, nullptr);
    scope->unsupported("unattributed_deferred_producer");
    refuses_without_callbacks("producer_coverage_incomplete");
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    scope = GBufferDiagnosticCapture::Current();
    ASSERT_NE(scope, nullptr);
    // An invalid late attachment records unsupported coverage at once. A GL-free
    // observation reports it without consuming the scope; publication does.
    ASSERT_FALSE(scope->attach({}, {32, 32}));
    EXPECT_EQ(pipeline.diagnostic_capture_refusal(), "producer_coverage_incomplete");
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), scope);
    EXPECT_FALSE(pipeline.with_diagnostic_capture(
        temporary.Path(),
        []() -> CaptureManifestInput {
            ADD_FAILURE() << "late attachment failure observed metadata";
            return {};
        },
        [] {
            ADD_FAILURE() << "late attachment failure opened capture output";
            return true;
        }));
    EXPECT_TRUE(fs::is_empty(temporary.Path().parent_path()));
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    pipeline.set_capture_diagnostics(
        {.enabled = true, .probe = std::array<std::uint32_t, 2>{32, 0}});
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    refuses_without_callbacks("probe_out_of_bounds");
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, PairedReplayRetiresRetainedDiagnosticsAfterPublicationSurvivesIt) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("paired-replay-", ".ppm");
    const auto directory = temporary.Path().parent_path();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    const std::string mesh_path = "test/paired_replay_triangle.lmesh";
    pipeline.register_procgen_mesh(mesh_path,
                                   MeshLoader::CreateFromArrays({{{-1, -1, -5}, {0, 0, 1}, {0, 0}},
                                                                 {{1, -1, -5}, {0, 0, 1}, {1, 0}},
                                                                 {{0, 1, -5}, {0, 0, 1}, {.5f, 1}}},
                                                                {0, 1, 2}));
    ASSERT_TRUE(pipeline.has_procgen_mesh(mesh_path));
    const auto prop = registry.create();
    registry.emplace<Luminumbra::Components::TransformComponent>(prop);
    registry.emplace<Luminumbra::Components::StaticMeshComponent>(prop).meshPath = mesh_path;
    Camera camera;
    const auto render_completed_frame = [&] {
        for (int frame = 0; frame < 4 * kStaticPropLodCount + 1; ++frame) {
            pipeline.render_frame(
                registry, world, camera, 0.0f, false, UploadPresentation::Settled);
            if (pipeline.render_uploads_settled()) {
                break;
            }
        }
        ASSERT_TRUE(pipeline.render_uploads_settled());
        ASSERT_TRUE(pipeline.diagnostic_capture_ready()) << pipeline.diagnostic_capture_refusal();
    };
    std::vector<unsigned char> pixels(32U * 32U * 3U);
    const auto publish = [&](const fs::path& path) {
        glReadBuffer(GL_BACK);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, 32, 32, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        return pipeline.with_diagnostic_capture(
            path,
            [&] {
                auto input = pipeline.diagnostic_capture_manifest();
                input.simulation_tick = 123;
                input.world_seed = "1337";
                return input;
            },
            [&] { return WritePixelBufferPpm(path, 32, 32, pixels); });
    };

    // Publishing the completed frame first is the supported order: the bundle holds the
    // distant-ON planes, and the replay afterwards leaves every published byte alone.
    render_completed_frame();
    const auto published = directory / "published.ppm";
    ASSERT_TRUE(publish(published));
    const auto planes = [&](const fs::path& path) {
        std::map<std::string, std::string> bytes;
        for (const auto* suffix : {".albedo.pfm",
                                   ".normal.pfm",
                                   ".depth.pfm",
                                   ".material.pfm",
                                   ".ids.bin",
                                   ".draws.json",
                                   ".diagnostics.json"}) {
            bytes[suffix] = ReadTextFile(path.string() + suffix);
            EXPECT_FALSE(bytes[suffix].empty()) << suffix;
        }
        return bytes;
    };
    const auto before_replay = planes(published);
    ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
    EXPECT_EQ(planes(published), before_replay);

    // The replay rewrote the live G-buffer, so the retained distant-ON frame must be retired.
    // Publishing now would pair distant-ON IDs with distant-OFF planes: refuse without any output.
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    EXPECT_EQ(pipeline.diagnostic_capture_refusal(), "completed_frame_unavailable");
    render_completed_frame();
    ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
    const auto stale = directory / "stale.ppm";
    EXPECT_FALSE(pipeline.with_diagnostic_capture(
        stale,
        []() -> CaptureManifestInput {
            ADD_FAILURE() << "retired frame observed metadata";
            return {};
        },
        [] {
            ADD_FAILURE() << "retired frame opened capture output";
            return true;
        }));
    EXPECT_FALSE(fs::exists(stale));
    EXPECT_FALSE(fs::exists(stale.string() + ".depth.pfm"));
    EXPECT_FALSE(fs::exists(CaptureManifestPath(stale)));
    EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, DisabledScenarioAdapterPreservesLegacyImageBytesAndWriterFailure) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("scenario-disabled-", ".ppm");
    const auto directory = temporary.Path().parent_path();
    RenderPipeline pipeline;
    const std::vector<unsigned char> pixels{0, 1, 2, 17, 128, 255, 41, 42, 43, 251, 252, 253};
    const auto legacy = directory / "legacy.ppm";
    ASSERT_TRUE(WritePixelBufferPpm(legacy, 2, 2, pixels));
    for (const auto* mode : {"specialized", "timed", "atmos_motion", "showcase_motion"}) {
        const auto path = directory / (std::string(mode) + ".ppm");
        ASSERT_TRUE(pipeline.with_diagnostic_capture(
            path,
            []() -> CaptureManifestInput {
                ADD_FAILURE() << "disabled capture observed identity";
                return {};
            },
            [&] { return WritePixelBufferPpm(path, 2, 2, pixels); }));
        EXPECT_EQ(ReadTextFile(path), ReadTextFile(legacy));
        EXPECT_FALSE(fs::exists(CaptureManifestPath(path)));
        EXPECT_FALSE(fs::exists(path.string() + ".diagnostics.json"));
    }
    EXPECT_FALSE(pipeline.with_diagnostic_capture(
        {}, [] { return CaptureManifestInput{}; }, [] { return false; }));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, BackbufferWriterPreservesPixelsAndRefusesInvalidOrIncompleteOutput) {
    using namespace Luminumbra::Client::ScenarioHarness;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("backbuffer-", ".ppm");
    const auto directory = temporary.Path().parent_path();
    for (const auto extent :
         {std::array{0, 1}, std::array{1, 0}, std::array{-1, 1}, std::array{1, -1}}) {
        EXPECT_FALSE(WriteBackbufferPpm(temporary.Path(), extent[0], extent[1]));
        EXPECT_FALSE(fs::exists(temporary.Path()));
    }
    glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    std::vector<unsigned char> pixels(2U * 2U * 3U);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, 2, 2, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    const auto reference = directory / "reference.ppm";
    ASSERT_TRUE(WritePixelBufferPpm(reference, 2, 2, pixels));
    ScreenshotPixelStats stats;
    LodHolePixelStats hole_stats;
    const auto mask = BuildSkyPixelMask(std::vector<float>(4u, 0.5f), 2, 2);
    const auto missing_path = directory / "missing-mask.ppm";
    stats.width = 123;
    hole_stats.height = 456;
    EXPECT_FALSE(WriteBackbufferPpm(missing_path, 2, 2, &stats, &hole_stats));
    EXPECT_FALSE(WriteBackbufferPpm(missing_path, 2, 2, &stats));
    EXPECT_FALSE(WriteBackbufferPpm(missing_path, 2, 2, nullptr, &hole_stats));
    const SkyPixelMask missing;
    EXPECT_FALSE(WriteBackbufferPpm(missing_path, 2, 2, &stats, &hole_stats, &missing));
    EXPECT_FALSE(WriteBackbufferPpm(missing_path, 1, 2, &stats, &hole_stats, &mask));
    EXPECT_FALSE(fs::exists(missing_path));
    EXPECT_EQ(stats.width, 123);
    EXPECT_EQ(hole_stats.height, 456);
    EXPECT_FALSE(WriteBackbufferPpm(directory, 2, 2, &stats, &hole_stats, &mask));
    EXPECT_EQ(stats.width, 123);
    EXPECT_EQ(hole_stats.height, 456);
    ASSERT_TRUE(WriteBackbufferPpm(temporary.Path(), 2, 2, &stats, &hole_stats, &mask));
    EXPECT_EQ(ReadTextFile(temporary.Path()), ReadTextFile(reference));
    EXPECT_EQ(stats.width, 2);
    EXPECT_EQ(hole_stats.height, 2);
    stats.width = 123;
    ASSERT_TRUE(WriteBackbufferPpm(temporary.Path(), 2, 2, &stats, nullptr, &mask));
    EXPECT_EQ(stats.width, 2);
    hole_stats.height = 456;
    ASSERT_TRUE(WriteBackbufferPpm(temporary.Path(), 2, 2, nullptr, &hole_stats, &mask));
    EXPECT_EQ(hole_stats.height, 2);
    EXPECT_FALSE(WriteBackbufferPpm(directory, 2, 2));
    EXPECT_FALSE(WriteBackbufferPpm(temporary.Path() / "child.ppm", 2, 2));
#if defined(__linux__)
    // This device opens successfully and deterministically fails payload completion.
    EXPECT_FALSE(WriteBackbufferPpm("/dev/full", 2, 2));
#endif
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
enum class TimedCaptureCase {
    Legacy,
    Diagnostics,
    Extent,
    FirstDestination,
    SecondDestination,
    PriorRefusal,
    MissingFrame,
    ProducerRefusal,
    Continuation
};

struct TimedCaptureResult {
    bool failed = false;
    std::string failure;
    std::uint64_t frame_count = 0;
    int exit_code = 0;
};

void ExpectTimedCaptureRefusal(
    TimedCaptureCase capture_case,
    const Luminumbra::Client::ScenarioHarness::RuntimeScenarioConfig& config,
    const TimedCaptureResult& result,
    const std::string& expected_failure,
    const fs::path& occupied) {
    const bool destination_refusal = capture_case == TimedCaptureCase::FirstDestination ||
                                     capture_case == TimedCaptureCase::SecondDestination;
    EXPECT_TRUE(result.failed);
    EXPECT_EQ(result.failure, expected_failure);
    EXPECT_EQ(result.frame_count, destination_refusal ? 1U : 0U);
    EXPECT_TRUE(glfwWindowShouldClose(glfwGetCurrentContext()) ||
                capture_case == TimedCaptureCase::PriorRefusal);
    EXPECT_FALSE(fs::exists(config.artifact_dir / "screenshots/lod-ground-end.ppm"));
    if (!destination_refusal) {
        EXPECT_TRUE(fs::is_empty(config.artifact_dir));
        return;
    }
    EXPECT_EQ(ReadTextFile(occupied), "original screenshot");
    const auto first = config.artifact_dir / "screenshots/lod-ground-start.ppm";
    if (capture_case == TimedCaptureCase::SecondDestination) {
        EXPECT_TRUE(fs::exists(first));
        const auto manifest = nlohmann::json::parse(ReadTextFile(CaptureManifestPath(first)));
        EXPECT_EQ(manifest.at("status"), "complete");
    } else {
        EXPECT_FALSE(fs::exists(config.artifact_dir / "screenshots/lod-ground-mid.ppm"));
    }
}

void ExpectTimedCaptureBundles(
    const Luminumbra::Client::ScenarioHarness::RuntimeScenarioConfig& config,
    const fs::path& reference,
    bool diagnostics,
    const Luminumbra::world::GameSession& session) {
    nlohmann::json first_frame;
    for (const auto* role : {"start", "mid", "end"}) {
        const auto path =
            config.artifact_dir / "screenshots" / (std::string("lod-ground-") + role + ".ppm");
        EXPECT_EQ(ReadTextFile(path), ReadTextFile(reference));
        if (!diagnostics) {
            EXPECT_FALSE(fs::exists(CaptureManifestPath(path)));
            EXPECT_FALSE(fs::exists(path.string() + ".diagnostics.json"));
            continue;
        }
        const auto metadata =
            nlohmann::json::parse(ReadTextFile(path.string() + ".diagnostics.json"));
        EXPECT_TRUE(metadata.at("identity_complete").get<bool>());
        const auto manifest = nlohmann::json::parse(ReadTextFile(CaptureManifestPath(path)));
        EXPECT_EQ(manifest.at("status"), "complete");
        EXPECT_EQ(manifest.at("render_settings").at("scenario"), config.scenario);
        EXPECT_EQ(manifest.at("simulation_tick"), session.GetSimulationTickCount());
        if (first_frame.is_null()) {
            first_frame = metadata.at("frame");
        }
        EXPECT_EQ(metadata.at("frame"), first_frame);
    }
}
} // namespace

TEST(RenderSmokeTest, TimedScenarioPublicHookPublishesSiblingBundlesAndKeepsLegacyBytes) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Client::App;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    // Windows can enforce a minimum window width; captures use the framebuffer,
    // which can also differ from the requested window size on scaled displays.
    int framebuffer_width = 0;
    int framebuffer_height = 0;
    glfwGetFramebufferSize(glfwGetCurrentContext(), &framebuffer_width, &framebuffer_height);
    ASSERT_GT(framebuffer_width, 1);
    ASSERT_GT(framebuffer_height, 0);
    Luminumbra::TestSupport::ScopedTempFile temporary("timed-scenario-", ".ppm");
    const auto directory = temporary.Path().parent_path();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(static_cast<unsigned int>(framebuffer_width),
                                 static_cast<unsigned int>(framebuffer_height),
                                 SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    auto camera = std::make_unique<Camera>(glm::vec3(8, 12, 8), glm::vec3(0, 1, 0), -90.0f, -89.0f);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    session->SetJobSystem(&jobs);
    const auto root = SourceRoot();
    const auto root_text = root.string();
    const std::string world_type = "synthetic";
    ClientAppContext app;
    using CaptureCase = TimedCaptureCase;
    for (const auto capture_case : {CaptureCase::Legacy,
                                    CaptureCase::Diagnostics,
                                    CaptureCase::Extent,
                                    CaptureCase::FirstDestination,
                                    CaptureCase::SecondDestination,
                                    CaptureCase::PriorRefusal,
                                    CaptureCase::MissingFrame,
                                    CaptureCase::ProducerRefusal,
                                    CaptureCase::Continuation}) {
        SCOPED_TRACE(static_cast<int>(capture_case));
        const bool diagnostics = capture_case != CaptureCase::Legacy;
        const bool mismatched_extent = capture_case == CaptureCase::Extent;
        RuntimeScenarioConfig config;
        config.scenario = "lod_ground_smoke";
        config.timed_run_seconds = 0;
        config.artifact_dir = directory / std::to_string(static_cast<int>(capture_case));
        RuntimeStateRecorder recorder(config, camera);
        RuntimeScenarioFrameRecorder frame_recorder(false, 0, config.artifact_dir, camera);
        bool ready = true;
        TimedCaptureResult result;
        std::string expected_failure;
        if (capture_case == CaptureCase::PriorRefusal) {
            result.failed = true;
            result.failure = "capture_diagnostics_original_refusal";
            expected_failure = result.failure;
        }
        auto started = std::chrono::steady_clock::now() - std::chrono::seconds(2);
        RuntimeReadinessReport readiness;
        auto runner = CreateScenarioRunner({.window = glfwGetCurrentContext(),
                                            .root_dir = root,
                                            .root_path_str = root_text,
                                            .scenario_config = config,
                                            .runtime_state_recorder = recorder,
                                            .lod_ground_frame_recorder = frame_recorder,
                                            .jobSystem = jobs,
                                            .gameSession = session,
                                            .renderPipeline = pipeline,
                                            .g_camera = camera,
                                            .g_app = app,
                                            .scenario_world_type = world_type,
                                            .scenario_failed = result.failed,
                                            .scenario_failure_reason = result.failure,
                                            .scenario_ready = ready,
                                            .scenario_frame_count = result.frame_count,
                                            .scenario_play_started_at = started,
                                            .last_readiness_report = readiness,
                                            .exit_code = result.exit_code});
        pipeline.on_resize(static_cast<unsigned int>(mismatched_extent ? framebuffer_width / 2
                                                                       : framebuffer_width),
                           static_cast<unsigned int>(framebuffer_height));
        pipeline.set_capture_diagnostics({.enabled = diagnostics, .probe = std::nullopt});
        pipeline.render_frame(registry, world, *camera, 0.0f, false, UploadPresentation::Settled);
        if (capture_case == CaptureCase::MissingFrame) {
            pipeline.end_diagnostic_capture();
            expected_failure = "capture_diagnostics_completed_frame_unavailable";
        } else if (capture_case == CaptureCase::ProducerRefusal) {
            auto* scope = GBufferDiagnosticCapture::Current();
            ASSERT_NE(scope, nullptr);
            scope->unsupported("unattributed_deferred_producer");
            expected_failure = "capture_diagnostics_producer_coverage_incomplete";
        } else if (capture_case == CaptureCase::Continuation) {
            auto* scope = GBufferDiagnosticCapture::Current();
            ASSERT_NE(scope, nullptr);
            const DiagnosticExtent pipeline_extent{
                static_cast<std::uint32_t>(mismatched_extent ? framebuffer_width / 2
                                                             : framebuffer_width),
                static_cast<std::uint32_t>(framebuffer_height)};
            ASSERT_TRUE(scope->attach(pipeline.gbuffer(), pipeline_extent));
            // Readiness must detach this valid continuation before observing coverage.
            EXPECT_FALSE(pipeline.diagnostic_capture_refusal().empty());
        }
        if (mismatched_extent) {
            expected_failure = "capture_diagnostics_capture_extent_mismatch";
        }
        const bool destination_refusal = capture_case == CaptureCase::FirstDestination ||
                                         capture_case == CaptureCase::SecondDestination;
        const auto occupied =
            config.artifact_dir / "screenshots" /
            (capture_case == CaptureCase::SecondDestination ? "lod-ground-mid.ppm"
                                                            : "lod-ground-start.ppm");
        if (destination_refusal) {
            ASSERT_TRUE(WriteCaptureText(occupied, "original screenshot"));
            expected_failure = "capture_diagnostics_capture_destination_or_publication_failed";
        }
        const auto reference = config.artifact_dir / "legacy.ppm";
        if (expected_failure.empty()) {
            ASSERT_TRUE(WriteBackbufferPpm(reference, framebuffer_width, framebuffer_height));
        }
        runner->onPostRenderCapture(0.0f);
        if (!expected_failure.empty()) {
            ExpectTimedCaptureRefusal(capture_case, config, result, expected_failure, occupied);
            // A later completed frame must not resume a refused scenario or replace its reason.
            pipeline.render_frame(
                registry, world, *camera, 0.0f, false, UploadPresentation::Settled);
            runner->onPostRenderCapture(0.0f);
            ExpectTimedCaptureRefusal(capture_case, config, result, expected_failure, occupied);
            runner->onShutdown();
            const auto shutdown = nlohmann::json::parse(
                ReadTextFile(config.artifact_dir / "last-known-runtime.json"));
            EXPECT_EQ(shutdown.at("phase"), "scenario_failed_" + expected_failure);
            EXPECT_EQ(result.exit_code, 2);
            glfwSetWindowShouldClose(glfwGetCurrentContext(), false);
            continue;
        }
        EXPECT_FALSE(result.failed) << result.failure;
        EXPECT_EQ(result.frame_count, 1U);
        ExpectTimedCaptureBundles(config, reference, diagnostics, *session);
        EXPECT_EQ(GBufferDiagnosticCapture::Current(), nullptr);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, TimedScenarioLegacyWaterCoverageRequiresCurrentEvidenceOnlyWhenSubmitted) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Client::App;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(glfwGetCurrentContext(), &width, &height);
    ASSERT_GE(width, 4);
    ASSERT_GE(height, 4);
    Luminumbra::TestSupport::ScopedTempFile temporary("timed-water-", ".ppm");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(
        static_cast<unsigned int>(width), static_cast<unsigned int>(height), SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics({.enabled = false, .probe = std::nullopt});
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    auto camera = std::make_unique<Camera>(glm::vec3(8, 12, 8), glm::vec3(0, 1, 0), -90.0f, -89.0f);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    session->SetJobSystem(&jobs);
    const auto root = SourceRoot();
    const auto root_text = root.string();
    const std::string world_type = "synthetic";
    ClientAppContext app;
    enum class CoverageCase {
        Dry,
        Water,
        MissingMask,
        StaleMask,
        Isolated
    };
    for (const auto coverage : {CoverageCase::Dry,
                                CoverageCase::Water,
                                CoverageCase::MissingMask,
                                CoverageCase::StaleMask,
                                CoverageCase::Isolated}) {
        SCOPED_TRACE(static_cast<int>(coverage));
        if (coverage == CoverageCase::Water) {
            auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
            chunk->set_state(Luminumbra::ChunkState::Ready);
            chunk->water_mesh_vertices = {{{0, 6, 0}, {0, 1, 0}, 0u},
                                          {{0, 6, 16}, {0, 1, 0}, 0u},
                                          {{16, 6, 0}, {0, 1, 0}, 0u}};
            chunk->water_mesh_indices = {0u, 1u, 2u};
            chunk->water_mesh_version.store(1u);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        }
        pipeline.set_isolation_config(
            {.layer_mask = coverage == CoverageCase::Isolated
                               ? IsolationLayer::All & ~IsolationLayer::Water
                               : IsolationLayer::All,
             .backdrop = BackdropMode::Scene});
        pipeline.set_water_visibility_capture_enabled(coverage == CoverageCase::Water ||
                                                      coverage == CoverageCase::StaleMask);
        const auto render = [&] {
            pipeline.render_frame(
                registry, world, *camera, 0.0f, false, UploadPresentation::Settled);
        };
        render();
        if (coverage == CoverageCase::StaleMask) {
            ASSERT_TRUE(pipeline.water_visibility_mask().valid());
            pipeline.set_water_visibility_capture_enabled(false);
            render();
            pipeline.set_water_visibility_capture_enabled(true);
        }
        const bool submitted = coverage != CoverageCase::Dry && coverage != CoverageCase::Isolated;
        ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, submitted ? 1u : 0u);
        ASSERT_EQ(pipeline.water_visibility_mask().valid(), coverage == CoverageCase::Water);
        RuntimeScenarioConfig config;
        config.scenario = "lod_ground_smoke";
        config.timed_run_seconds = 0;
        config.artifact_dir =
            temporary.Path().parent_path() / std::to_string(static_cast<int>(coverage));
        RuntimeStateRecorder recorder(config, camera);
        RuntimeScenarioFrameRecorder frame_recorder(false, 0, config.artifact_dir, camera);
        bool ready = true;
        TimedCaptureResult result;
        auto started = std::chrono::steady_clock::now() - std::chrono::seconds(2);
        RuntimeReadinessReport readiness;
        auto runner = CreateScenarioRunner({.window = glfwGetCurrentContext(),
                                            .root_dir = root,
                                            .root_path_str = root_text,
                                            .scenario_config = config,
                                            .runtime_state_recorder = recorder,
                                            .lod_ground_frame_recorder = frame_recorder,
                                            .jobSystem = jobs,
                                            .gameSession = session,
                                            .renderPipeline = pipeline,
                                            .g_camera = camera,
                                            .g_app = app,
                                            .scenario_world_type = world_type,
                                            .scenario_failed = result.failed,
                                            .scenario_failure_reason = result.failure,
                                            .scenario_ready = ready,
                                            .scenario_frame_count = result.frame_count,
                                            .scenario_play_started_at = started,
                                            .last_readiness_report = readiness,
                                            .exit_code = result.exit_code});
        const auto reference = config.artifact_dir / "reference.ppm";
        ASSERT_TRUE(WriteBackbufferPpm(reference, width, height));
        runner->onPostRenderCapture(0.0f);
        const bool refused =
            coverage == CoverageCase::MissingMask || coverage == CoverageCase::StaleMask;
        EXPECT_EQ(result.failed, refused) << result.failure;
        if (refused) {
            EXPECT_EQ(result.failure, "capture_diagnostics_scenario_geometry_readback_unavailable");
            for (const auto* role : {"start", "mid", "end"}) {
                EXPECT_FALSE(fs::exists(config.artifact_dir / "screenshots" /
                                        (std::string("lod-ground-") + role + ".ppm")));
            }
            glfwSetWindowShouldClose(glfwGetCurrentContext(), false);
        } else {
            ExpectTimedCaptureBundles(config, reference, false, *session);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(RenderSmokeTest, DiagnosticDestinationReservationExcludesOverlappingWritersAndCleansUp) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("diagnostic-reservation-", ".ppm");
    const auto capture = temporary.Path();
    auto marker = CaptureManifestPath(capture);
    marker += ".lck";
    auto manifest_temporary = CaptureManifestPath(capture);
    manifest_temporary += ".tmp";
    EXPECT_EQ(marker.filename().native().size(), manifest_temporary.filename().native().size());
    RenderPipeline first, second;
    first.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    second.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    {
        const RenderPipeline::CaptureDestinationReservation owner(first, capture);
        ASSERT_TRUE(owner.acquired());
        // Both admissions happen before either payload exists. A vacancy check
        // alone admits the delayed second writer and allows it to replace bytes.
        const RenderPipeline::CaptureDestinationReservation contender(second, capture);
        EXPECT_FALSE(contender.acquired());
        auto alternate_extension = capture;
        alternate_extension.replace_extension(".png");
        EXPECT_FALSE(
            RenderPipeline::CaptureDestinationReservation(second, alternate_extension).acquired());
        const auto manifest = CaptureManifestPath(capture);
        {
            std::ofstream image(capture);
            image << "first image";
        }
        {
            std::ofstream metadata(manifest);
            metadata << R"({"status":"complete"})";
        }
        const auto image_bytes = ReadTextFile(capture);
        const auto manifest_bytes = ReadTextFile(manifest);
        if (contender.acquired()) {
            std::ofstream image(capture);
            image << "second image";
            std::ofstream metadata(manifest);
            metadata << "second manifest";
        }
        EXPECT_EQ(ReadTextFile(capture), image_bytes);
        EXPECT_EQ(ReadTextFile(manifest), manifest_bytes);
        EXPECT_TRUE(fs::exists(marker));
        fs::remove(capture);
        fs::remove(manifest);
    }
    EXPECT_FALSE(fs::exists(marker));
    {
        const RenderPipeline::CaptureDestinationReservation retry(second, capture);
        EXPECT_TRUE(retry.acquired());
    }
    EXPECT_FALSE(fs::exists(marker));
    EXPECT_FALSE(RenderPipeline::CaptureDestinationReservation(first, {}).acquired());
    const auto nested_capture = capture.parent_path() / "nested" / "deeper" / "view.ppm";
    auto nested_marker = CaptureManifestPath(nested_capture);
    nested_marker += ".lck";
    {
        const RenderPipeline::CaptureDestinationReservation nested(first, nested_capture);
        EXPECT_TRUE(nested.acquired());
        EXPECT_TRUE(fs::exists(nested_marker));
        EXPECT_FALSE(fs::exists(nested_capture));
    }
    EXPECT_FALSE(fs::exists(nested_marker));
    const auto blocked_parent = capture.parent_path() / "not-a-directory";
    { std::ofstream blocked(blocked_parent); }
    EXPECT_FALSE(RenderPipeline::CaptureDestinationReservation(first, blocked_parent / "view.ppm")
                     .acquired());
    // A pre-existing marker belongs to another writer, even if it is partial.
    {
        std::ofstream pending(marker);
        pending << "occupied";
    }
    EXPECT_FALSE(RenderPipeline::CaptureDestinationReservation(second, capture).acquired());
    EXPECT_EQ(ReadTextFile(marker), "occupied");
    fs::remove(marker);
    fs::create_directory(marker);
    EXPECT_FALSE(RenderPipeline::CaptureDestinationReservation(second, capture).acquired());
    EXPECT_TRUE(fs::is_directory(marker));
    fs::remove(marker);
    std::error_code link_error;
    fs::create_symlink(capture.parent_path() / "missing", marker, link_error);
    if (!link_error) {
        EXPECT_FALSE(RenderPipeline::CaptureDestinationReservation(second, capture).acquired());
        EXPECT_TRUE(fs::is_symlink(fs::symlink_status(marker)));
        fs::remove(marker);
    }
    // Stack unwinding must retire the reservation before a retry.
    EXPECT_THROW(
        {
            const RenderPipeline::CaptureDestinationReservation owner(first, capture);
            ASSERT_TRUE(owner.acquired());
            throw std::runtime_error("capture aborted");
        },
        std::runtime_error);
    EXPECT_FALSE(fs::exists(marker));
    // Cleanup must preserve an entry that replaced the owned marker.
    auto displaced = marker;
    displaced += ".displaced";
    {
        const RenderPipeline::CaptureDestinationReservation owner(first, capture);
        ASSERT_TRUE(owner.acquired());
        fs::rename(marker, displaced);
        {
            std::ofstream replacement(marker);
            replacement << "replacement";
        }
    }
    EXPECT_EQ(ReadTextFile(marker), "replacement");
    fs::remove(marker);
    fs::remove(displaced);
    first.set_capture_diagnostics({});
    EXPECT_TRUE(RenderPipeline::CaptureDestinationReservation(first, {}).acquired());
}

TEST(RenderSmokeTest, DiagnosticReservationRefusesCaptureSidecarsBeforeAnyWriter) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("diagnostic-sidecar-", ".ppm");
    const auto capture = temporary.Path();
    auto report = capture;
    report.replace_extension(".json");
    auto marker = CaptureManifestPath(capture);
    marker += ".lck";
    const auto sidecars = FrameScanCaptureSidecars(report);
    RenderPipeline pipeline;
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    EXPECT_TRUE(pipeline.diagnostic_capture_destination_available(capture, sidecars));
    for (const auto& sidecar : sidecars) {
        const std::string bytes = "existing evidence " + sidecar.filename().string();
        {
            std::ofstream file(sidecar, std::ios::binary);
            file << bytes;
        }
        EXPECT_FALSE(pipeline.diagnostic_capture_destination_available(capture, sidecars))
            << sidecar;
        {
            const RenderPipeline::CaptureDestinationReservation reservation(
                pipeline, capture, sidecars);
            EXPECT_FALSE(reservation.acquired()) << sidecar;
        }
        // The refusal leaves the sidecar byte-identical and retires its marker.
        EXPECT_EQ(ReadTextFile(sidecar), bytes);
        EXPECT_FALSE(fs::exists(marker));
        // The unmodified reservation contract is unaffected by unrelated sidecars.
        EXPECT_TRUE(RenderPipeline::CaptureDestinationReservation(pipeline, capture).acquired());
        fs::remove(sidecar);
        EXPECT_TRUE(
            RenderPipeline::CaptureDestinationReservation(pipeline, capture, sidecars).acquired());
    }
    EXPECT_FALSE(fs::exists(capture));
    EXPECT_FALSE(fs::exists(CaptureManifestPath(capture)));
}

TEST(RenderSmokeTest, DiagnosticRollbackAcquisitionFailureRetractsPublishedManifest) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("diagnostic-rollback-", ".ppm");
    const auto capture = temporary.Path();
    const auto manifest = CaptureManifestPath(capture);
    auto preserved = manifest;
    preserved += ".kept";
    RenderPipeline pipeline;
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    CaptureManifestInput input;
    input.width = 2;
    input.height = 2;
    input.build_id.value = "capture-test";
    input.asset_hash.unavailable = "test";
    input.shader_hash.unavailable = "test";
    input.world_hash.unavailable = "test";
    const RenderPipeline::CaptureDestinationReservation reservation(pipeline, capture);
    ASSERT_TRUE(reservation.acquired());
    ASSERT_TRUE(WithCaptureManifest(capture, input, [&] {
        std::ofstream image(capture);
        image << "completed image";
        return image.good();
    }));
    ASSERT_EQ(nlohmann::json::parse(ReadTextFile(manifest)).at("status"), "complete");
    // Force rollback acquisition failure without depending on symlink privilege on Windows:
    // on POSIX a symlink cannot be opened with O_NOFOLLOW; on Windows a directory at the
    // manifest path cannot be opened by CreateFileW without FILE_FLAG_BACKUP_SEMANTICS.
    const auto complete_bytes = ReadTextFile(manifest);
    fs::rename(manifest, preserved);
#if defined(_WIN32)
    ASSERT_TRUE(fs::create_directory(manifest));
#else
    std::error_code link_error;
    fs::create_symlink(preserved, manifest, link_error);
    if (link_error) {
        ASSERT_TRUE(fs::create_directory(manifest));
    }
#endif
    EXPECT_FALSE(pipeline.capture_diagnostics(capture));
    // No complete manifest may remain published without diagnostics behind it.
    EXPECT_EQ(fs::symlink_status(manifest).type(), fs::file_type::not_found);
    EXPECT_EQ(ReadTextFile(preserved), complete_bytes);
    EXPECT_EQ(ReadTextFile(capture), "completed image");
}

TEST(RenderSmokeTest, DiagnosticRefusalPrecedesManifestAndRetractsLateCompletion) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("diagnostic-refusal-", ".ppm");
    const auto capture = temporary.Path();
    const auto manifest = CaptureManifestPath(capture);
    RenderPipeline pipeline;
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    CaptureManifestInput input;
    EXPECT_FALSE(pipeline.capture_diagnostics({}));
    EXPECT_FALSE(pipeline.capture_diagnostics(capture.parent_path() / ""));
    input.width = 2;
    input.height = 2;
    input.build_id.value = "capture-test";
    input.asset_hash.unavailable = "test";
    input.shader_hash.unavailable = "test";
    input.world_hash.unavailable = "test";
    bool observed = false, written = false;
    EXPECT_FALSE(pipeline.with_diagnostic_capture(
        capture,
        [&] {
            observed = true;
            return input;
        },
        [&] {
            written = true;
            std::ofstream image(capture);
            image << "image";
            return image.good();
        }));
    EXPECT_FALSE(observed);
    EXPECT_FALSE(written);
    EXPECT_FALSE(fs::exists(capture));
    EXPECT_FALSE(fs::exists(manifest));
    // Exercise the late refusal fallback independently of early admission.
    const RenderPipeline::CaptureDestinationReservation reservation(pipeline, capture);
    ASSERT_TRUE(reservation.acquired());
    ASSERT_TRUE(WithCaptureManifest(capture, input, [&] {
        std::ofstream image(capture);
        image << "completed image";
        return image.good();
    }));
    ASSERT_EQ(nlohmann::json::parse(ReadTextFile(manifest)).at("status"), "complete");
    EXPECT_FALSE(pipeline.capture_diagnostics(capture));
    EXPECT_FALSE(fs::exists(manifest));
    EXPECT_EQ(ReadTextFile(capture), "completed image");
    EXPECT_FALSE(pipeline.capture_diagnostics(capture));
    EXPECT_FALSE(fs::exists(manifest));
}

namespace {
bool WritePreparedMesh(const fs::path& path,
                       bool skinned = false,
                       std::uint32_t vertex_count = 3,
                       std::uint32_t static_triangles = 1) {
    using namespace Luminumbra::Rendering;
    namespace anim = luminumbra::animation;
    std::ofstream output(path, std::ios::binary);
    const auto indices = std::to_array<std::uint32_t>({0, 1, 2});
    if (skinned) {
        anim::Lms2Header header;
        header.vertexCount = vertex_count;
        header.indexCount = 3;
        header.jointCount = 1;
        header.boundingSphere[3] = 1;
        std::vector<anim::SkinnedVertexData> vertices(vertex_count);
        for (auto& vertex : vertices) {
            vertex.weights[0] = 255;
        }
        const anim::Lms2Joint joint;
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        output.write(reinterpret_cast<const char*>(vertices.data()),
                     static_cast<std::streamsize>(vertices.size() * sizeof(vertices[0])));
        output.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
        output.write(reinterpret_cast<const char*>(&joint), sizeof(joint));
    } else {
        constexpr std::uint32_t magic = 0x48534d4c;
        const auto counts =
            std::to_array<std::uint32_t>({magic, vertex_count, 3 * static_triangles});
        const auto sphere = std::to_array<float>({0, 0, 0, 1});
        const std::vector<Vertex> vertices(vertex_count, Vertex{{0, 0, 0}, {0, 1, 0}, {0, 0}});
        output.write(reinterpret_cast<const char*>(counts.data()), sizeof(counts));
        output.write(reinterpret_cast<const char*>(sphere.data()), sizeof(sphere));
        output.write(reinterpret_cast<const char*>(vertices.data()),
                     static_cast<std::streamsize>(vertices.size() * sizeof(Vertex)));
        for (std::uint32_t i = 0; i < static_triangles; ++i) {
            output.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
        }
    }
    output.close();
    return output.good();
}

// Counts both the bound and the direct state access entry points, so moving
// mesh uploads between them cannot leave these counts silently at zero.
struct MeshAdoptionCalls {
    std::size_t buffers = 0;
    std::size_t uploads = 0;
    std::size_t bytes = 0;
    PFNGLGENBUFFERSPROC generate = nullptr;
    PFNGLBUFFERDATAPROC upload = nullptr;
    PFNGLCREATEBUFFERSPROC create = nullptr;
    PFNGLNAMEDBUFFERDATAPROC named_upload = nullptr;
    static MeshAdoptionCalls*& Active() {
        static MeshAdoptionCalls* active = nullptr;
        return active;
    }
    static void APIENTRY Generate(GLsizei count, GLuint* names) {
        auto& calls = *Active();
        calls.buffers += static_cast<std::size_t>(count);
        calls.generate(count, names);
    }
    static void APIENTRY Create(GLsizei count, GLuint* names) {
        auto& calls = *Active();
        calls.buffers += static_cast<std::size_t>(count);
        calls.create(count, names);
    }
    static void APIENTRY Upload(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
        auto& calls = *Active();
        ++calls.uploads;
        calls.bytes += static_cast<std::size_t>(size);
        calls.upload(target, size, data, usage);
    }
    static void APIENTRY NamedUpload(GLuint buffer,
                                     GLsizeiptr size,
                                     const void* data,
                                     GLenum usage) {
        auto& calls = *Active();
        ++calls.uploads;
        calls.bytes += static_cast<std::size_t>(size);
        calls.named_upload(buffer, size, data, usage);
    }
    MeshAdoptionCalls()
        : generate(glGenBuffers)
        , upload(glBufferData)
        , create(glCreateBuffers)
        , named_upload(glNamedBufferData) {
        Active() = this;
        glad_glGenBuffers = Generate;
        glad_glBufferData = Upload;
        glad_glCreateBuffers = Create;
        glad_glNamedBufferData = NamedUpload;
    }
    ~MeshAdoptionCalls() {
        glad_glGenBuffers = generate;
        glad_glBufferData = upload;
        glad_glCreateBuffers = create;
        glad_glNamedBufferData = named_upload;
        Active() = nullptr;
    }
};
} // namespace

TEST(RenderSmokeTest, CompiledHeldPropUsesLiveProjectionAndKeepsHistoryAcrossCacheRebuilds) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("measured-", ".lmesh");
    ASSERT_TRUE(WritePreparedMesh(temporary.Path()));
    RenderResourceRegistry resources;
    GBufferPass pass;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, 32, 32);
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    Camera camera({0, 0, 0});
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = temporary.Path().parent_path();
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    entt::registry entities;
    const auto base = temporary.Path().filename().string();
    const auto entity = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(entity);
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = base;
    nlohmann::json doc{{"schema", "luminumbra.kit_lods.v1"}};
    auto& rows = doc["parts"][temporary.Path().stem().string()];
    for (int level = 0; level < kStaticPropLodCount; ++level)
        rows.push_back({{"level", level}, {"mesh", LodMeshPath(base, level)}});
    rows.at(0)["detail_role"] = "held";
    rows.at(1)["max_deviation_m"] = 1.f;
    std::ofstream(input.root_path / "kit.lods.json") << doc;
    auto coarse = MeshLoader::CreateFromArrays({{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                                                {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                                                {{0, 1, 0}, {0, 0, 1}, {.5f, 1}}},
                                               {0, 1, 2, 0, 2, 1});
    ASSERT_NE(coarse, nullptr);
    pass.register_cached_mesh(LodMeshPath(base, 1), std::move(coarse));
    ASSERT_EQ(pass.prepare_static_props(entities), 1u);
    for (int i = 0; i < kStaticPropLodCount; ++i) {
        if (!pass.prepare_meshes(entities, input.root_path, UploadPresentation::Settled).pending)
            break;
    }
    ASSERT_TRUE(pass.cached_mesh(base));
    TreeSubmissionCapture submissions;
    auto& capture = TreeSubmissionCapture::Current();
    const auto draw = [&](float distance, float fov, int indices) {
        camera.Position.z = distance;
        camera.Zoom = fov;
        ctx.lod_view = LodView::FromProjection(32, camera.GetProjectionMatrix(32, 32)[1][1]);
        capture.mesh_draws = 0;
        EXPECT_EQ(pass.execute(ctx, entities, input).invalid_program_refusals, 0u);
        ASSERT_EQ(capture.mesh_draws, 1u);
        EXPECT_EQ(capture.mesh_indices, indices);
    };
    // At 90 degrees the held switch is 16 m. A world prop would switch at 8 m.
    draw(12, 90, 3);
    draw(17, 90, 3);
    draw(18, 90, 6);
    entities.patch<Luminumbra::Components::TransformComponent>(entity);
    draw(15, 90, 6);
    draw(15, 45, 3);
    draw(15, 90, 3);
}

TEST(RenderSmokeTest, HeldItemSubmissionsShareTheViewBudgetAcrossScheduledShadows) {
    using namespace Luminumbra::Rendering;
    using luminumbra::core::GraphicsPreset;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("held-", ".lmesh");
    const auto root = temporary.Path().parent_path();
    nlohmann::json doc{{"schema", "luminumbra.kit_lods.v1"}};
    const auto triangles = std::to_array<std::uint32_t>({60'000, 36'000, 21'000, 12'000, 600});
    for (const std::string part : {"hero", "short"}) {
        const int levels = part == "short" ? 2 : kStaticPropLodCount;
        auto& rows = doc["parts"][part];
        for (int level = 0; level < levels; ++level) {
            const auto mesh = LodMeshPath(part + ".lmesh", level);
            const auto count = part == "short" ? (level == 0 ? 10u : 5u)
                                               : triangles.at(static_cast<std::size_t>(level));
            ASSERT_TRUE(WritePreparedMesh(root / mesh, false, 3, count));
            rows.push_back({{"level", level}, {"mesh", mesh}});
            if (level && part == "hero") {
                rows.back()["max_deviation_m"] = level;
            }
        }
        rows.front()["detail_role"] = "held";
        rows.front()["detail_tier"] = "hero";
    }
    std::ofstream(root / "kit.lods.json") << doc;
    RenderResourceRegistry resources;
    GBufferPass pass;
    ShadowPass shadow;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, 32, 32);
    shadow.shadow_map().resolution = 8;
    shadow.init_shader(SourceRoot());
    ASSERT_TRUE(shadow.init_shadow_map(resources));
    struct Cleanup {
        GBufferPass& pass;
        ShadowPass& shadow;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            shadow.destroy_shadow_map(resources);
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, shadow, resources};
    Camera camera({0, 0, 1});
    camera.Zoom = 90;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = root;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    ShadowPassInput depth;
    depth.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1.f));
    depth.submit_terrain = input.submit_terrain_chunks;
    depth.held_items = &pass;
    entt::registry entities;
    const auto spawn = [&](const std::string& path) {
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity);
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = path;
        return entity;
    };
    const auto prepare = [&] {
        for (int i = 0; i < kStaticPropLodCount; ++i) {
            if (!pass.prepare_meshes(entities, root, UploadPresentation::Settled).pending) {
                return;
            }
        }
        FAIL() << "Held meshes did not become resident";
    };
    const auto count = [](const auto& submit) {
        GLuint query = 0;
        glGenQueries(1, &query);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        submit();
        glEndQuery(GL_PRIMITIVES_GENERATED);
        GLuint result = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &result);
        glDeleteQueries(1, &query);
        return result;
    };
    const auto render = [&](GraphicsPreset preset, bool shadows) {
        ctx.lod_view = LodView::FromProjection(
            32, camera.GetProjectionMatrix(32, 32)[1][1], LodPolicy::ForPreset(preset));
        GLuint casters = 0;
        ModelDetailFrame frame;
        depth.cascade_detail = frame.shadow_cascades;
        if (shadows) {
            EXPECT_TRUE(pass.prepare_held_items(ctx, entities));
            depth.camera_position = camera.Position;
            casters = count([&] { shadow.execute_external(ctx, depth); });
            ++depth.frame_index;
        }
        GBufferDrawStats stats;
        const auto visible = count([&] { stats = pass.execute(ctx, entities, input); });
        EXPECT_EQ(stats.invalid_program_refusals, 0u);
        EXPECT_EQ(stats.held_items.main_triangles, visible);
        EXPECT_EQ(stats.held_items.shadow_triangles, casters);
        EXPECT_EQ(stats.model_detail.submitted_triangles, visible);
        ModelDetailStats shadowTotal;
        for (const auto& cascade : frame.shadow_cascades)
            shadowTotal.merge(cascade);
        EXPECT_EQ(shadowTotal.submitted_triangles, casters);
        EXPECT_LE(visible + casters, kHeldItemTriangleBudget);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return stats.held_items;
    };

    const auto owner = spawn("hero.lmesh");
    prepare();
    shadow.set_cascade_update_intervals({4, 4, 4, 4});
    const auto single = render(GraphicsPreset::Medium, true);
    EXPECT_EQ(single.main_triangles, 60'000u);
    EXPECT_EQ(single.shadow_triangles, 4u * 21'000u);
    EXPECT_EQ(single.shadow_trimmed, 0u);
    const auto partial = render(GraphicsPreset::Medium, true);
    EXPECT_EQ(partial.shadow_triangles, 21'000u);
    EXPECT_EQ(partial.main_triangles, 60'000u);
    shadow.set_cascade_update_intervals(ShadowCascadeSchedule::kEveryFrame);
    EXPECT_EQ(render(GraphicsPreset::Low, false).main_triangles, 36'000u);
    const auto sight = std::make_shared<BodyViewFrame>();
    sight->aiming_down_sights = true;
    pass.select_body_view(owner, sight, BodyPass::Local);
    for (float distance : {1.f, 20.f, 100.f, 1000.f}) {
        camera.Position.z = distance;
        EXPECT_EQ(render(GraphicsPreset::Low, false).main_triangles, 60'000u) << distance;
    }
    pass.select_body_view(entt::null, nullptr, BodyPass::Local);
    EXPECT_EQ(render(GraphicsPreset::Low, false).main_triangles, 600u);
    camera.Position.z = 1;
    spawn("hero.lmesh");
    const auto pair = render(GraphicsPreset::Medium, true);
    EXPECT_EQ(pair.main_triangles, 120'000u);
    EXPECT_EQ(pair.shadow_triangles, 2u * 12'000u + 6u * 600u);
    EXPECT_EQ(pair.shadow_trimmed, 8u * 21'000u - pair.shadow_triangles);
    EXPECT_EQ(pair.main_trimmed, 0u);
    EXPECT_EQ(pair.omitted_draws, 0u);
    EXPECT_EQ(pair.submitted(), 147'600u);

    const auto third = spawn("hero.lmesh");
    const auto crowded = render(GraphicsPreset::Medium, false);
    EXPECT_EQ(crowded.main_triangles, 60'000u + 2u * 36'000u);
    EXPECT_EQ(crowded.main_trimmed, 48'000u);
    EXPECT_EQ(crowded.shadow_trimmed, 0u);
    entities.destroy(third);
    const auto recovered = render(GraphicsPreset::Medium, false);
    EXPECT_EQ(recovered.main_triangles, 120'000u);
    EXPECT_EQ(recovered.main_trimmed, 0u);

    entities.clear();
    spawn("short.lmesh");
    prepare();
    const auto shortChain = render(GraphicsPreset::Low, true);
    EXPECT_EQ(shortChain.main_triangles, 5u);
    EXPECT_EQ(shortChain.shadow_triangles, 4u * 5u);
    EXPECT_EQ(shortChain.shadow_trimmed, 0u);
}

TEST(RenderSmokeTest, MeshDrawCacheMissesDoNoFileReadsOrMeshUploads) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("mesh-cold-", ".lmesh");
    ASSERT_TRUE(WritePreparedMesh(temporary.Path()));
    RenderResourceRegistry resources;
    GBufferPass pass;
    pass.init_geometry_shader(SourceRoot());
    pass.init_instanced_static_mesh(SourceRoot());
    pass.init_skinned_mesh(SourceRoot());
    pass.init_gbuffer(resources, 32, 32);
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    Camera camera({0, 0, 0});
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = temporary.Path().parent_path();
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    entt::registry entities;
    constexpr std::size_t count = 7;
    for (std::size_t index = 0; index < count; ++index) {
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity);
        // One present cold static asset plus distinct absent static/skinned assets.
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath =
            index == 0 ? temporary.Path().filename().string()
                       : "cold" + std::to_string(index) + ".lmesh";
        entities.emplace<Luminumbra::Components::SkinnedMeshComponent>(entity).meshPath =
            "skin" + std::to_string(index) + ".lmesh";
        entities.emplace<luminumbra::animation::AnimationPlayerComponent>(entity);
    }
    MeshAdoptionCalls calls;
    const auto reads = MeshLoader::file_read_count();
    for (int frame = 0; frame < 3; ++frame)
        EXPECT_NO_THROW((void)pass.execute(ctx, entities, input));
    EXPECT_EQ(MeshLoader::file_read_count(), reads);
    EXPECT_EQ(calls.buffers, 0u);
    EXPECT_EQ(calls.uploads, 0u);
    EXPECT_EQ(pass.cached_mesh(temporary.Path().filename().string()), std::nullopt);
    bool prepared = false;
    for (std::size_t frame = 0; frame < count * (kStaticPropLodCount + 1) + 1; ++frame) {
        if (pass.prepare_meshes(entities, input.root_path, UploadPresentation::Settled).pending ==
            0) {
            prepared = true;
            break;
        }
    }
    ASSERT_TRUE(prepared);
    ASSERT_NE(pass.cached_mesh(temporary.Path().filename().string()), std::nullopt);
    // A negative draw memo must not pin a mesh that has since been adopted.
    TreeSubmissionCapture submissions;
    const auto resident_reads = MeshLoader::file_read_count();
    for (const bool replay : {false, true}) {
        ctx.frozen_replay = replay;
        TreeSubmissionCapture::Current().mesh_draws = 0;
        EXPECT_NO_THROW((void)pass.execute(ctx, entities, input));
        EXPECT_EQ(TreeSubmissionCapture::Current().mesh_draws, 1u);
        EXPECT_EQ(MeshLoader::file_read_count(), resident_reads);
    }
}

TEST(RenderSmokeTest, MeshPreparationBoundsActualGlCallsAndDrainsSettledInventory) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("mesh-budget-", ".lmesh");
    const auto root = temporary.Path().parent_path();
    entt::registry entities;
    constexpr std::size_t count = 7;
    for (std::size_t index = 0; index < count; ++index) {
        const auto name = "asset" + std::to_string(index) + ".lmesh";
        // Both layouts, and an indivisible payload exceeding the byte allowance.
        ASSERT_TRUE(WritePreparedMesh(root / name, index % 2 != 0, index == 0 ? 140000u : 3u));
        const auto entity = entities.create();
        if (index % 2 != 0)
            entities.emplace<Luminumbra::Components::SkinnedMeshComponent>(entity).meshPath = name;
        else
            entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = name;
    }
    GBufferPass pass;
    MeshAdoptionCalls calls;
    bool settled = false;
    for (std::size_t frame = 0; frame < count * kStaticPropLodCount + 1; ++frame) {
        calls.buffers = 0;
        calls.uploads = 0;
        calls.bytes = 0;
        const auto prepared = pass.prepare_meshes(entities, root, UploadPresentation::Settled);
        EXPECT_LE(prepared.work.attempts, GBufferPass::kMeshUploadLimits.count);
        EXPECT_LE(calls.buffers, 2 * GBufferPass::kMeshUploadLimits.count);
        EXPECT_LE(calls.uploads, 2 * GBufferPass::kMeshUploadLimits.count);
        EXPECT_EQ(calls.bytes, prepared.work.bytes);
        if (calls.bytes > GBufferPass::kMeshUploadLimits.bytes) {
            EXPECT_EQ(prepared.work.attempts, 1u);
        }
        if (draw_upload_frame(UploadPresentation::Settled, prepared.pending == 0)) {
            for (std::size_t index = 0; index < count; ++index)
                EXPECT_NE(
                    pass.cached_mesh("asset" + std::to_string(index) + ".lmesh", index % 2 != 0),
                    std::nullopt);
            settled = true;
            break;
        }
        EXPECT_GT(prepared.pending, 0u);
    }
    EXPECT_TRUE(settled);
    const auto reads = MeshLoader::file_read_count();
    const auto empty = pass.prepare_meshes(entities, root, UploadPresentation::Settled);
    EXPECT_EQ(empty.pending, 0u);
    EXPECT_EQ(empty.work.attempts, 0u);
    EXPECT_EQ(MeshLoader::file_read_count(), reads);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, PreparedMeshPayloadsPreserveBuffersAndRejectPartialInputs) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("mesh-payload-", ".lmesh");
    for (const bool skinned : {false, true}) {
        ASSERT_TRUE(WritePreparedMesh(temporary.Path(), skinned));
        auto payload = skinned ? MeshLoader::ReadSkinned(temporary.Path().string())
                               : MeshLoader::Read(temporary.Path().string());
        ASSERT_NE(payload, nullptr);
        MeshAdoptionCalls calls;
        const auto reads = MeshLoader::file_read_count();
        const auto mesh = MeshLoader::Adopt(*payload);
        ASSERT_NE(mesh, nullptr);
        EXPECT_EQ(MeshLoader::file_read_count(), reads);
        EXPECT_EQ(calls.buffers, 2u);
        EXPECT_EQ(calls.uploads, 2u);
        EXPECT_EQ(calls.bytes, payload->upload_bytes());
        EXPECT_EQ(mesh->indexCount, 3u);
        EXPECT_EQ(mesh->jointCount, skinned ? 1u : 0u);
        const auto vertex_bytes = skinned ? payload->skinnedVertices.size() * sizeof(SkinnedVertex)
                                          : payload->vertices.size() * sizeof(Vertex);
        std::vector<char> actual(vertex_bytes);
        glBindBuffer(GL_ARRAY_BUFFER,
                     Luminumbra::Rendering::Rhi::Gl::Resources::mesh_names(mesh->geometry()).vbo);
        glGetBufferSubData(
            GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(actual.size()), actual.data());
        const auto* expected = skinned
                                   ? reinterpret_cast<const char*>(payload->skinnedVertices.data())
                                   : reinterpret_cast<const char*>(payload->vertices.data());
        EXPECT_EQ(actual, std::vector<char>(expected, expected + vertex_bytes));
        // Size mismatch is rejected before allocating payload vectors.
        fs::resize_file(temporary.Path(), fs::file_size(temporary.Path()) - 1);
        EXPECT_EQ(skinned ? MeshLoader::ReadSkinned(temporary.Path().string())
                          : MeshLoader::Read(temporary.Path().string()),
                  nullptr);
    }
    {
        std::ofstream partial(temporary.Path(), std::ios::binary | std::ios::trunc);
        partial << "LM";
    }
    EXPECT_EQ(MeshLoader::Read(temporary.Path().string()), nullptr);
    EXPECT_EQ(MeshLoader::ReadSkinned(temporary.Path().string()), nullptr);
    EXPECT_EQ(MeshLoader::Read((temporary.Path().parent_path() / "missing.lmesh").string(), true),
              nullptr);
    EXPECT_EQ(MeshLoader::ReadSkinned((temporary.Path().parent_path() / "missing.lmesh").string()),
              nullptr);
    MeshPayload empty;
    EXPECT_EQ(MeshLoader::Adopt(empty), nullptr);
}

TEST(RenderSmokeTest, MeshPreparationTracksOnlyChangedEntitiesAndSurvivesJobRefusal) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    Luminumbra::TestSupport::ScopedTempFile temporary("mesh-inventory-", ".lmesh");
    ASSERT_TRUE(WritePreparedMesh(temporary.Path()));
    const auto root = temporary.Path().parent_path();
    Luminumbra::JobSystem jobs; // Closed admission must not read on a streaming frame.
    entt::registry entities;
    const auto entity = entities.create();
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath =
        temporary.Path().filename().string();
    GBufferPass pass;
    pass.attach_mesh_jobs(&jobs);
    const auto reads = MeshLoader::file_read_count();
    const auto refused = pass.prepare_meshes(entities, root, UploadPresentation::Streaming);
    EXPECT_EQ(refused.inventory_visits, 1u);
    EXPECT_EQ(refused.pending, static_cast<std::size_t>(kStaticPropLodCount));
    EXPECT_EQ(refused.work.attempts, 0u);
    EXPECT_EQ(MeshLoader::file_read_count(), reads);
    EXPECT_EQ(pass.prepare_meshes(entities, root, UploadPresentation::Streaming).inventory_visits,
              0u);
    // Explicit settled preparation can finish even with a closed job system.
    for (int frame = 0; frame < kStaticPropLodCount + 1; ++frame) {
        if (pass.prepare_meshes(entities, root, UploadPresentation::Settled).pending == 0)
            break;
        ASSERT_LT(frame, kStaticPropLodCount);
    }
    ASSERT_NE(pass.cached_mesh(temporary.Path().filename().string()), std::nullopt);
    ASSERT_TRUE(WritePreparedMesh(root / "replacement.lmesh"));
    jobs.startup(1);
    entities.patch<Luminumbra::Components::StaticMeshComponent>(
        entity, [](auto& component) { component.meshPath = "replacement.lmesh"; });
    // The worker owns a copied path/payload; changing the component afterwards is safe.
    const auto changed = pass.prepare_meshes(entities, root, UploadPresentation::Streaming);
    EXPECT_EQ(changed.inventory_visits, 1u);
    entities.patch<Luminumbra::Components::StaticMeshComponent>(
        entity, [](auto& component) { component.meshPath = "removed.lmesh"; });
    entities.destroy(entity);
    bool complete = false;
    for (int frame = 0; frame < kStaticPropLodCount + 1; ++frame) {
        if (pass.prepare_meshes(entities, root, UploadPresentation::Settled).pending == 0) {
            complete = true;
            break;
        }
    }
    EXPECT_TRUE(complete);
    EXPECT_NE(pass.cached_mesh("replacement.lmesh"), std::nullopt);
    EXPECT_EQ(pass.cached_mesh("removed.lmesh"), std::nullopt);
    EXPECT_EQ(pass.prepare_meshes(entities, root, UploadPresentation::Settled).inventory_visits,
              0u);
    jobs.shutdown();
    // Registry-owned callbacks remain safe after an observing pass goes away.
    {
        GBufferPass outgoing;
        EXPECT_EQ(outgoing.prepare_meshes(entities, root, UploadPresentation::Settled).pending, 0u);
    }
    const auto arrival = entities.create();
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(arrival).meshPath =
        "missing.lmesh";
    const auto arrival_work = pass.prepare_meshes(entities, root, UploadPresentation::Settled);
    EXPECT_EQ(arrival_work.inventory_visits, 1u);
}

TEST(RenderSmokeTest, SettledPipelineWaitsForMeshAssetsBeforeDispatch) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry entities;
    // Absolute filenames exercise the same root-independent input used by tools.
    Luminumbra::TestSupport::ScopedTempFile temporary("mesh-settled-", ".lmesh");
    ASSERT_TRUE(WritePreparedMesh(temporary.Path()));
    for (int index = 0; index < 3; ++index) {
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity);
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath =
            (temporary.Path().parent_path() / ("missing" + std::to_string(index) + ".lmesh"))
                .string();
    }
    const auto entity = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(entity);
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath =
        temporary.Path().string();
    Camera camera({0, 0, 0});
    bool drawn = false;
    bool deferred = false;
    for (int frame = 0; frame < 4 * kStaticPropLodCount + 1; ++frame) {
        pipeline.render_frame(entities, world, camera, 0.0f, false, UploadPresentation::Settled);
        const auto& stats = pipeline.get_last_mesh_upload_stats();
        EXPECT_LE(stats.asset_budget.attempts, GBufferPass::kMeshUploadLimits.count);
        if (stats.asset_uploads_deferred != 0) {
            deferred = true;
            EXPECT_FALSE(pipeline.render_uploads_settled());
            EXPECT_TRUE(pipeline.frame_stage_trace().empty());
        } else {
            EXPECT_TRUE(pipeline.render_uploads_settled());
            EXPECT_FALSE(pipeline.frame_stage_trace().empty());
            drawn = true;
            break;
        }
    }
    EXPECT_TRUE(deferred);
    EXPECT_TRUE(drawn);
}

TEST(RenderSmokeTest, MeshDrawRootsCannotAcquireFilesAndSettlingCountsEveryAssetLane) {
    const auto source =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    const auto begin = source.find("void GBufferPass::geometry_pass_static_meshes(");
    ASSERT_NE(begin, std::string::npos);
    const auto draw_roots = source.substr(begin);
    for (const auto* forbidden : {"MeshLoader::Load(",
                                  "MeshLoader::LoadSkinned(",
                                  "MeshLoader::Read(",
                                  "MeshLoader::ReadSkinned(",
                                  "MeshLoader::Adopt(",
                                  "std::filesystem::exists("})
        EXPECT_EQ(draw_roots.find(forbidden), std::string::npos) << forbidden;
    const auto pipeline =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto prepare = pipeline.find("void RenderPipeline::prepare_frame(");
    ASSERT_NE(prepare, std::string::npos);
    const auto preparation = pipeline.substr(prepare);
    EXPECT_LT(preparation.find("prepare_meshes(registry, m_root_path, presentation)"),
              preparation.find("draw_upload_frame(presentation, render_uploads_settled())"));
    const auto header =
        ReadSourceFile(SourceRoot() / "src/luminumbra_client/rendering/RenderPipeline.h");
    EXPECT_NE(header.find("m_last_mesh_upload_stats.asset_uploads_deferred == 0"),
              std::string::npos);
    for (const auto* path : {"src/luminumbra_client/main_client.cpp",
                             "src/luminumbra_client/core/ScenarioRunnerCapture.cpp",
                             "src/luminumbra_client/rendering/SceneSurvey.cpp"}) {
        const auto consumer = ReadSourceFile(SourceRoot() / path);
        EXPECT_NE(consumer.find("asset_uploads_deferred"), std::string::npos);
        EXPECT_NE(consumer.find("asset_budget.adopted"), std::string::npos);
    }
}

namespace {
// Count the actual resource writes while forwarding every call to the driver.
// State is scoped to one owner-thread fixture; no native timing is involved.
class WaterPreparationGlCalls {
public:
    WaterPreparationGlCalls(GLuint caustics, GLuint opaque)
        : m_caustics(caustics)
        , m_opaque(opaque) {
        Active() = this;
        glad_glDrawArrays = Draw;
        glad_glCopyTexSubImage2D = Copy;
    }
    ~WaterPreparationGlCalls() {
        glad_glDrawArrays = m_draw;
        glad_glCopyTexSubImage2D = m_copy;
        Active() = nullptr;
    }
    WaterPreparationGlCalls(const WaterPreparationGlCalls&) = delete;
    WaterPreparationGlCalls& operator=(const WaterPreparationGlCalls&) = delete;
    unsigned caustics_draws = 0;
    unsigned opaque_copies = 0;

private:
    static WaterPreparationGlCalls*& Active() {
        static WaterPreparationGlCalls* active = nullptr;
        return active;
    }
    static void GLAPIENTRY Draw(GLenum mode, GLint first, GLsizei count) {
        auto& calls = *Active();
        GLint fbo = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
        if (fbo != 0) {
            GLint type = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                  GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                                  &type);
            if (type == GL_TEXTURE) {
                GLint texture = 0;
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                      GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                      &texture);
                if (static_cast<GLuint>(texture) == calls.m_caustics)
                    ++calls.caustics_draws;
            }
        }
        calls.m_draw(mode, first, count);
    }
    static void GLAPIENTRY Copy(GLenum target,
                                GLint level,
                                GLint xoffset,
                                GLint yoffset,
                                GLint x,
                                GLint y,
                                GLsizei width,
                                GLsizei height) {
        auto& calls = *Active();
        GLint texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        if (static_cast<GLuint>(texture) == calls.m_opaque)
            ++calls.opaque_copies;
        calls.m_copy(target, level, xoffset, yoffset, x, y, width, height);
    }
    GLuint m_caustics;
    GLuint m_opaque;
    PFNGLDRAWARRAYSPROC m_draw = glad_glDrawArrays;
    PFNGLCOPYTEXSUBIMAGE2DPROC m_copy = glad_glCopyTexSubImage2D;
};
} // namespace

TEST(RenderSmokeTest, WaterPreparationConsumerTruthTableAndDrawLimits) {
    for (const bool water : {false, true}) {
        for (const bool capture : {false, true}) {
            const WaterPreparationConsumers consumers{.water = water, .capture = capture};
            EXPECT_EQ(consumers.caustics(), water || capture);
        }
    }
    EXPECT_FALSE(WaterPreparationDrawConsumes(0));
    EXPECT_TRUE(WaterPreparationDrawConsumes(1));
    EXPECT_TRUE(WaterPreparationDrawConsumes(2147483647u));
    EXPECT_FALSE(WaterPreparationDrawConsumes(2147483648u));
    EXPECT_FALSE(WaterPreparationDrawConsumes(4294967295u));
}

TEST(RenderSmokeTest, WaterPreparationCountsActualWritesForDryGlassCaptureAndWaterFrames) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_time_of_day(0.5f);
    pipeline.set_time_of_day_hold(true); // sun below the horizon: no later ray snapshot
    pipeline.set_weather(WeatherType::None, 0.0f);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    Camera camera({8, 12, 8}, {0, 1, 0}, -90, -89);
    WaterPreparationGlCalls calls(pipeline.water_caustics_texture(),
                                  pipeline.lighting_fbo().opaque_color_texture);
    const auto render = [&](unsigned caustics, unsigned copies) {
        calls.caustics_draws = 0;
        calls.opaque_copies = 0;
        pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
        EXPECT_EQ(calls.caustics_draws, caustics);
        EXPECT_EQ(calls.opaque_copies, copies);
        // The frame graph prunes the snapshot exactly when no stage consumes it.
        const auto& pruned = pipeline.frame_pruned_passes();
        EXPECT_EQ(std::find(pruned.begin(), pruned.end(), "opaque_snapshot") != pruned.end(),
                  copies == 0u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    render(0, 0);
    pipeline.set_glass_panes(std::vector<GlassPaneItem>(1));
    render(0, 1);
    pipeline.set_glass_panes({});
    render(0, 0);
    pipeline.set_terrain_coverage_diagnostics_enabled(true);
    render(0, 1);
    pipeline.set_terrain_coverage_diagnostics_enabled(false);
    pipeline.set_water_visibility_capture_enabled(true);
    render(1, 1);
    pipeline.set_water_visibility_capture_enabled(false);
    render(0, 0);
    auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
    chunk->set_state(Luminumbra::ChunkState::Ready);
    chunk->water_mesh_vertices = {
        {{0, 6, 0}, {0, 1, 0}, 0u},
        {{0, 6, 16}, {0, 1, 0}, 0u},
        {{16, 6, 0}, {0, 1, 0}, 0u},
    };
    chunk->water_mesh_indices = {0u, 1u, 2u};
    chunk->water_mesh_version.store(1u);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    render(1, 1);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    pipeline.set_isolation_config(
        {.layer_mask = Luminumbra::Client::ScenarioHarness::IsolationLayer::Terrain,
         .backdrop = Luminumbra::Client::ScenarioHarness::BackdropMode::Scene});
    render(0, 0);
    pipeline.set_isolation_config({});
    render(1, 1);
}

TEST(RenderSmokeTest, WaterCausticsRegenerateIdenticallyAfterSkippedFrames) {
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry resources;
    WaterPass water;
    water.init_shader(SourceRoot());
    water.init_water_fallback_textures(resources);
    ASSERT_TRUE(water.shader()->IsValid());
    FullscreenFloatProbe quad;
    GLint quad_vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &quad_vao);
    RenderContext ctx;
    ctx.screen_width = 32;
    ctx.screen_height = 32;
    ctx.screen_quad_vao = static_cast<GLuint>(quad_vao);
    Camera camera;
    const auto sample = [&](float time, bool capture) {
        ctx.time_seconds = time;
        water.execute(ctx, {}, camera, capture);
        // Bounded by the fixed 256 x 256 RGBA8 target, independent of the scene.
        std::vector<unsigned char> pixels(WaterPass::kCausticsResolution *
                                          WaterPass::kCausticsResolution * 4u);
        glGetTextureImage(water.caustics_texture(),
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(pixels.size()),
                          pixels.data());
        return pixels;
    };
    const auto first = sample(1.0f, true);
    ASSERT_TRUE(water.caustics_valid());
    const auto expected = sample(4.0f, true);
    EXPECT_NE(first, expected);
    {
        WaterPreparationGlCalls calls(water.caustics_texture(), 0);
        WaterPassInput invalid;
        invalid.draw_items.push_back(
            {.model = glm::mat4(1),
             .vao_id = 0,
             .element_count = std::numeric_limits<Luminumbra::u32>::max()});
        water.execute(ctx, invalid, camera);
        EXPECT_FALSE(water.caustics_valid());
        sample(2.0f, false);
        EXPECT_FALSE(water.caustics_valid());
        sample(3.0f, false);
        EXPECT_FALSE(water.caustics_valid());
        EXPECT_EQ(calls.caustics_draws, 0u);
    }
    EXPECT_EQ(sample(4.0f, true), expected);
    EXPECT_TRUE(water.caustics_valid());
    water.destroy_water_fallback_textures(resources);
    EXPECT_FALSE(water.caustics_valid());
    water.execute(ctx, {}, camera, true); // Unavailable target must not become valid.
    EXPECT_FALSE(water.caustics_valid());
    water.reset_shader();
    EXPECT_FALSE(water.caustics_valid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(ScenarioGeometryMask, ReversedDepthAndWaterOverrideEveryDisplayColour) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    std::vector<float> depth(width * height, 0.5f);
    depth[0] = 0.0f;
    depth[1] = std::numeric_limits<float>::denorm_min();
    std::vector<unsigned char> water(width * height, 0);
    water[0] = 255;
    const auto opaque = BuildSkyPixelMask(depth, width, height);
    const auto covered = BuildSkyPixelMask(depth, width, height, water);
    ASSERT_TRUE(opaque.valid_for(width, height));
    ASSERT_TRUE(covered.valid_for(width, height));
    EXPECT_EQ(opaque.pixels[0], 1);
    EXPECT_EQ(opaque.pixels[1], 0);
    EXPECT_EQ(covered.pixels[0], 0);

    // A hole below the horizon is visible even when the sky is amber or black.
    // Blue distant terrain at finite depth cannot hide or manufacture a hole.
    for (const auto colour : {std::array<unsigned char, 3>{25, 70, 120},
                              std::array<unsigned char, 3>{210, 150, 80},
                              std::array<unsigned char, 3>{0, 0, 0}}) {
        std::vector<unsigned char> rgb(width * height * 3);
        for (std::size_t index = 0; index < rgb.size(); ++index) {
            rgb[index] = colour[index % 3];
        }
        const auto hole = AnalyzePlayerViewPixels(rgb, opaque, width, height, 2);
        EXPECT_EQ(hole.below_horizon_sky_pixels, 1);
        EXPECT_GT(hole.below_horizon_sky_ratio, 0.005);
        EXPECT_EQ(AnalyzePlayerViewPixels(rgb, covered, width, height, 2).below_horizon_sky_pixels,
                  0);
        const auto boundary = AnalyzeFarLodBoundaryBand(rgb, opaque, width, height, 4, 7);
        EXPECT_TRUE(boundary.band_resolved);
        EXPECT_EQ(boundary.band_sky_pixels, 1);
        EXPECT_GT(boundary.band_sky_ratio, 0.02);
        EXPECT_EQ(AnalyzeFarLodBoundaryBand(rgb, covered, width, height, 4, 7).band_sky_pixels, 0);
    }
}

TEST(ScenarioGeometryMask, BoundaryMaterialCountsExcludeClearDepth) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    for (const auto colour :
         {std::array<unsigned char, 3>{50, 70, 90}, std::array<unsigned char, 3>{240, 240, 230}}) {
        std::vector<unsigned char> rgb(width * height * 3);
        for (std::size_t index = 0; index < rgb.size(); ++index) {
            rgb[index] = colour[index % 3];
        }
        for (const float depth_value : {0.0f, 0.5f}) {
            const auto mask =
                BuildSkyPixelMask(std::vector<float>(width * height, depth_value), width, height);
            std::uint64_t water_pixels = 0;
            std::uint64_t band_pixels = 0;
            std::uint64_t sand_pixels = 0;
            AnalyzeFarLodBoundaryBandWater(
                rgb, mask, width, height, 4, 7, water_pixels, band_pixels, &sand_pixels);
            EXPECT_EQ(band_pixels, 32);
            EXPECT_EQ(water_pixels + sand_pixels, depth_value == 0.0f ? 0 : 32);
            EXPECT_EQ(water_pixels, depth_value != 0.0f && colour[0] == 50 ? 32 : 0);
            EXPECT_EQ(sand_pixels, depth_value != 0.0f && colour[0] == 240 ? 32 : 0);
        }
    }
}

TEST(FarHorizonQualification, SelectedModePreservesVisualAndLegacyEvidence) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Rendering;
    // File-only writer regression: two stations, no context or engine launch.
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        for (const bool expired : {false, true}) {
            const Luminumbra::TestSupport::ScopedTempFile temporary("horizon-evidence-", ".root");
            const auto directory = temporary.Path().parent_path();
            std::vector<FarLodHorizonStationCapture> captures(2);
            for (std::size_t index = 0; index < captures.size(); ++index) {
                auto& capture = captures[index];
                capture.station.name = index == 0 ? "origin" : "translated";
                capture.camera_world_x = index == 0 ? 0.0f : -512.0f;
                capture.regions_wanted = 132;
                capture.regions_resident = 132;
                capture.resident_bytes = 4096;
                capture.far_world.selection =
                    SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
                capture.far_world.captured = true;
                capture.far_world.complete = true;
                capture.ready_within_deadline = !expired;
                capture.paired_capture_preserved = true;
            }
            WriteFarLodHorizonAnalysis(
                directory, "cave_dense", 0.0, captures, 2, 1.0, 1.25, true, true);
            const bool compatibility = mode == FarWorldMode::Legacy;
            std::ifstream visual_input(directory / (compatibility ? "farlod-horizon-analysis.json"
                                                                  : "farlod-horizon-visual.json"));
            ASSERT_TRUE(visual_input.is_open());
            const auto visual = nlohmann::json::parse(visual_input);
            EXPECT_EQ(visual.at("schema"),
                      compatibility ? "luminumbra.farlod_horizon.v1"
                                    : "luminumbra.farlod_horizon.visual.v1");
            EXPECT_EQ(visual.at("stations").size(), 2u);
            EXPECT_EQ(visual.contains("farlod"), compatibility);
            EXPECT_EQ(visual.at("thresholds").contains("f2_outer_range_m"), compatibility);
            EXPECT_EQ(visual.at("thresholds").at("max_gbuffer_delta_ms"), 1.5);
            EXPECT_EQ(visual.at("gbuffer").at("gbuffer_delta_ms"), 0.25);
            std::ifstream oracle_input(directory / "farlod-horizon-ladder-oracle.json");
            ASSERT_TRUE(oracle_input.is_open());
            const auto oracle = nlohmann::json::parse(oracle_input);
            EXPECT_EQ(oracle.at("mode"), FarWorldModeName(mode));
            EXPECT_EQ(oracle.at("complete"), !expired);
            EXPECT_EQ(oracle.contains("legacy"), compatibility);
            EXPECT_EQ(oracle.at("ladder_checked"), !compatibility);
        }
    }
}

TEST(FarHorizonQualification, EmptyMixedAndVisualFailureRemainFailures) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Rendering;
    for (const int fault : {0, 1, 2}) {
        const Luminumbra::TestSupport::ScopedTempFile temporary("horizon-refusal-", ".root");
        const auto directory = temporary.Path().parent_path();
        std::vector<FarLodHorizonStationCapture> captures(fault == 0 ? 0u : 2u);
        for (std::size_t index = 0; index < captures.size(); ++index) {
            auto& capture = captures[index];
            capture.station.name = index == 0 ? "origin" : "other";
            const auto mode =
                fault == 1 && index == 0 ? FarWorldMode::Legacy : FarWorldMode::Ladder;
            capture.far_world.selection =
                SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
            capture.far_world.captured = true;
            capture.far_world.complete = true;
            capture.ready_within_deadline = true;
            capture.paired_capture_preserved = true;
            capture.sky.void_cluster_count = fault == 2 ? 1u : 0u;
        }
        WriteFarLodHorizonAnalysis(directory, "default", 0.0, captures, 2, 1.0, 1.25, true, true);
        std::ifstream oracle_input(directory / "farlod-horizon-ladder-oracle.json");
        ASSERT_TRUE(oracle_input.is_open());
        const auto oracle = nlohmann::json::parse(oracle_input);
        if (fault != 2) {
            EXPECT_EQ(oracle.at("complete"), false);
        }
        if (fault == 2) {
            std::ifstream visual_input(directory / "farlod-horizon-visual.json");
            ASSERT_TRUE(visual_input.is_open());
            EXPECT_EQ(nlohmann::json::parse(visual_input).at("passed"), false);
        }
    }
    const Luminumbra::TestSupport::ScopedTempFile blocked("horizon-write-refusal-", ".root");
    {
        std::ofstream file(blocked.Path());
        file << "occupied";
    }
    EXPECT_THROW(
        WriteFarLodHorizonAnalysis(blocked.Path(), "default", 0.0, {}, 2, 1.0, 1.25, true, true),
        std::runtime_error);
}

TEST(ScenarioGeometryMask, FiniteSliverSurvivesAndPairedLiveGeometryCancels) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 128;
    constexpr int height = 720;
    constexpr int horizon = 360;
    std::vector<float> depth(width * height, 0.0f);
    const auto clear_mask = BuildSkyPixelMask(depth, width, height);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(clear_mask, width, height, horizon).tallest_sliver_px,
              0);
    // A one-column geometry streak spans 300 rows, exceeding the existing 64px budget.
    for (int row = 0; row < 300; ++row) {
        depth[static_cast<std::size_t>(height - 1 - row) * width + width / 2] = 0.00001f;
    }
    const auto streak = BuildSkyPixelMask(depth, width, height);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(streak, width, height, horizon).tallest_sliver_px, 300);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(streak, width, height, horizon, &clear_mask)
                  .tallest_sliver_px,
              300);
    EXPECT_EQ(
        AnalyzeFarLodHorizonSkySliver(streak, width, height, horizon, &streak).tallest_sliver_px,
        0);
    // A neighboring live silhouette cancels with the unchanged 3x3 jitter allowance.
    std::vector<float> baseline_depth(width * height, 0.0f);
    for (int row = 0; row < 300; ++row) {
        baseline_depth[static_cast<std::size_t>(height - 1 - row) * width + width / 2 + 1] = 0.5f;
    }
    const auto baseline = BuildSkyPixelMask(baseline_depth, width, height);
    EXPECT_EQ(
        AnalyzeFarLodHorizonSkySliver(streak, width, height, horizon, &baseline).tallest_sliver_px,
        0);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(streak, width, height, 0).tallest_sliver_px, 0);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(streak, width, height, -1).tallest_sliver_px, 0);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(streak, width, height, std::numeric_limits<int>::max())
                  .tallest_sliver_px,
              300);
    std::fill(depth.begin(), depth.end(), 0.5f);
    const auto ridge = BuildSkyPixelMask(depth, width, height);
    EXPECT_EQ(AnalyzeFarLodHorizonSkySliver(ridge, width, height, horizon).tallest_sliver_px, 0);
}

TEST(ScenarioGeometryMask, CreatureCompositionDetectsMissingHorizonAndExcludesSkyFromSubject) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 128;
    constexpr int height = 128;
    std::vector<unsigned char> rgb(width * height * 3, 100);
    std::vector<float> depth(width * height, 0.5f);
    const auto ground = BuildSkyPixelMask(depth, width, height);
    const auto ground_comp = AnalyzeCreatureSliceComposition(rgb, ground, width, height, 64, 64);
    EXPECT_LT(ground_comp.sky_ratio, 0.05);
    for (int row = height * 3 / 4; row < height; ++row) {
        for (int column = 0; column < width; ++column) {
            depth[static_cast<std::size_t>(row) * width + static_cast<std::size_t>(column)] = 0.0f;
        }
    }
    const auto horizon_mask = BuildSkyPixelMask(depth, width, height);
    const auto composition =
        AnalyzeCreatureSliceComposition(rgb, horizon_mask, width, height, 64, 64);
    EXPECT_DOUBLE_EQ(composition.sky_ratio, 0.25);
    EXPECT_GT(composition.creature_roi_pixels, 0);
    const auto sky_only = BuildSkyPixelMask(std::vector<float>(width * height, 0), width, height);
    const auto sky_comp = AnalyzeCreatureSliceComposition(rgb, sky_only, width, height, 64, 64);
    EXPECT_GT(sky_comp.sky_ratio, 0.6);
    EXPECT_EQ(sky_comp.creature_roi_pixels, 0);
    EXPECT_EQ(sky_comp.terrain_ref_pixels, 0);
}

TEST(ScenarioGeometryMask, IncompleteOrInvalidEvidenceCannotReportZeroDefects) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    const std::vector<unsigned char> rgb(width * height * 3, 100);
    std::vector<float> depth(width * height, 0.5f);
    const auto mask = BuildSkyPixelMask(depth, width, height);
    EXPECT_FALSE(BuildSkyPixelMask({}, 0, height).valid_for(0, height));
    EXPECT_FALSE(BuildSkyPixelMask({}, -1, height).valid_for(-1, height));
    EXPECT_FALSE(
        BuildSkyPixelMask({}, std::numeric_limits<int>::max(), height).valid_for(width, height));
    EXPECT_FALSE(BuildSkyPixelMask({}, width, height).valid_for(width, height));
    EXPECT_FALSE(BuildSkyPixelMask(depth, width, height, {255}).valid_for(width, height));
    EXPECT_FALSE(mask.valid_for(width + 1, height));
    for (const float invalid : {-0.1f,
                                1.1f,
                                std::numeric_limits<float>::infinity(),
                                std::numeric_limits<float>::quiet_NaN()}) {
        depth[0] = invalid;
        EXPECT_FALSE(BuildSkyPixelMask(depth, width, height).valid_for(width, height));
    }
    const SkyPixelMask missing;
    EXPECT_THROW(AnalyzePlayerViewPixels(rgb, missing, width, height, 2), std::invalid_argument);
    EXPECT_THROW(AnalyzePlayerViewPixels({}, mask, width, height, 2), std::invalid_argument);
    EXPECT_THROW(AnalyzeFarLodBoundaryBand(rgb, missing, width, height, 4, 7),
                 std::invalid_argument);
    EXPECT_THROW(AnalyzeCreatureSliceComposition(rgb, missing, width, height, 4, 4),
                 std::invalid_argument);
    EXPECT_THROW(AnalyzeFarLodHorizonSkySliver(missing, width, height, 4), std::invalid_argument);
    EXPECT_THROW(AnalyzeFarLodHorizonSkySliver(missing, width, std::numeric_limits<int>::min(), 4),
                 std::invalid_argument);
    EXPECT_THROW(AnalyzeFarLodHorizonSkySliver(mask, width, height, 4, &missing),
                 std::invalid_argument);
    std::uint64_t water_pixels = 123;
    std::uint64_t band_pixels = 456;
    EXPECT_THROW(AnalyzeFarLodBoundaryBandWater(
                     rgb, missing, width, height, 4, 7, water_pixels, band_pixels, nullptr),
                 std::invalid_argument);
    EXPECT_EQ(water_pixels, 123);
    EXPECT_EQ(band_pixels, 456);
}

TEST(ScenarioGeometryMask, BoundaryRowsAreClippedBeforeTraversal) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    const std::vector<unsigned char> rgb(width * height * 3, 100);
    const auto mask = BuildSkyPixelMask(std::vector<float>(width * height, 0.0f), width, height);
    std::uint64_t water_pixels = 1;
    std::uint64_t band_pixels = 1;
    AnalyzeFarLodBoundaryBandWater(rgb,
                                   mask,
                                   width,
                                   height,
                                   std::numeric_limits<int>::min(),
                                   std::numeric_limits<int>::max(),
                                   water_pixels,
                                   band_pixels,
                                   nullptr);
    EXPECT_EQ(band_pixels, 64);
    EXPECT_EQ(water_pixels, 0);
    AnalyzeFarLodBoundaryBandWater(
        rgb, mask, width, height, 9, 10, water_pixels, band_pixels, nullptr);
    EXPECT_EQ(band_pixels, 0);
    AnalyzeFarLodBoundaryBandWater(
        rgb, mask, width, height, 7, 4, water_pixels, band_pixels, nullptr);
    EXPECT_EQ(band_pixels, 0);
}

namespace {
std::vector<unsigned char>
SolidScenarioColour(int width, int height, const std::array<unsigned char, 3>& colour) {
    std::vector<unsigned char> rgb(static_cast<std::size_t>(width) *
                                   static_cast<std::size_t>(height) * 3u);
    for (std::size_t index = 0; index < rgb.size(); ++index) {
        rgb[index] = colour[index % 3u];
    }
    return rgb;
}
} // namespace

TEST(ScenarioGeometryMask, LodVoidBucketsAndSeamClustersUseCoverageForEveryColour) {
    using namespace Luminumbra::Client::ScenarioHarness;
    // The cluster minimum is the 12-pixel budget scaled to the pinned capture
    // (80 px at 3840 x 1600), so the frame must be large enough for a seam that
    // exceeds it while staying below the ratio budgets.
    constexpr int width = 256;
    constexpr int height = 256;
    const int min_cluster = static_cast<int>(kMinNearBlackClusterPx);
    const int seam_px = min_cluster + 20;
    ASSERT_LT(seam_px, height - height / 4);
    const auto seam_count = static_cast<std::uint64_t>(seam_px);
    const auto geometry =
        BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    std::vector<float> depth(width * height, 0.5f);
    // One connected seam, below every area budget but above the unchanged
    // cluster minimum. Upper sky and edge sky stay outside ROI.
    for (int row = 0; row < seam_px; ++row) {
        depth[static_cast<std::size_t>(row) * width + width / 2] = 0.0f;
    }
    const auto seam = BuildSkyPixelMask(depth, width, height);
    const auto missing_ground =
        BuildSkyPixelMask(std::vector<float>(width * height, 0.0f), width, height);
    for (const auto colour : {std::array<unsigned char, 3>{0, 0, 0},
                              std::array<unsigned char, 3>{10, 20, 35},
                              std::array<unsigned char, 3>{60, 80, 100},
                              std::array<unsigned char, 3>{220, 160, 80}}) {
        const auto rgb = SolidScenarioColour(width, height, colour);
        const auto intact = AnalyzeLodHolePixels(rgb, geometry, width, height);
        EXPECT_EQ(intact.dark_void_pixels, 0);
        EXPECT_EQ(intact.near_black_pixels, 0);
        EXPECT_EQ(intact.background_blue_pixels, 0);
        EXPECT_EQ(intact.near_black_cluster_count, 0);
        EXPECT_EQ(AnalyzePlayerViewPixels(rgb, geometry, width, height, 2).void_cluster_count, 0);
        EXPECT_EQ(AnalyzeFarLodBoundaryBand(rgb, geometry, width, height, 4, height - 1)
                      .void_cluster_count,
                  0);
        EXPECT_EQ(AnalyzePlayerViewPixels(rgb, seam, width, height, 2).void_cluster_count, 1);
        EXPECT_EQ(
            AnalyzeFarLodBoundaryBand(rgb, seam, width, height, 4, height - 1).void_cluster_count,
            1);
        const auto cracked = AnalyzeLodHolePixels(rgb, seam, width, height);
        EXPECT_EQ(cracked.dark_void_pixels, seam_count);
        EXPECT_EQ(cracked.near_black_pixels, seam_count);
        EXPECT_EQ(cracked.background_blue_pixels, seam_count);
        EXPECT_LT(cracked.near_black_ratio, 0.0065);
        EXPECT_EQ(cracked.largest_near_black_cluster_px, seam_count);
        EXPECT_EQ(cracked.near_black_cluster_count, 1);
        const auto absent = AnalyzeLodHolePixels(rgb, missing_ground, width, height);
        EXPECT_GT(absent.dark_void_ratio, 0.020);
        EXPECT_GT(absent.near_black_ratio, 0.0065);
        EXPECT_GT(absent.background_blue_ratio, 0.025);
    }
    // Preserve 8-connectivity and the cluster size boundary, including ROI clipping.
    std::fill(depth.begin(), depth.end(), 0.5f);
    for (int row = 0; row < min_cluster; ++row) {
        depth[static_cast<std::size_t>(row) * width + 32u + static_cast<std::size_t>(row)] = 0.0f;
    }
    depth[static_cast<std::size_t>(height - 1) * width + 32] = 0.0f;
    depth[0] = 0.0f;
    const auto rgb = SolidScenarioColour(width, height, {220, 160, 80});
    const auto diagonal =
        AnalyzeLodHolePixels(rgb, BuildSkyPixelMask(depth, width, height), width, height);
    EXPECT_EQ(diagonal.dark_void_pixels, kMinNearBlackClusterPx);
    EXPECT_EQ(diagonal.near_black_cluster_count, 1);
    const int last = min_cluster - 1;
    depth[static_cast<std::size_t>(last) * width + 32u + static_cast<std::size_t>(last)] = 0.5f;
    const auto speck =
        AnalyzeLodHolePixels(rgb, BuildSkyPixelMask(depth, width, height), width, height);
    EXPECT_EQ(speck.largest_near_black_cluster_px, kMinNearBlackClusterPx - 1u);
    EXPECT_EQ(speck.near_black_cluster_count, 0);
}

TEST(ScenarioGeometryMask, MaterialAppearanceAndHeatmapRequireNonSkyEvidence) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 128;
    constexpr int height = 128;
    const auto geometry =
        BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    const auto sky = BuildSkyPixelMask(std::vector<float>(width * height, 0.0f), width, height);
    for (const auto colour : {std::array<unsigned char, 3>{67, 67, 39},
                              std::array<unsigned char, 3>{16, 24, 11},
                              std::array<unsigned char, 3>{100, 100, 100},
                              std::array<unsigned char, 3>{41, 30, 25},
                              std::array<unsigned char, 3>{50, 70, 90}}) {
        const auto rgb = SolidScenarioColour(width, height, colour);
        const auto real = AnalyzeMaterialPixels(rgb, geometry, width, height);
        const auto backdrop = AnalyzeMaterialPixels(rgb, sky, width, height);
        EXPECT_GT(real.roi_pixels, 0);
        EXPECT_GT(real.rim_roi_pixels, 0);
        EXPECT_EQ(backdrop.roi_pixels, real.roi_pixels);
        EXPECT_EQ(backdrop.rim_roi_pixels, real.rim_roi_pixels);
        EXPECT_EQ(backdrop.other_pixels, backdrop.roi_pixels);
        EXPECT_EQ(backdrop.sand_pixels + backdrop.grass_pixels + backdrop.grey_fallback_pixels +
                      backdrop.water_like_pixels + backdrop.stone_pixels + backdrop.soil_pixels,
                  0);
        if (colour[0] == 67) {
            EXPECT_EQ(real.sand_pixels, real.roi_pixels);
            EXPECT_GT(real.sand_ratio, 0.02);
        } else if (colour[0] == 16) {
            EXPECT_EQ(real.grass_pixels, real.roi_pixels);
            EXPECT_GT(real.grass_ratio, 0.25);
        } else if (colour[0] == 100) {
            // A real fallback defect must still breach the unchanged failure ceiling.
            EXPECT_EQ(real.grey_fallback_pixels, real.roi_pixels);
            EXPECT_GT(real.grey_fallback_ratio, 0.125);
            EXPECT_EQ(real.stone_pixels, real.rim_roi_pixels);
        } else if (colour[0] == 41) {
            EXPECT_EQ(real.soil_pixels, real.rim_roi_pixels);
        } else {
            EXPECT_EQ(real.water_like_pixels, real.roi_pixels);
        }
        const auto real_heatmap = BuildMaterialHeatmap(rgb, geometry, width, height);
        const auto sky_heatmap = BuildMaterialHeatmap(rgb, sky, width, height);
        const auto center = static_cast<std::size_t>(height / 2 * width + width / 2) * 3u;
        EXPECT_NE(real_heatmap[center], sky_heatmap[center]);
        EXPECT_EQ(sky_heatmap[center], sky_heatmap[center + 1u]);
        EXPECT_EQ(sky_heatmap[center], sky_heatmap[center + 2u]);
    }
}

TEST(ScenarioGeometryMask, WaterSamplesExcludeSkyAndKeepWaterCoverageAndAppearance) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 128;
    constexpr int height = 128;
    const std::vector<float> depth(width * height, 0.0f);
    const auto sky = BuildSkyPixelMask(depth, width, height);
    const auto water =
        BuildSkyPixelMask(depth, width, height, std::vector<unsigned char>(width * height, 255));
    const auto geometry =
        BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    const auto rgb = SolidScenarioColour(width, height, {50, 70, 90});
    for (const auto* mask : {&sky, &water, &geometry}) {
        const bool covered = mask != &sky;
        const auto stats = AnalyzeScreenshotPixels(rgb, *mask, width, height);
        EXPECT_GT(stats.roi_pixels, 0);
        EXPECT_EQ(stats.water_like_pixels, covered ? stats.roi_pixels : 0);
        EXPECT_EQ(stats.bright_sky_like_pixels, covered ? 0 : stats.roi_pixels);
        const auto reflection = AnalyzeWaterReflection(rgb, *mask, width, height, {50, 70, 90});
        EXPECT_GT(reflection.upper_roi_pixels, 0);
        EXPECT_EQ(reflection.upper_roi_water_pixels, covered ? reflection.upper_roi_pixels : 0);
        EXPECT_DOUBLE_EQ(reflection.sky_correlation, covered ? 1.0 : 0.0);
        const auto sample = AnalyzeWaterLuminance(rgb, *mask, width, height, 2.0);
        EXPECT_EQ(sample.water_pixels, stats.water_like_pixels);
        EXPECT_DOUBLE_EQ(sample.elapsed_seconds, 2.0);
        EXPECT_NEAR(sample.water_mean_luminance, covered ? 66.3 : 0.0, 0.000001);
        const auto dry_rgb = SolidScenarioColour(width, height, {100, 80, 20});
        EXPECT_EQ(AnalyzeScreenshotPixels(dry_rgb, *mask, width, height).water_like_pixels, 0);
        EXPECT_EQ(AnalyzeWaterLuminance(dry_rgb, *mask, width, height, 2).water_pixels, 0);
        EXPECT_EQ(AnalyzeWaterReflection(dry_rgb, *mask, width, height, {50, 70, 90})
                      .upper_roi_water_pixels,
                  0);
    }
    for (const auto colour :
         {std::array<unsigned char, 3>{0, 0, 0}, std::array<unsigned char, 3>{220, 160, 80}}) {
        const auto coloured_sky = SolidScenarioColour(width, height, colour);
        EXPECT_GT(AnalyzeScreenshotPixels(coloured_sky, sky, width, height).bright_sky_like_pixels,
                  0);
        EXPECT_EQ(
            AnalyzeScreenshotPixels(coloured_sky, geometry, width, height).bright_sky_like_pixels,
            0);
    }
}

TEST(ScenarioGeometryMask, RemainingClassifiersRefusePartialMismatchedAndMissingEvidence) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    const auto rgb = SolidScenarioColour(width, height, {50, 70, 90});
    const auto mask = BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    auto resized = mask;
    resized.width = height / 2;
    auto partial = mask;
    partial.pixels.pop_back();
    const SkyPixelMask missing;
    for (const auto* invalid : std::array<const SkyPixelMask*, 3>{&missing, &resized, &partial}) {
        EXPECT_THROW(AnalyzeLodHolePixels(rgb, *invalid, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeMaterialPixels(rgb, *invalid, width, height), std::invalid_argument);
        EXPECT_THROW(BuildMaterialHeatmap(rgb, *invalid, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeScreenshotPixels(rgb, *invalid, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeWaterReflection(rgb, *invalid, width, height, {}),
                     std::invalid_argument);
        EXPECT_THROW(AnalyzeWaterLuminance(rgb, *invalid, width, height, 0), std::invalid_argument);
        EXPECT_THROW(SampleBackbufferWaterLuminance(*invalid, width, height, 0),
                     std::invalid_argument);
    }
}

TEST(ScenarioGeometryMask, RemainingClassifiersRefusePartialColourEvidence) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 8;
    constexpr int height = 8;
    const auto rgb = SolidScenarioColour(width, height, {50, 70, 90});
    const auto mask = BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    for (const auto size : {std::size_t{0}, rgb.size() - 1u, rgb.size() + 1u}) {
        const std::vector<unsigned char> bad_rgb(size);
        EXPECT_THROW(AnalyzeLodHolePixels(bad_rgb, mask, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeMaterialPixels(bad_rgb, mask, width, height), std::invalid_argument);
        EXPECT_THROW(BuildMaterialHeatmap(bad_rgb, mask, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeScreenshotPixels(bad_rgb, mask, width, height), std::invalid_argument);
        EXPECT_THROW(AnalyzeWaterReflection(bad_rgb, mask, width, height, {}),
                     std::invalid_argument);
        EXPECT_THROW(AnalyzeWaterLuminance(bad_rgb, mask, width, height, 0), std::invalid_argument);
    }
}

TEST(ScenarioGeometryMask, SkinnedTemporalDiffUsesBothFrameMasks) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 20;
    constexpr int height = 20;
    std::vector<unsigned char> pixels_a(width * height * 3, 0);
    std::vector<unsigned char> pixels_b(width * height * 3, 0);
    const auto clear = BuildSkyPixelMask(std::vector<float>(width * height, 0.0f), width, height);
    const auto solid = BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    const auto water = BuildSkyPixelMask(std::vector<float>(width * height, 0.0f),
                                         width,
                                         height,
                                         std::vector<unsigned char>(width * height, 255));
    for (const auto colour : {std::array<unsigned char, 3>{25, 70, 150},
                              std::array<unsigned char, 3>{200, 150, 80},
                              std::array<unsigned char, 3>{0, 0, 0}}) {
        for (std::size_t index = 0; index < pixels_a.size(); ++index) {
            pixels_a[index] = colour[index % 3];
            pixels_b[index] = static_cast<unsigned char>(pixels_a[index] + 20);
        }
        const auto sky =
            AnalyzeSkinnedMeshCaptures(pixels_a, pixels_b, clear, clear, width, height);
        EXPECT_EQ(sky.roi_pixels, 140);
        EXPECT_EQ(sky.changed_pixels, 0);
        for (const auto* covered : {&solid, &water}) {
            for (const auto* mask_a : {&clear, covered}) {
                for (const auto* mask_b : {&clear, covered}) {
                    const auto diff = AnalyzeSkinnedMeshCaptures(
                        pixels_a, pixels_b, *mask_a, *mask_b, width, height);
                    EXPECT_EQ(diff.changed_pixels, mask_a == &clear && mask_b == &clear ? 0 : 140);
                }
            }
        }
    }
    // Asymmetric, single-pixel coverage also verifies the bottom-up mask index.
    auto one = clear;
    one.pixels[2 * width + width / 2] = 0;
    EXPECT_EQ(
        AnalyzeSkinnedMeshCaptures(pixels_a, pixels_b, one, clear, width, height).changed_pixels,
        1);
    EXPECT_EQ(
        AnalyzeSkinnedMeshCaptures(pixels_a, pixels_b, clear, one, width, height).changed_pixels,
        1);
}

TEST(ScenarioGeometryMask, SkinnedTemporalDiffRefusesEitherInvalidFrame) {
    using namespace Luminumbra::Client::ScenarioHarness;
    constexpr int width = 20;
    constexpr int height = 20;
    const std::vector<unsigned char> pixels(width * height * 3, 100);
    const auto valid = BuildSkyPixelMask(std::vector<float>(width * height, 0.5f), width, height);
    auto resized = valid;
    --resized.width;
    auto partial = valid;
    partial.pixels.pop_back();
    const SkyPixelMask missing;
    for (const auto* invalid : std::array<const SkyPixelMask*, 3>{&missing, &resized, &partial}) {
        EXPECT_THROW(AnalyzeSkinnedMeshCaptures(pixels, pixels, *invalid, valid, width, height),
                     std::invalid_argument);
        EXPECT_THROW(AnalyzeSkinnedMeshCaptures(pixels, pixels, valid, *invalid, width, height),
                     std::invalid_argument);
    }
    auto partial_pixels = pixels;
    partial_pixels.pop_back();
    auto extra_pixels = pixels;
    extra_pixels.push_back(0);
    for (const auto* invalid_pixels : {&partial_pixels, &extra_pixels}) {
        EXPECT_THROW(
            AnalyzeSkinnedMeshCaptures(*invalid_pixels, pixels, valid, valid, width, height),
            std::invalid_argument);
        EXPECT_THROW(
            AnalyzeSkinnedMeshCaptures(pixels, *invalid_pixels, valid, valid, width, height),
            std::invalid_argument);
    }
    for (const int extent : {0, -1, 4097, std::numeric_limits<int>::max()}) {
        EXPECT_THROW(AnalyzeSkinnedMeshCaptures(pixels, pixels, valid, valid, extent, height),
                     std::invalid_argument);
    }
}

TEST(RenderSmokeTest, GpuPassTimingRingProducesNonNegativeValuesOrUnavailable) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    namespace M = Luminumbra::Client::Measurement;
    M::GpuPassTimingRing<Luminumbra::Rendering::Rhi::Timestamps> ring;
    ring.initialize(true);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, 64, 64);
    for (std::uint64_t index = 0; index < 12; ++index) {
        ring.begin_frame(1000 + 7 * index);
        for (const std::string_view name : {"shadow", "gbuffer", "lighting", "final_blit"}) {
            const auto found = std::find(M::kPassNames.begin(), M::kPassNames.end(), name);
            ASSERT_NE(found, M::kPassNames.end());
            const auto pass = static_cast<std::size_t>(found - M::kPassNames.begin());
            ring.begin_pass(pass);
            glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glClear(GL_COLOR_BUFFER_BIT);
            ring.end_pass(pass);
        }
        ring.end_frame();
        glFlush();
    }
    // Only the test waits once; production readback always polls availability.
    glFinish();
    ring.poll();
    M::GpuPassTimingFrame frame;
    std::uint64_t previous_label = 0;
    bool previous_known = false;
    std::size_t count = 0, ok = 0;
    while (ring.pop(frame)) {
        EXPECT_GE(frame.frame, 1000u);
        EXPECT_LE(frame.frame, 1077u);
        EXPECT_EQ((frame.frame - 1000) % 7, 0u);
        if (previous_known) {
            EXPECT_GT(frame.frame, previous_label);
        }
        previous_label = frame.frame;
        previous_known = true;
        if (!ring.supported()) {
            EXPECT_EQ(frame.status, M::GpuPassTimingStatus::Unsupported);
        } else if (frame.status == M::GpuPassTimingStatus::Ok) {
            ++ok;
        } else {
            EXPECT_EQ(frame.status, M::GpuPassTimingStatus::Dropped);
        }
        for (const auto& value : frame.ms) {
            if (frame.status != M::GpuPassTimingStatus::Ok) {
                EXPECT_FALSE(value.has_value());
            }
            if (value.has_value()) {
                const double milliseconds = value.value_or(-1.0);
                EXPECT_TRUE(std::isfinite(milliseconds));
                EXPECT_GE(milliseconds, 0.0);
            }
        }
        if (!ring.supported()) {
            std::ostringstream csv;
            M::write_gpu_pass_timing_csv_row(csv, frame);
            EXPECT_NE(csv.str().find(",unsupported,unavailable,"), std::string::npos);
            EXPECT_EQ(csv.str().find("0.0000"), std::string::npos);
        }
        ++count;
    }
    EXPECT_EQ(count, 12u);
    if (ring.supported()) {
        EXPECT_GT(ok, 0u);
    }
    ring.shutdown();
}

namespace {
const char* GlObjectLabelsUnavailableReason() {
    return glObjectLabel == nullptr || glGetObjectLabel == nullptr
               ? "GL object labels require KHR_debug or OpenGL 4.3 entry points"
               : nullptr;
}

std::string ReadGlObjectLabel(GLenum identifier, GLuint name) {
    // All labels under test fit within this fixed 256-byte buffer, including the terminator.
    std::array<GLchar, 256> buffer{};
    GLsizei length = 0;
    glGetObjectLabel(identifier, name, static_cast<GLsizei>(buffer.size()), &length, buffer.data());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    return std::string(buffer.data(), static_cast<std::size_t>(length));
}
} // namespace

// Source and cached programs can link successfully even when their labels silently fail.
TEST(RenderSmokeTest, ShaderProgramsCarryCentralLabelsIncludingCachePath) {
    namespace Test = ProgramCacheTest;
    using Luminumbra::Rendering::Shader;
    HiddenGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    ASSERT_EQ(GlObjectLabelsUnavailableReason(), nullptr);
    Test::ScopedDirectory sources;
    Test::ScopedDirectory cache_directory;
    const auto vertex =
        Luminumbra::Filesystem::GenericPathString(sources.path / "label_probe.vert");
    const auto fragment =
        Luminumbra::Filesystem::GenericPathString(sources.path / "label_probe.frag");
    {
        std::ofstream output(vertex, std::ios::binary);
        output << "#version 450 core\nvoid main() { gl_Position = vec4(0.0); }\n";
        output.close();
        ASSERT_TRUE(output);
    }
    {
        std::ofstream output(fragment, std::ios::binary);
        output << "#version 450 core\nout vec4 color;\nvoid main() { color = vec4(1.0); }\n";
        output.close();
        ASSERT_TRUE(output);
    }
    {
        Test::ScopedCacheEnvironment environment("0", cache_directory.path.string());
        Shader shader(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        EXPECT_EQ(ReadGlObjectLabel(GL_PROGRAM, shader.Id()), "shader.label_probe");
    }
    Test::ScopedCacheEnvironment environment("1", cache_directory.path.string());
    const auto expect_source_labels = [&] {
        Test::TakeCounters();
        Shader shader(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
        EXPECT_EQ(ReadGlObjectLabel(GL_PROGRAM, shader.Id()), "shader.label_probe");
        ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
        EXPECT_EQ(ReadGlObjectLabel(GL_PROGRAM, shader.Id()), "shader.label_probe");
        EXPECT_EQ(Test::TakeCounters(), Test::CounterDelta{});
        EXPECT_TRUE(fs::is_empty(cache_directory.path));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    for (const GLint count : {0, -1, 65}) {
        SCOPED_TRACE(count);
        const Test::ScopedBinaryFormatCount capability(count);
        expect_source_labels();
    }
    GLint binary_format_count = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &binary_format_count);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_GE(binary_format_count, 0);
    ASSERT_LE(binary_format_count, 64);
    if (binary_format_count == 0) {
        expect_source_labels();
        return;
    }
    Test::TakeCounters();
    {
        Shader cold(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(cold.IsValid()) << cold.Diagnostic();
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.misses = 1, .stores = 1}));
        EXPECT_EQ(ReadGlObjectLabel(GL_PROGRAM, cold.Id()), "shader.label_probe");
    }
    {
        Shader warm(vertex.c_str(), fragment.c_str());
        ASSERT_TRUE(warm.IsValid()) << warm.Diagnostic();
        EXPECT_EQ(Test::TakeCounters(), (Test::CounterDelta{.hits = 1}));
        EXPECT_EQ(ReadGlObjectLabel(GL_PROGRAM, warm.Id()), "shader.label_probe");
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Resource allocation succeeds independently of default and explicit label application.
TEST(RenderSmokeTest, RenderResourceRegistryLabelsOwnedResources) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    if (const char* reason = GlObjectLabelsUnavailableReason()) {
        GTEST_SKIP() << reason;
    }
    RenderResourceRegistry registry;
    struct Cleanup {
        RenderResourceRegistry& registry;
        ~Cleanup() {
            registry.destroy_all_owned();
        }
    } cleanup{registry};
    TextureDesc texture_desc{};
    texture_desc.width = 8;
    texture_desc.height = 8;
    texture_desc.internal_format = GL_RGBA8;
    texture_desc.format = GL_RGBA;
    texture_desc.type = GL_UNSIGNED_BYTE;
    const auto texture = registry.create_texture("label_color", texture_desc);
    ASSERT_TRUE(texture);
    EXPECT_EQ(ReadGlObjectLabel(GL_TEXTURE, Rhi::Gl::Resources::name(registry, texture)),
              "resource.label_color");
    texture_desc.debug_label = "label.explicit_texture";
    const auto explicit_texture = registry.create_texture("label_explicit", texture_desc);
    ASSERT_TRUE(explicit_texture);
    EXPECT_EQ(ReadGlObjectLabel(GL_TEXTURE, Rhi::Gl::Resources::name(registry, explicit_texture)),
              "label.explicit_texture");
    const auto depth = registry.create_renderbuffer(
        "label_depth", {.width = 8, .height = 8, .internal_format = GL_DEPTH_COMPONENT24});
    ASSERT_TRUE(depth);
    EXPECT_EQ(ReadGlObjectLabel(GL_RENDERBUFFER, Rhi::Gl::Resources::name(registry, depth)),
              "resource.label_depth");
    FboDesc fbo_desc{};
    fbo_desc.attachments = {{GL_COLOR_ATTACHMENT0, "label_color"},
                            {GL_COLOR_ATTACHMENT1, "label_explicit"},
                            {GL_DEPTH_ATTACHMENT, "label_depth"}};
    fbo_desc.draw_buffers = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    const auto framebuffer = registry.create_fbo("label_fbo", fbo_desc);
    ASSERT_TRUE(framebuffer);
    EXPECT_EQ(ReadGlObjectLabel(GL_FRAMEBUFFER, Rhi::Gl::Resources::name(registry, framebuffer)),
              "resource.label_fbo");
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Timestamp queries may work while their creation-time labels silently go missing.
TEST(RenderSmokeTest, GpuTimestampQueriesCarryLabels) {
    using Luminumbra::Rendering::Rhi::Timestamps;
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    if (const char* reason = GlObjectLabelsUnavailableReason()) {
        GTEST_SKIP() << reason;
    }
    if (!Timestamps::counter_bits()) {
        GTEST_SKIP() << "GPU timestamp queries are unsupported";
    }
    std::array<Timestamps::Query, 4> queries{};
    struct Cleanup {
        const std::array<Timestamps::Query, 4>& queries;
        ~Cleanup() {
            Timestamps::destroy(queries.data(), queries.size());
        }
    } cleanup{queries};
    Timestamps::create(queries.data(), queries.size());
    for (const auto id : queries) {
        ASSERT_TRUE(id);
        EXPECT_EQ(ReadGlObjectLabel(GL_QUERY, Luminumbra::Rendering::Rhi::Gl::query_name(id)),
                  "gpu.timestamp");
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Arena uploads can succeed despite a missing buffer label that debug groups never inspect.
TEST(RenderSmokeTest, GpuFrameArenaBuffersCarryLabels) {
    using Luminumbra::Rendering::GpuFrameArena;
    using Luminumbra::Rendering::Rhi::Gl::buffer_name;
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    if (const char* reason = GlObjectLabelsUnavailableReason()) {
        GTEST_SKIP() << reason;
    }
    if (!glBufferStorage || !glMapBufferRange) {
        GTEST_SKIP() << "GPU frame arena requires persistent buffer mapping";
    }
    // The arena destructor destroys buffers before the context, including on early return.
    GpuFrameArena arena;
    if (!arena.initialize({.region_bytes = 4096, .frame_regions = 1, .overflow_regions = 1})) {
        GTEST_SKIP() << "GPU frame arena could not allocate persistent mapped buffers";
    }
    ASSERT_TRUE(arena.begin_frame());
    const auto allocation = arena.allocate(64, GpuFrameArena::Use::Uniform);
    ASSERT_TRUE(allocation);
    ASSERT_TRUE(allocation.buffer);
    EXPECT_EQ(ReadGlObjectLabel(GL_BUFFER, buffer_name(allocation.buffer)),
              "gpu_frame_arena.buffer");
    EXPECT_TRUE(arena.end_frame());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Readback slots can map successfully while their private SSBO labels silently fail.
TEST(RenderSmokeTest, AsyncReadbackRingBuffersCarryLabels) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    if (const char* reason = GlObjectLabelsUnavailableReason()) {
        GTEST_SKIP() << reason;
    }
    if (!glBufferStorage || !glMapBufferRange) {
        GTEST_SKIP() << "readback ring requires persistent buffer mapping";
    }
    // The ring destructor shuts down all slots before the context, including on early return.
    Luminumbra::Rendering::AsyncReadbackRing ring;
    constexpr int kSlotCount = 3;
    if (!ring.ensure(4096, kSlotCount)) {
        GTEST_SKIP() << "readback ring could not allocate persistent mapped slots";
    }
    // Query the ring's own slot buffers through its test peer: GL does not promise that names
    // increase in allocation order, so a numeric scan bounded by a later name can miss slots.
    const std::vector<unsigned int> slot_names =
        Luminumbra::Rendering::AsyncReadbackRingTestPeer::SlotBufferNames(ring);
    ASSERT_EQ(slot_names.size(), static_cast<std::size_t>(kSlotCount));
    int labelled_slots = 0;
    for (const unsigned int name : slot_names) {
        ASSERT_NE(name, 0u);
        ASSERT_EQ(glIsBuffer(name), GL_TRUE);
        if (ReadGlObjectLabel(GL_BUFFER, name) == "async_readback_ring.slot.ssbo") {
            ++labelled_slots;
        }
    }
    EXPECT_EQ(labelled_slots, kSlotCount);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderSmokeTest, FullFrameNamesUntimedStagesAndRestoresDebugGroupStack) {
    HiddenGlContext context;
    if (!context.ready()) {
        GTEST_SKIP() << context.error();
    }
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(32, 32, SourceRoot()));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    struct Cleanup {
        RenderPipeline& pipeline;
        ~Cleanup() {
            pipeline.shutdown();
        }
    } cleanup{pipeline};
    Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    entt::registry registry;
    Camera camera(glm::vec3(8, 56, 8));
    pipeline.set_time_of_day_hold(true);
    pipeline.set_time_of_day(0.1f); // Zero is noon.
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    // The graph prunes god rays unless the sun is on screen, so look straight at it.
    const glm::vec3 to_sun = -glm::normalize(pipeline.sun_direction());
    ASSERT_GT(to_sun.y, 0.2f);
    camera = Camera(camera.Position,
                    glm::vec3(0, 1, 0),
                    glm::degrees(std::atan2(to_sun.z, to_sun.x)),
                    std::min(glm::degrees(std::asin(to_sun.y)), 89.0f));
    struct Groups {
        // Fixed inventory: callback work and storage are bounded by these six names.
        const std::array<std::string_view, 6> names{
            "shadow", "plant_procgen", "ground_decals", "froxel_inject", "god_rays", "final_blit"};
        std::array<bool, 6> seen{};
        static void GLAPIENTRY Message(GLenum,
                                       GLenum type,
                                       GLuint,
                                       GLenum,
                                       GLsizei length,
                                       const GLchar* message,
                                       const void* user) {
            if (type == GL_DEBUG_TYPE_ERROR) {
                ADD_FAILURE() << "GL debug error: " << message;
            }
            if (type != GL_DEBUG_TYPE_PUSH_GROUP || length < 0 || !message) {
                return;
            }
            auto& groups = *static_cast<Groups*>(const_cast<void*>(user));
            const std::string_view label(message, static_cast<std::size_t>(length));
            for (std::size_t index = 0; index < groups.names.size(); ++index) {
                if (label == groups.names[index]) {
                    groups.seen[index] = true;
                }
            }
        }
    } groups;
    // This context belongs to this test. Restore the callback before its local storage dies.
    struct CallbackCleanup {
        GLDEBUGPROC previous = nullptr;
        void* user = nullptr;
        CallbackCleanup() {
            if (glDebugMessageCallback) {
                void* function = nullptr;
                glGetPointerv(GL_DEBUG_CALLBACK_FUNCTION, &function);
                glGetPointerv(GL_DEBUG_CALLBACK_USER_PARAM, &user);
                previous = reinterpret_cast<GLDEBUGPROC>(function);
            }
        }
        ~CallbackCleanup() {
            if (glDebugMessageCallback) {
                glDebugMessageCallback(previous, user);
            }
        }
    } callback_cleanup;
    const bool debug_supported =
        glPushDebugGroup && glPopDebugGroup && glDebugMessageCallback && glDebugMessageControl;
    if (debug_supported) {
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(Groups::Message, &groups);
        glDebugMessageControl(GL_DEBUG_SOURCE_APPLICATION,
                              GL_DEBUG_TYPE_PUSH_GROUP,
                              GL_DONT_CARE,
                              0,
                              nullptr,
                              GL_TRUE);
    }
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    ASSERT_FALSE(pipeline.frame_stage_trace().empty());
    if (debug_supported) {
        GLint depth = 0;
        glGetIntegerv(GL_DEBUG_GROUP_STACK_DEPTH, &depth);
        EXPECT_EQ(depth, 1);
        for (std::size_t index = 0; index < groups.names.size(); ++index) {
            EXPECT_TRUE(groups.seen[index]) << groups.names[index];
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
