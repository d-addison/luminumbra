#include "TerrainCullingTestPeer.h"
#include "luminumbra_client/rendering/passes/PassGlHelpers.h"

#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <array>
#include <set>

namespace {

using Luminumbra::IVec3;

std::vector<IVec3> FixtureGrid() {
    using namespace Luminumbra;
    std::vector<IVec3> chunks;
    for (int z = -4; z <= 4; ++z)
        for (int y = 0; y <= 1; ++y)
            for (int x = -4; x <= 4; ++x)
                chunks.emplace_back(x, y, z);
    return chunks;
}

// Compares the culler against a per-chunk corner oracle for one camera pose and yaw.
void ExpectCullMatchesOracle(const std::vector<IVec3>& chunks,
                             const glm::vec3& camera,
                             float yaw_degrees) {
    using namespace Luminumbra;
    const glm::vec3 forward(
        std::cos(glm::radians(yaw_degrees)), 0.0f, std::sin(glm::radians(yaw_degrees)));
    const auto matrix = glm::transpose(glm::perspective(glm::radians(45.0f), 2.4f, 0.1f, 3200.0f) *
                                       glm::lookAt(camera, camera + forward, glm::vec3(0, 1, 0)));
    const glm::vec4 planes[6] = {matrix[3] + matrix[0],
                                 matrix[3] - matrix[0],
                                 matrix[3] + matrix[1],
                                 matrix[3] - matrix[1],
                                 matrix[3] + matrix[2],
                                 matrix[3] - matrix[2]};
    std::set<ChunkID> expected;
    for (const auto& coords : chunks) {
        bool excluded = false;
        for (const auto& plane : planes) {
            bool any_corner_inside = false;
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 point(
                    static_cast<float>((coords.x + ((corner & 1) != 0)) * CHUNK_SIZE_X),
                    static_cast<float>((coords.y + ((corner & 2) != 0)) * CHUNK_SIZE_Y),
                    static_cast<float>((coords.z + ((corner & 4) != 0)) * CHUNK_SIZE_Z));
                any_corner_inside |= glm::dot(plane, glm::vec4(point, 1)) >= 0.0f;
            }
            excluded |= !any_corner_inside;
        }
        if (!excluded)
            expected.insert(Chunk::calculate_id(coords));
    }
    const auto visible = Rendering::TerrainCullingTestPeer::Cull(chunks, planes);
    EXPECT_EQ(visible, expected);
    EXPECT_TRUE(visible.contains(Chunk::calculate_id(IVec3(0, 1, 0))));
}

} // namespace

TEST(TerrainCulling, DiagnosticBypassSubmitsEveryLoadedChunkOutsideTheFrustum) {
    using namespace Luminumbra;
    const auto chunks = FixtureGrid();
    // The first plane excludes the entire hierarchy. The second pose cuts through leaves.
    for (const float offset : {-1000.0f, 0.0f}) {
        glm::vec4 planes[6]{};
        planes[0] = glm::vec4(1.0f, 0.0f, 0.0f, offset);
        EXPECT_LT(Rendering::TerrainCullingTestPeer::Cull(chunks, planes).size(), chunks.size());
        const auto all = Rendering::TerrainCullingTestPeer::Cull(chunks, planes, false);
        ASSERT_EQ(all.size(), chunks.size());
        for (const auto& coords : chunks)
            EXPECT_TRUE(all.contains(Chunk::calculate_id(coords)));
    }
}

TEST(TerrainCulling, MatchesWholeChunkBoundsWhenCameraStraddlesPartitionPlanes) {
    const auto chunks = FixtureGrid();

    // The root split is x=z=8, through the centers of the nearest chunks.
    // A loaded fill at (8,17,3) must remain visible from the saved camera pose.
    for (const float offset : {-0.01f, 0.01f, 0.415f}) {
        for (const float yaw : {-90.0f, 0.0f, 90.0f, 180.0f}) {
            SCOPED_TRACE(testing::Message() << "offset=" << offset << " yaw=" << yaw);
            ExpectCullMatchesOracle(chunks, glm::vec3(8.0f + offset, 17.125f, 8.01f), yaw);
        }
    }
}

// Exact saved camera pose from GitHub issue 62 (pitch is 0, so the forward vector stays
// horizontal as in the test above). The fill at (8,17,3) lies in chunk (0,1,0), which the
// helper's contains check requires to be visible.
TEST(TerrainCulling, SavedCameraPoseKeepsLoadedFillVisible) {
    const auto chunks = FixtureGrid();
    SCOPED_TRACE("issue 62 saved pose");
    ExpectCullMatchesOracle(chunks, glm::vec3(8.415f, 17.124952f, 8.01f), -90.0f);
}

// A slow pan must never cull against an earlier pose. The right screen edge is where chunks
// enter view during a rightward turn; a plane set carried over from a previous frame left
// the newly exposed strip culled, and the empty dome behind it drew as a black wedge.
TEST(TerrainCulling, SlowPanCullsAgainstThisFramesPlanes) {
    using namespace Luminumbra;
    ASSERT_TRUE(glfwInit());
    struct GlLifetime {
        GLFWwindow* window = nullptr;
        ~GlLifetime() {
            if (window)
                glfwDestroyWindow(window);
            glfwTerminate();
        }
    } gl;
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    gl.window = glfwCreateWindow(16, 16, "pan", nullptr, nullptr);
    ASSERT_NE(gl.window, nullptr);
    glfwMakeContextCurrent(gl.window);
    ASSERT_TRUE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)));

    Rendering::RenderPipeline pipeline;
    constexpr u32 kWidth = 1920;
    constexpr u32 kHeight = 1080;
    constexpr float kPanDegreesPerFrame = 0.12f;
    Rendering::Camera camera(
        glm::vec3(14.0f, 25.0132f, 16.0f), glm::vec3(0.0f, 1.0f, 0.0f), -159.15f, -3.4f);
    camera.SelectFarWorldPlane(Rendering::FarWorldMode::Legacy);
    // The test camera advances well past the 2.9 degree swing that a stale plane set
    // tolerated, so any carried-over planes disagree with the live pose.
    for (int frame = 0; frame < 60; ++frame) {
        SCOPED_TRACE(testing::Message() << "frame=" << frame);
        camera.Yaw = -159.15f + kPanDegreesPerFrame * static_cast<float>(frame);
        camera.updateCameraVectors();
        glm::vec4 planes[6];
        Rendering::TerrainCullingTestPeer::PrepareCamera(
            pipeline, camera, kWidth, kHeight, glm::vec2(0.0f), planes);

        const glm::mat4 view_projection =
            camera.GetProjectionMatrix(kWidth, kHeight) * camera.GetViewMatrix();
        glm::vec4 fresh[6];
        Rendering::PassGl::ExtractFrustumPlanes(view_projection, fresh);
        for (int i = 0; i < 6; ++i) {
            EXPECT_EQ(planes[i], fresh[i]) << "plane " << i;
        }

        // World points just inside the right screen edge must be inside the published
        // planes, and a chunk holding such a point must survive the culler.
        const glm::mat4 inverse = glm::inverse(view_projection);
        for (const float ndc_depth : {0.02f, 0.005f}) {
            for (const float ndc_y : {-0.5f, 0.0f, 0.5f}) {
                const glm::vec4 clip = inverse * glm::vec4(0.995f, ndc_y, ndc_depth, 1.0f);
                const glm::vec3 point = glm::vec3(clip) / clip.w;
                for (const auto& plane : planes) {
                    EXPECT_GE(glm::dot(plane, glm::vec4(point, 1.0f)), 0.0f);
                }
                const IVec3 coords(static_cast<int>(std::floor(point.x / CHUNK_SIZE_X)),
                                   static_cast<int>(std::floor(point.y / CHUNK_SIZE_Y)),
                                   static_cast<int>(std::floor(point.z / CHUNK_SIZE_Z)));
                EXPECT_TRUE(Rendering::TerrainCullingTestPeer::Cull({coords}, planes)
                                .contains(Chunk::calculate_id(coords)));
            }
        }
    }
}
