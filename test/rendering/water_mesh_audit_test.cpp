#include "luminumbra_client/rendering/WaterMeshAudit.h"

#include <gtest/gtest.h>

#include <array>
#include <limits>

namespace Luminumbra::Rendering {
namespace {
VoxelVertex Vertex(float x, float y, float z) {
    return {Vec3(x, y, z), Vec3(0, 1, 0), 0};
}
WaterMeshHorizonFrame Counts(const WaterMeshSummary& summary, double eye = 1.8) {
    return CountAboveEye(std::span(&summary, 1), eye);
}
TEST(WaterMeshAudit, SixSlabsAndSpikeAreRed) {
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    for (u32 i = 0; i < 6; ++i) {
        const auto first = static_cast<u32>(vertices.size());
        const auto x = static_cast<float>(i);
        vertices.insert(
            vertices.end(),
            {Vertex(x, 5, 0), Vertex(x + 1, 5, 0), Vertex(x + 1, 12, 1), Vertex(x, 12, 1)});
        indices.insert(indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }
    const auto slabs = SummarizeWaterMesh(vertices, indices, glm::vec3(0));
    EXPECT_EQ(slabs.horizontal_lowest_y.size(), 0);
    EXPECT_EQ(slabs.tilted_lowest_y.size(), slabs.triangles);
    auto result = Counts(slabs);
    EXPECT_EQ(result.triangles, 12);
    EXPECT_EQ(result.above_horizon_triangles, 12);
    EXPECT_EQ(result.tilted_above_horizon_triangles, 12);
    EXPECT_EQ(result.near_vertical_triangles, 12);
    const std::array spike{Vertex(0, 0, 0), Vertex(1, 0, 0), Vertex(0, 12, 0.1f)};
    const std::array<u32, 3> triangle{0, 1, 2};
    result = Counts(SummarizeWaterMesh(spike, triangle, glm::vec3(0)));
    EXPECT_EQ(result.triangles, 1);
    EXPECT_EQ(result.near_vertical_triangles, 1);
    EXPECT_EQ(result.tilted_above_horizon_triangles, 0);
}
TEST(WaterMeshAudit, SeaAndRaisedLakeStayQuietAndOriginIsWorldSpace) {
    const std::array sheet{Vertex(0, 0, 0), Vertex(1, 0, 0), Vertex(1, 0, 1), Vertex(0, 0, 1)};
    const std::array<u32, 6> indices{0, 1, 2, 0, 2, 3};
    for (const float offset : {0.0f, 5.0f}) {
        const auto result = Counts(SummarizeWaterMesh(sheet, indices, glm::vec3(0, offset, 0)));
        EXPECT_EQ(result.triangles, 2);
        EXPECT_EQ(result.above_horizon_triangles, offset > 0 ? 2 : 0);
        EXPECT_EQ(result.tilted_above_horizon_triangles, 0);
        EXPECT_EQ(result.near_vertical_triangles, 0);
    }
    const auto summary = SummarizeWaterMesh(sheet, indices, glm::vec3(0, 5, 0));
    EXPECT_EQ(summary.horizontal_lowest_y.size(), summary.triangles);
    EXPECT_EQ(summary.tilted_lowest_y.size(), 0);
    EXPECT_EQ(Counts(summary, 5.0 - kWaterEyePlaneEpsilon).above_horizon_triangles, 0);
    EXPECT_EQ(Counts(summary, 4.98).above_horizon_triangles, 2);
}
TEST(WaterMeshAudit, DegenerateEmptyAndInvalidMeshes) {
    const std::array points{Vertex(0, 5, 0), Vertex(0, 5, 0), Vertex(0, 12, 0)};
    const std::array<u32, 3> indices{0, 1, 2};
    const auto summary = SummarizeWaterMesh(points, indices, glm::vec3(0));
    EXPECT_TRUE(summary.judged);
    EXPECT_EQ(summary.triangles, 0);
    EXPECT_EQ(Counts(summary).near_vertical_triangles, 0);
    EXPECT_EQ(Counts(summary).unaudited_chunks, 0);
    EXPECT_EQ(CountAboveEye({}, 1.8).triangles, 0);
    auto invalid_points = points;
    invalid_points[0].position.y = std::numeric_limits<float>::quiet_NaN();
    const auto invalid_summary = SummarizeWaterMesh(invalid_points, indices, glm::vec3(0));
    EXPECT_FALSE(invalid_summary.judged);
    EXPECT_EQ(Counts(invalid_summary).unaudited_chunks, 1);
    EXPECT_EQ(SummarizeWaterMesh({}, {}, glm::vec3(0)).triangles, 0);
    EXPECT_FALSE(SummarizeWaterMesh(points, std::array<u32, 3>{0, 1, 3}, glm::vec3(0)).judged);
    EXPECT_FALSE(SummarizeWaterMesh(points, std::array<u32, 2>{0, 1}, glm::vec3(0)).judged);
    EXPECT_FALSE(
        SummarizeWaterMesh(points, indices, glm::vec3(0, std::numeric_limits<float>::infinity(), 0))
            .judged);
    EXPECT_EQ(Counts(summary, std::numeric_limits<double>::quiet_NaN()).unaudited_chunks, 1);
}
// Threshold equality is quiet; use the same pure comparison as mesh classification.
TEST(WaterMeshAudit, MeshNormalsStraddleBothThresholds) {
    const std::array<u32, 3> indices{0, 1, 2};
    for (const double threshold : {kWaterNearVerticalMaxNormalY, kWaterTiltedMaxNormalY}) {
        for (const double delta : {-0.001, 0.001}) {
            const double normal_y = threshold + delta;
            const float rise = static_cast<float>(std::sqrt(1.0 / (normal_y * normal_y) - 1.0));
            const std::array vertices{Vertex(0, 5, 0), Vertex(1, 5, 0), Vertex(0, 5 + rise, 1)};
            const auto result = Counts(SummarizeWaterMesh(vertices, indices, glm::vec3(0)));
            EXPECT_EQ(result.triangles, 1);
            EXPECT_EQ(result.near_vertical_triangles,
                      normal_y < kWaterNearVerticalMaxNormalY ? 1 : 0);
            EXPECT_EQ(result.tilted_above_horizon_triangles,
                      normal_y < kWaterTiltedMaxNormalY ? 1 : 0);
        }
    }
}
TEST(WaterMeshAudit, NormalThresholdsAreStrict) {
    EXPECT_FALSE(WaterNearVertical(kWaterNearVerticalMaxNormalY));
    EXPECT_TRUE(WaterNearVertical(std::nextafter(kWaterNearVerticalMaxNormalY, 0.0)));
    EXPECT_FALSE(WaterTilted(kWaterTiltedMaxNormalY));
    EXPECT_TRUE(WaterTilted(std::nextafter(kWaterTiltedMaxNormalY, 0.0)));
}
} // namespace
} // namespace Luminumbra::Rendering
