#include "luminumbra_client/rendering/FarWorldWaterMesh.h"

#include <algorithm>
#include <array>
#include <glm/geometric.hpp>
#include <gtest/gtest.h>
#include <limits>
#include <meshoptimizer.h>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World;
using namespace Luminumbra::Rendering;
FarVolumeRenderMesh Terrain(std::int64_t tx = 0) {
    FarVolumeRenderMesh mesh;
    mesh.request = {{1, tx, -1}, {-32, 32}, 42};
    mesh.origin_meters = {tx * 512, -32, -512};
    mesh.sampled_max_meters = {tx * 512 + 512, 32, 0};
    return mesh;
}
FarWorldWaterLimits Limits() {
    return {16641, 16384, 100000, 200000, 4 * 1024 * 1024};
}
class Lake final : public FarWorldWaterObservation {
public:
    std::uint64_t content_identity() const noexcept override {
        return 42;
    }
    FarWorldWaterCapability WaterCapability() const noexcept override {
        return FarWorldWaterCapability::Wet;
    }
    std::optional<FarWorldWaterBound> WaterBound(const FarTileKey&) const override {
        return FarWorldWaterBound{false, -10, 10};
    }
    std::optional<FarWorldWaterSample> WaterSample(std::int64_t x, std::int64_t z) const override {
        return FarWorldWaterSample{x == 0, float(double(x) / 1024 + double(z) / 2048)};
    }
};
// One wet column along x == 0 at a level that steps from 5 to 8 half way along z.
// Every dry sample is bed ground at its simulation cell centre, uphill of the water
// except a single low one.
class Shore final : public FarWorldWaterObservation {
public:
    static constexpr std::int64_t kLowDryZ = 20 * 4;
    std::uint64_t content_identity() const noexcept override {
        return 42;
    }
    FarWorldWaterCapability WaterCapability() const noexcept override {
        return FarWorldWaterCapability::Wet;
    }
    std::optional<FarWorldWaterBound> WaterBound(const FarTileKey&) const override {
        return FarWorldWaterBound{false, 2, 20};
    }
    std::optional<FarWorldWaterSample> WaterSample(std::int64_t x, std::int64_t z) const override {
        if (x == 0)
            return FarWorldWaterSample{true, z < -512 + 65 * 4 ? 5.0f : 8.0f};
        return FarWorldWaterSample{false, z == -512 + kLowDryZ ? 2.0f : 20.0f};
    }
};
} // namespace

TEST(FarWorldWaterMesh, KnownDryCompletesEmptyAndWetCompletesPresentationMixed) {
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh result;
    FarWorldWaterError error;
    FarWorldConstantWaterObservation dry(42, false, 0), sea(42, true, SEA_LEVEL);
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        Terrain(), dry, {true, 0, 0}, Limits(), {&pool, &retained, nullptr}, result, &error));
    EXPECT_TRUE(result.water_complete);
    EXPECT_TRUE(result.water_known_dry);
    EXPECT_TRUE(result.indices.empty());
    ASSERT_TRUE(BuildFarWorldWaterMesh(Terrain(),
                                       sea,
                                       {false, SEA_LEVEL, SEA_LEVEL},
                                       Limits(),
                                       {&pool, &retained, nullptr},
                                       result,
                                       &error));
    EXPECT_FALSE(result.water_known_dry);
    EXPECT_EQ(result.water_indices, 16384u * 6);
    EXPECT_EQ(result.terrain_indices, 0u);
    EXPECT_EQ(result.terrain_content, FarVolumeContent::Air);
    EXPECT_EQ(result.content, FarVolumeContent::Mixed);
    EXPECT_EQ(result.vertices.size(), 129u * 129);
    EXPECT_EQ(DecodeFarTilePosition(result.vertices.front(), 512).y + float(result.origin_meters.y),
              SEA_LEVEL);
    EXPECT_EQ(result.vertices.front().material, 200u);
    EXPECT_EQ(pool.used(), retained.bytes());
}

TEST(FarWorldWaterMesh, AnyWetCornerSharedNegativeBorderVariableLevelsAndUpwardWinding) {
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease left_charge(pool), right_charge(pool);
    FarVolumeRenderMesh left, right;
    Lake lake;
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        Terrain(-1), lake, {false, -10, 10}, Limits(), {&pool, &left_charge, nullptr}, left));
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        Terrain(0), lake, {false, -10, 10}, Limits(), {&pool, &right_charge, nullptr}, right));
    ASSERT_EQ(left.water_indices, 128u * 6);
    ASSERT_EQ(right.water_indices, left.water_indices);
    ASSERT_EQ(left.vertices.size(), 2u * 129);
    ASSERT_EQ(right.vertices.size(), left.vertices.size());
    for (std::size_t z = 0; z <= 128; ++z) {
        const auto a = DecodeFarTilePosition(left.vertices[z * 2 + 1], 512);
        const auto b = DecodeFarTilePosition(right.vertices[z * 2], 512);
        EXPECT_EQ(a.x + float(left.origin_meters.x), b.x);
        EXPECT_EQ(a.y, b.y);
        EXPECT_EQ(a.z, b.z);
        EXPECT_EQ(a.z, float(z * 4));
    }
    for (std::size_t i = 0; i < left.indices.size(); i += 3) {
        const auto a = DecodeFarTilePosition(left.vertices[left.indices[i]], 512);
        const auto b = DecodeFarTilePosition(left.vertices[left.indices[i + 1]], 512);
        const auto c = DecodeFarTilePosition(left.vertices[left.indices[i + 2]], 512);
        EXPECT_GT(glm::cross(b - a, c - a).y, 0);
    }
    EXPECT_NE(DecodeFarTilePosition(left.vertices.front(), 512).y,
              DecodeFarTilePosition(left.vertices.back(), 512).y);
}

TEST(FarWorldWaterMesh, WorkByteSpanAndAllocationRefusalsPreserveOldOutput) {
    for (int refusal = 0; refusal < 7; ++refusal) {
        SCOPED_TRACE(refusal);
        FarVolumeMemoryPool pool(8 * 1024 * 1024);
        FarVolumeMemoryLease retained(pool);
        FarVolumeRenderMesh result;
        FarWorldConstantWaterObservation water(42, true, 0);
        ASSERT_TRUE(BuildFarWorldWaterMesh(
            Terrain(), water, {false, 0, 0}, Limits(), {&pool, &retained, nullptr}, result));
        const auto old_bytes = retained.bytes();
        auto limits = Limits();
        auto bound = FarWorldWaterBound{false, 0, 0};
        FarWorldWaterError expected = FarWorldWaterError::WorkLimit, error;
        if (refusal == 0)
            --limits.samples;
        if (refusal == 1)
            --limits.cells;
        if (refusal == 2)
            limits.vertices = 3;
        if (refusal == 3) {
            limits.bytes = 1;
            expected = FarWorldWaterError::ByteLimit;
        }
        if (refusal == 4) {
            bound.max_y = 33;
            expected = FarWorldWaterError::SpanRefused;
        }
        if (refusal >= 5) {
            // Refuse the sample grid, or the cache workspace after the grid
            // and both output buffers have been admitted.
            pool.RefuseAttemptsFrom(pool.attempts() + (refusal == 5 ? 0u : 3u));
            expected = FarWorldWaterError::AllocationFailure;
        }
        EXPECT_FALSE(BuildFarWorldWaterMesh(
            Terrain(), water, bound, limits, {&pool, &retained, nullptr}, result, &error));
        EXPECT_EQ(error, expected);
        EXPECT_EQ(result.water_indices, 16384u * 6);
        EXPECT_EQ(retained.bytes(), old_bytes);
        EXPECT_EQ(pool.used(), old_bytes);
    }
}

TEST(FarWorldWaterMesh, UnavailableAndNonfiniteAreNeverDry) {
    class Refused final : public FarWorldWaterObservation {
    public:
        std::uint64_t content_identity() const noexcept override {
            return 42;
        }
    } unavailable;
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh result;
    FarWorldWaterError error;
    EXPECT_FALSE(BuildFarWorldWaterMesh(Terrain(),
                                        unavailable,
                                        {true, 0, 0},
                                        Limits(),
                                        {&pool, &retained, nullptr},
                                        result,
                                        &error));
    EXPECT_EQ(error, FarWorldWaterError::Unavailable);
    EXPECT_FALSE(result.water_complete);
    FarWorldConstantWaterObservation invalid(42, true, std::numeric_limits<float>::infinity());
    EXPECT_FALSE(BuildFarWorldWaterMesh(
        Terrain(), invalid, {false, 0, 0}, Limits(), {&pool, &retained, nullptr}, result, &error));
    EXPECT_EQ(error, FarWorldWaterError::InvalidObservation);
    EXPECT_EQ(pool.used(), 0u);
}

TEST(FarWorldWaterMesh, CombinedGeometryChecksTotalsOffsetsAndOldNewPeakCharges) {
    FarVolumeMemoryPool pool(16 * 1024 * 1024);
    FarVolumeMemoryLease terrain_charge(pool), combined_charge(pool);
    FarVolumeMesh source;
    source.request = {{1, 0, -1}, {-32, 32}, 42};
    source.origin_meters = {0, -32, -512};
    source.sampled_max_meters = {512, 32, 0};
    source.content = FarVolumeContent::Mixed;
    source.vertices = {
        {{0, 0, 0}, {0, 1, 0}, 1}, {{0, 0, 4}, {0, 1, 0}, 1}, {{4, 0, 0}, {0, 1, 0}, 1}};
    source.indices = {0, 1, 2};
    FarVolumeRenderMesh terrain, combined;
    ASSERT_TRUE(AdaptFarVolumeRenderMesh(source, 4096, {&pool, &terrain_charge, nullptr}, terrain));
    FarWorldConstantWaterObservation water(42, true, 0);
    auto limits = Limits();
    limits.vertices = kFarWorldWaterSamples + terrain.vertices.size() - 1;
    FarWorldWaterError error;
    EXPECT_FALSE(BuildFarWorldWaterMesh(terrain,
                                        water,
                                        {false, 0, 0},
                                        limits,
                                        {&pool, &combined_charge, nullptr},
                                        combined,
                                        &error));
    EXPECT_EQ(error, FarWorldWaterError::WorkLimit);
    limits = Limits();
    limits.indices = 98304;
    EXPECT_FALSE(BuildFarWorldWaterMesh(terrain,
                                        water,
                                        {false, 0, 0},
                                        limits,
                                        {&pool, &combined_charge, nullptr},
                                        combined,
                                        &error));
    EXPECT_EQ(error, FarWorldWaterError::WorkLimit);
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        terrain, water, {false, 0, 0}, Limits(), {&pool, &combined_charge, nullptr}, combined));
    EXPECT_EQ(combined.terrain_indices, 3u);
    EXPECT_EQ(combined.water_indices, 98304u);
    ASSERT_EQ(combined.indices.size(), 98307u);
    ASSERT_EQ(combined.vertices.size(), terrain.vertices.size() + kFarWorldWaterSamples);
    EXPECT_TRUE(
        std::equal(terrain.indices.begin(), terrain.indices.end(), combined.indices.begin()));
    EXPECT_TRUE(
        std::equal(terrain.vertices.begin(), terrain.vertices.end(), combined.vertices.begin()));
    const auto [first, last] =
        std::minmax_element(combined.indices.begin() + 3, combined.indices.end());
    EXPECT_EQ(*first, terrain.vertices.size());
    EXPECT_EQ(*last, combined.vertices.size() - 1);
    EXPECT_EQ(combined.vertices[0].material, 1u);
    EXPECT_EQ(combined.vertices[3].material, 200u);
    EXPECT_EQ(pool.used(), terrain_charge.bytes() + combined_charge.bytes());
    EXPECT_GE(pool.peak(), pool.used() + kFarWorldWaterSamples * sizeof(FarWorldWaterSample));
}

TEST(FarWorldWaterMesh, CompactByteLimitAndUpwardNormalAreExact) {
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh mesh;
    FarWorldConstantWaterObservation water(42, true, 0);
    auto limits = Limits();
    constexpr std::uint64_t bytes = 16641u * 12u + 98304u * 4u;
    limits.bytes = bytes - 1;
    FarWorldWaterError error;
    EXPECT_FALSE(BuildFarWorldWaterMesh(
        Terrain(), water, {false, 0, 0}, limits, {&pool, &retained, nullptr}, mesh, &error));
    EXPECT_EQ(error, FarWorldWaterError::ByteLimit);
    EXPECT_EQ(pool.used(), 0u);
    limits.bytes = bytes;
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        Terrain(), water, {false, 0, 0}, limits, {&pool, &retained, nullptr}, mesh));
    EXPECT_EQ(FarVolumeRenderRetainedBytes(mesh), bytes);
    EXPECT_EQ(retained.bytes(), bytes);
    for (const auto& vertex : mesh.vertices) {
        EXPECT_EQ(DecodeFarTileNormal(vertex), Vec3(0, 1, 0));
        EXPECT_EQ(vertex.normal[0], 0);
        EXPECT_EQ(vertex.normal[1], 0);
        EXPECT_EQ(vertex.material, 200u);
    }
    const auto previous = mesh.vertices;
    const auto held = retained.bytes();
    auto invalid = Terrain();
    invalid.origin_meters.y = -8192;
    EXPECT_FALSE(BuildFarWorldWaterMesh(
        invalid, water, {false, 0, 0}, limits, {&pool, &retained, nullptr}, mesh, &error));
    EXPECT_EQ(error, FarWorldWaterError::SpanRefused);
    EXPECT_EQ(mesh.vertices, previous);
    EXPECT_EQ(retained.bytes(), held);
    EXPECT_EQ(pool.used(), held);
}

TEST(FarWorldWaterMesh, CacheOrderImprovesOnSharedRowMajorGridWithoutChangingTriangles) {
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh mesh;
    FarWorldConstantWaterObservation water(42, true, 0);
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        Terrain(), water, {false, 0, 0}, Limits(), {&pool, &retained, nullptr}, mesh));

    std::vector<std::uint32_t> rows;
    for (std::uint32_t z = 0; z < 128; ++z) {
        for (std::uint32_t x = 0; x < 128; ++x) {
            const auto base = z * 129 + x;
            for (const auto offset : {0u, 129u, 1u, 1u, 129u, 130u})
                rows.push_back(base + offset);
        }
    }
    ASSERT_EQ(mesh.indices.size(), rows.size());
    ASSERT_LT(*std::max_element(mesh.indices.begin(), mesh.indices.end()), mesh.vertices.size());
    const auto before = meshopt_analyzeVertexCache(rows.data(), rows.size(), 129 * 129, 16, 0, 0);
    const auto after = meshopt_analyzeVertexCache(
        mesh.indices.data(), mesh.indices.size(), mesh.vertices.size(), 16, 0, 0);
    EXPECT_LT(after.acmr, before.acmr);
    RecordProperty("row_major_acmr", before.acmr);
    RecordProperty("optimised_acmr", after.acmr);
    const auto triangles = [](const auto& indices) {
        std::vector<std::array<std::uint32_t, 3>> result;
        for (std::size_t i = 0; i < indices.size(); i += 3)
            result.push_back({indices[i], indices[i + 1], indices[i + 2]});
        std::sort(result.begin(), result.end());
        return result;
    };
    EXPECT_EQ(triangles(mesh.indices), triangles(rows));
}

TEST(FarWorldWaterMesh, DryBoundsNeedNoEncodableSurface) {
    FarVolumeMemoryPool pool(1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh mesh;
    FarWorldConstantWaterObservation dry(42, false, 0);
    auto terrain = Terrain();
    terrain.origin_meters.y = 8192;
    terrain.request.span = {8192, 8256};
    terrain.sampled_max_meters.y = 8256;
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        terrain, dry, {true, 0, 0}, Limits(), {&pool, &retained, nullptr}, mesh));
    EXPECT_TRUE(mesh.water_known_dry);
    EXPECT_TRUE(mesh.vertices.empty());
    EXPECT_TRUE(mesh.indices.empty());
}

TEST(FarWorldWaterMesh, DryShoreCornersHoldTheLowestAdjacentWetLevelNotTheBed) {
    FarVolumeMemoryPool pool(8 * 1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    FarVolumeRenderMesh mesh;
    const auto terrain = Terrain();
    ASSERT_TRUE(BuildFarWorldWaterMesh(
        terrain, Shore(), {false, 2, 20}, Limits(), {&pool, &retained, nullptr}, mesh));
    ASSERT_EQ(mesh.vertices.size(), 2u * 129);
    const auto height = [&](std::size_t index) {
        return DecodeFarTilePosition(mesh.vertices[index], 512).y + float(terrain.origin_meters.y);
    };
    for (std::size_t z = 0; z <= 128; ++z) {
        SCOPED_TRACE(z);
        // Wet corners keep their own level.
        EXPECT_EQ(height(z * 2), z < 65 ? 5.0f : 8.0f);
        // The dry corner sits at the lowest level among the wet corners of the
        // cells that share it, so it can never lift a sheet above a flat surface.
        if (z == 20) {
            EXPECT_EQ(height(z * 2 + 1), 2.0f) << "a dry corner below the water is not raised";
        } else {
            EXPECT_EQ(height(z * 2 + 1), z < 66 ? 5.0f : 8.0f);
        }
    }
}
