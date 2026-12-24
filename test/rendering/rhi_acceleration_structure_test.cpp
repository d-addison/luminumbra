#include "luminumbra_client/rendering/rhi/AccelerationStructure.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/vec4.hpp>

namespace {

using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Rhi;
using Update = AccelerationUpdate;
using Kind = AccelerationGeometry;

HardwareCapabilities RtHardware() {
    return HardwareCapabilities{
        .vendor = GpuVendor::Amd,
        .vram_mib = kRtVramMinMiB,
        .has_acceleration_structures = true,
        .has_inline_ray_query = true,
        .supports_compute = true,
    };
}

LightingTierPlan RtPlan() {
    return ResolveLightingTier(RtHardware(), LightingTier::UltraRt);
}

struct TestMesh {
    BlasHandle handle;
    Kind kind;
    std::vector<glm::vec3> vertices;
    std::vector<AccelerationTriangle> triangles;

    explicit TestMesh(Kind geometry)
        : kind(geometry) {
        AddTriangle(0.0F, 0.0F);
    }

    void AddTriangle(float x, float z, bool opaque = true) {
        const auto start = static_cast<std::uint32_t>(vertices.size());
        vertices.emplace_back(x, 0.0F, z);
        vertices.emplace_back(x + 2.0F, 0.0F, z);
        vertices.emplace_back(x, 2.0F, z);
        triangles.push_back({{start, start + 1, start + 2}, opaque});
    }

    Update Commit(AccelerationStructureManager& manager) {
        return manager.CommitBlas(handle, {kind, vertices, triangles});
    }
};

struct Placement {
    const TestMesh* mesh;
    glm::mat4 transform{1.0F};
};

glm::mat4 Place(float x, float z) {
    return glm::translate(glm::mat4(1.0F), glm::vec3(x, 0.0F, z));
}

ReferenceRay Down(double x) {
    return {.origin = {x, 0.5, 10.0}};
}

Update Submit(AccelerationStructureManager& manager,
              TlasHandle& handle,
              std::span<const Placement> placements) {
    std::vector<TlasInstance> instances;
    instances.reserve(placements.size());
    for (const auto& placement : placements) {
        instances.push_back({placement.mesh->handle, placement.transform});
    }
    return manager.CommitTlas(handle, instances);
}

// Brute force over the caller's current world-space mesh. Intersect the triangle plane
// and check the three oriented edges independently of both BVHs and their ray algorithm.
std::optional<double>
PlaneHit(const ReferenceRay& ray, const glm::dvec3& a, const glm::dvec3& b, const glm::dvec3& c) {
    const auto normal = glm::cross(b - a, c - a);
    const double denominator = glm::dot(normal, ray.direction);
    if (denominator == 0.0) {
        return std::nullopt;
    }
    const double t = glm::dot(normal, a - ray.origin) / denominator;
    const auto point = ray.origin + t * ray.direction;
    if (t < ray.t_min || t > ray.t_max || glm::dot(normal, glm::cross(b - a, point - a)) < 0.0 ||
        glm::dot(normal, glm::cross(c - b, point - b)) < 0.0 ||
        glm::dot(normal, glm::cross(a - c, point - c)) < 0.0) {
        return std::nullopt;
    }
    return t;
}

std::optional<ReferenceRayHit> Oracle(std::span<const Placement> placements,
                                      const ReferenceRay& ray) {
    std::optional<ReferenceRayHit> closest;
    for (std::size_t i = 0; i < placements.size(); ++i) {
        const auto& placement = placements[i];
        const auto& mesh = *placement.mesh;
        const auto world = [&](std::uint32_t vertex) {
            const glm::dvec4 point(glm::dvec3(mesh.vertices.at(vertex)), 1.0);
            return glm::dvec3(glm::dmat4(placement.transform) * point);
        };
        for (std::size_t j = 0; j < mesh.triangles.size(); ++j) {
            const auto& triangle = mesh.triangles.at(j);
            if (!triangle.opaque) {
                continue;
            }
            const auto& ids = triangle.indices;
            const auto t = PlaneHit(ray, world(ids.x), world(ids.y), world(ids.z));
            if (t && (!closest || *t < closest->t)) {
                closest = ReferenceRayHit{mesh.handle, i, j, *t};
            }
        }
    }
    return closest;
}

testing::AssertionResult Matches(const AccelerationStructureManager& manager,
                                 TlasHandle scene,
                                 std::span<const Placement> placements,
                                 const ReferenceRay& ray) {
    const auto expected = Oracle(placements, ray);
    const auto actual = manager.TraceReferenceRay(scene, ray);
    if (!expected || !actual) {
        if (expected.has_value() == actual.has_value()) {
            return testing::AssertionSuccess();
        }
        return testing::AssertionFailure()
               << "Expected hit " << expected.has_value() << ", observed " << actual.has_value();
    }
    if (expected->blas != actual->blas || expected->instance != actual->instance ||
        expected->triangle != actual->triangle || !std::isfinite(actual->t) ||
        std::abs(expected->t - actual->t) > 1e-10) {
        return testing::AssertionFailure()
               << "Expected instance " << expected->instance << " triangle " << expected->triangle
               << " at " << expected->t << ", observed instance " << actual->instance
               << " triangle " << actual->triangle << " at " << actual->t;
    }
    return testing::AssertionSuccess();
}

TEST(RhiAccelerationStructure, TerrainEditDivergesUntilCommittedAndRefreshesEveryPlacement) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh chunk(Kind::StreamedTerrain);
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    const auto main = std::to_array<Placement>({{&chunk}, {&chunk, Place(4, 0)}});
    const auto other = std::to_array<Placement>({{&chunk, Place(-4, 0)}});
    TlasHandle scene;
    TlasHandle secondary;
    ASSERT_EQ(Submit(manager, scene, main), Update::FullRebuild);
    ASSERT_EQ(Submit(manager, secondary, other), Update::FullRebuild);
    ASSERT_TRUE(Oracle(main, Down(0.5)).has_value());
    EXPECT_TRUE(Matches(manager, scene, main, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, main, Down(2.5)));
    EXPECT_EQ(chunk.Commit(manager), Update::SkipUnchanged);

    chunk.kind = Kind::EditedTerrain;
    for (auto& vertex : chunk.vertices) {
        vertex.z += 3.0F;
    }
    // A deliberately missed invalidation still hits the same primitive, at the wrong depth.
    ASSERT_TRUE(manager.TraceReferenceRay(scene, Down(0.5)).has_value());
    EXPECT_FALSE(Matches(manager, scene, main, Down(0.5)));
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, main, Down(0.5)));

    for (auto& vertex : chunk.vertices) {
        vertex.x += 8.0F;
    }
    EXPECT_FALSE(Matches(manager, scene, main, Down(8.5)));
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    for (const double x : {0.5, 4.5, 8.5, 12.5}) {
        EXPECT_TRUE(Matches(manager, scene, main, Down(x)));
    }
    EXPECT_TRUE(Matches(manager, secondary, other, Down(4.5)));
    EXPECT_TRUE(Matches(manager, secondary, other, Down(-3.5)));

    chunk.triangles.clear();
    chunk.vertices.clear();
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, main, Down(8.5)));
    chunk.AddTriangle(0, 1);
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, main, Down(0.5)));
}

TEST(RhiAccelerationStructure, StreamOutEvictsAllInstancesAndRetiredHandlesCannotAliasReusedSlots) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh prop(Kind::StaticProp);
    TestMesh chunk(Kind::StreamedTerrain);
    ASSERT_EQ(prop.Commit(manager), Update::FullRebuild);
    const auto remaining = std::to_array<Placement>({{&prop}});
    TlasHandle scene;
    ASSERT_EQ(Submit(manager, scene, remaining), Update::FullRebuild);
    const auto initial = manager.Memory();
    ASSERT_EQ(chunk.Commit(manager), Update::FullRebuild);
    const auto loaded =
        std::to_array<Placement>({{&chunk, Place(0, 1)}, {&prop}, {&chunk, Place(4, 1)}});
    ASSERT_EQ(Submit(manager, scene, loaded), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, loaded, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, loaded, Down(4.5)));
    TlasHandle secondary;
    ASSERT_EQ(Submit(manager, secondary, loaded), Update::FullRebuild);
    ASSERT_EQ(manager.Unload(chunk.handle), Update::EvictOnUnload);
    EXPECT_FALSE(manager.IsLive(chunk.handle));
    for (const auto handle : {scene, secondary}) {
        EXPECT_TRUE(manager.IsLive(handle));
        EXPECT_TRUE(Matches(manager, handle, remaining, Down(0.5)));
        EXPECT_TRUE(Matches(manager, handle, remaining, Down(4.5)));
    }
    ASSERT_EQ(manager.Unload(secondary), Update::EvictOnUnload);
    EXPECT_EQ(manager.Memory().used_bytes, initial.used_bytes);
    EXPECT_GT(manager.Memory().peak_bytes, initial.peak_bytes);

    TestMesh replacement(Kind::StreamedTerrain);
    ASSERT_EQ(replacement.Commit(manager), Update::FullRebuild);
    TlasHandle fresh;
    ASSERT_EQ(Submit(manager, fresh, remaining), Update::FullRebuild);
    EXPECT_NE(fresh, secondary);
    EXPECT_NE(replacement.handle, chunk.handle);
    EXPECT_FALSE(manager.IsLive(secondary));
    EXPECT_FALSE(manager.TraceReferenceRay(secondary, Down(0.5)));
    EXPECT_EQ(Submit(manager, secondary, remaining), Update::InvalidInput);
    EXPECT_EQ(Submit(manager, scene, loaded), Update::InvalidInput);
    EXPECT_EQ(chunk.Commit(manager), Update::InvalidInput);
    EXPECT_EQ(manager.Unload(chunk.handle), Update::InvalidInput);
    EXPECT_EQ(manager.Unload(secondary), Update::InvalidInput);
    EXPECT_TRUE(Matches(manager, scene, remaining, Down(0.5)));
    EXPECT_TRUE(manager.IsLive(replacement.handle));
    EXPECT_TRUE(manager.IsLive(fresh));

    AccelerationStructureManager another(RtPlan());
    TestMesh foreign(Kind::StaticProp);
    ASSERT_EQ(foreign.Commit(another), Update::FullRebuild);
    EXPECT_FALSE(manager.IsLive(foreign.handle));
    EXPECT_FALSE(another.IsLive(prop.handle));
    EXPECT_EQ(Submit(another, scene, remaining), Update::InvalidInput);
}

TEST(RhiAccelerationStructure, PropTransformRefitsAndClosestHitUsesRayIntervalAndStableTies) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh prop(Kind::StaticProp);
    ASSERT_EQ(prop.Commit(manager), Update::FullRebuild);
    auto props = std::to_array<Placement>(
        {{&prop, Place(0, 2)}, {&prop, Place(0, 2)}, {&prop}, {&prop, Place(4, 3)}});
    TlasHandle scene;
    ASSERT_EQ(Submit(manager, scene, props), Update::FullRebuild);
    EXPECT_EQ(Submit(manager, scene, props), Update::SkipUnchanged);
    EXPECT_TRUE(Matches(manager, scene, props, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, props, Down(4.5)));
    auto ray = Down(0.5);
    ray.t_min = 9.0;
    EXPECT_TRUE(Matches(manager, scene, props, ray));
    ray.t_max = 9.5;
    EXPECT_TRUE(Matches(manager, scene, props, ray));

    props.back().transform = glm::scale(Place(-3, 4), glm::vec3(-2, 1, 2));
    ASSERT_EQ(Submit(manager, scene, props), Update::Refit);
    EXPECT_TRUE(Matches(manager, scene, props, Down(4.5)));
    EXPECT_TRUE(Matches(manager, scene, props, Down(-5.5)));
    const ReferenceRay oblique{{-6.0, 0.5, 10.0}, {0.5, 0.0, -2.0}, 3.0, 3.0};
    ASSERT_TRUE(Oracle(props, oblique).has_value());
    EXPECT_TRUE(Matches(manager, scene, props, oblique));
}

TEST(RhiAccelerationStructure, SkinDeformationRefitsBothLevelsAndTopologyChangesRebuild) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh skin(Kind::SkinnedMesh);
    skin.AddTriangle(3, 1);
    skin.AddTriangle(6, 2);
    ASSERT_EQ(skin.Commit(manager), Update::FullRebuild);
    TlasHandle scene;
    const auto actors = std::to_array<Placement>({{&skin}, {&skin, Place(-12, 0)}});
    ASSERT_EQ(Submit(manager, scene, actors), Update::FullRebuild);
    const auto before = manager.Memory();
    EXPECT_TRUE(Matches(manager, scene, actors, Down(0.5)));
    skin.vertices.at(0) = {8, 0, 3};
    skin.vertices.at(1) = {10, 0, 4};
    skin.vertices.at(2) = {8, 2, 5};
    ASSERT_EQ(skin.Commit(manager), Update::Refit);
    EXPECT_EQ(skin.Commit(manager), Update::SkipUnchanged);
    EXPECT_EQ(manager.Memory().used_bytes, before.used_bytes);
    EXPECT_EQ(manager.Memory().peak_bytes, before.peak_bytes);
    for (const double x : {0.5, 3.5, 6.5, 8.5, -3.5, -11.5}) {
        EXPECT_TRUE(Matches(manager, scene, actors, Down(x)));
    }

    // Same counts, different connectivity. A vertex-count heuristic would incorrectly refit.
    skin.triangles.front().indices = {3, 4, 5};
    ASSERT_EQ(skin.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, actors, Down(8.5)));
    EXPECT_TRUE(Matches(manager, scene, actors, Down(3.5)));
    skin.AddTriangle(11, 6);
    ASSERT_EQ(skin.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, actors, Down(11.5)));
}

TEST(RhiAccelerationStructure, FoliageCutoutCanMissOrRevealTheNextSurface) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh leaves(Kind::AlphaTestedFoliage);
    leaves.AddTriangle(3, 0, false);
    leaves.AddTriangle(6, 0, false);
    TestMesh ground(Kind::StreamedTerrain);
    ASSERT_EQ(leaves.Commit(manager), Update::FullRebuild);
    ASSERT_EQ(ground.Commit(manager), Update::FullRebuild);
    const auto placements =
        std::to_array<Placement>({{&leaves, Place(0, 3)}, {&ground, Place(3, 0)}});
    TlasHandle scene;
    ASSERT_EQ(Submit(manager, scene, placements), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, placements, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, placements, Down(3.5)));
    EXPECT_TRUE(Matches(manager, scene, placements, Down(6.5)));
    EXPECT_FALSE(manager.TraceReferenceRay(scene, Down(6.5)));
    leaves.triangles.front().opaque = false;
    leaves.triangles.at(1).opaque = true;
    ASSERT_EQ(leaves.Commit(manager), Update::FullRebuild);
    EXPECT_TRUE(Matches(manager, scene, placements, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, placements, Down(3.5)));
}

TEST(RhiAccelerationStructure, TwoSidedRaySweepMatchesOverlappingGeometryAndCutouts) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh leaves(Kind::AlphaTestedFoliage);
    for (int i = 1; i < 11; ++i) {
        leaves.AddTriangle(static_cast<float>(i), static_cast<float>(i % 3), i % 4 != 0);
    }
    TestMesh prop(Kind::StaticProp);
    ASSERT_EQ(leaves.Commit(manager), Update::FullRebuild);
    ASSERT_EQ(prop.Commit(manager), Update::FullRebuild);
    const auto placements = std::to_array<Placement>({
        {&leaves, Place(1, 1)},
        {&prop, Place(2, 0)},
        {&leaves, Place(-2, -2)},
        {&prop, Place(9, 4)},
        {&prop, Place(1, 0)},
    });
    TlasHandle scene;
    ASSERT_EQ(Submit(manager, scene, placements), Update::FullRebuild);
    for (const double side : {-1.0, 1.0}) {
        for (int x = -6; x <= 28; ++x) {
            for (int y = -1; y <= 5; ++y) {
                const ReferenceRay ray{{0.5 * x, 0.5 * y, 10.0 * side}, {0.0, 0.0, -side}};
                EXPECT_TRUE(Matches(manager, scene, placements, ray))
                    << "Grid sample " << x << ", " << y << " from side " << side;
            }
        }
    }
}

TEST(RhiAccelerationStructure, RasterTiersReserveZeroAndUltraRtHonorsItsCap) {
    for (const auto tier : {LightingTier::Low, LightingTier::High}) {
        AccelerationStructureManager manager(ResolveLightingTier(RtHardware(), tier));
        EXPECT_EQ(manager.RefusalCode(), LightingRefusalCode::TierDoesNotRequestEffect);
        TestMesh chunk(Kind::StreamedTerrain);
        TlasHandle scene;
        EXPECT_EQ(chunk.Commit(manager), Update::Unsupported);
        EXPECT_EQ(manager.CommitTlas(scene, {}), Update::Unsupported);
        EXPECT_FALSE(chunk.handle);
        EXPECT_FALSE(scene);
        EXPECT_EQ(manager.Memory().budget_bytes, 0U);
        EXPECT_EQ(manager.Memory().used_bytes, 0U);
        EXPECT_EQ(manager.Memory().peak_bytes, 0U);
        EXPECT_EQ(manager.Memory().rejected_allocations, 0U);
    }
    AccelerationStructureManager full(RtPlan());
    EXPECT_EQ(full.RefusalCode(), LightingRefusalCode::None);
    EXPECT_EQ(full.Memory().budget_bytes, 256ULL * 1024 * 1024);
    AccelerationStructureManager unavailable(RtPlan(), 0);
    TestMesh mesh(Kind::StaticProp);
    EXPECT_EQ(mesh.Commit(unavailable), Update::BudgetExceeded);
    EXPECT_EQ(unavailable.Memory().rejected_allocations, 1U);
    EXPECT_EQ(unavailable.Memory().used_bytes, 0U);
    EXPECT_EQ(unavailable.Memory().peak_bytes, 0U);
}

TEST(RhiAccelerationStructure, ExactFitRejectsGrowthAtomicallyAndReclaimsEvictions) {
    constexpr std::uint64_t mesh_bytes = 64 + 3 * 12 + 16 + 64;
    constexpr std::uint64_t scene_bytes = 64 + 128;
    constexpr auto limit = mesh_bytes + scene_bytes;
    AccelerationStructureManager manager(RtPlan(), limit);
    TestMesh prop(Kind::StaticProp);
    ASSERT_EQ(prop.Commit(manager), Update::FullRebuild);
    EXPECT_EQ(manager.Memory().used_bytes, mesh_bytes);
    TlasHandle scene;
    auto placements = std::to_array<Placement>({{&prop}});
    ASSERT_EQ(Submit(manager, scene, placements), Update::FullRebuild);
    EXPECT_EQ(manager.Memory().budget_bytes, limit);
    EXPECT_EQ(manager.Memory().used_bytes, limit);
    EXPECT_EQ(manager.Memory().peak_bytes, limit);

    TestMesh larger = prop;
    larger.AddTriangle(3, 4);
    larger.vertices.front().z = 5.0F;
    EXPECT_EQ(larger.Commit(manager), Update::BudgetExceeded);
    EXPECT_EQ(larger.handle, prop.handle);
    TestMesh extra(Kind::StreamedTerrain);
    EXPECT_EQ(extra.Commit(manager), Update::BudgetExceeded);
    EXPECT_FALSE(extra.handle);
    const auto expanded = std::to_array<Placement>({{&prop, Place(0, 1)}, {&prop, Place(4, 0)}});
    EXPECT_EQ(Submit(manager, scene, expanded), Update::BudgetExceeded);
    TlasHandle second;
    EXPECT_EQ(Submit(manager, second, placements), Update::BudgetExceeded);
    EXPECT_FALSE(second);
    EXPECT_EQ(manager.Memory().rejected_allocations, 4U);
    EXPECT_EQ(manager.Memory().used_bytes, limit);
    EXPECT_EQ(manager.Memory().peak_bytes, limit);
    EXPECT_TRUE(Matches(manager, scene, placements, Down(0.5)));
    EXPECT_TRUE(Matches(manager, scene, placements, Down(3.5)));
    EXPECT_TRUE(Matches(manager, scene, placements, Down(4.5)));

    prop.vertices.front().z = 2.0F;
    EXPECT_EQ(prop.Commit(manager), Update::FullRebuild);
    placements.front().transform = Place(4, 0);
    EXPECT_EQ(Submit(manager, scene, placements), Update::Refit);
    EXPECT_TRUE(Matches(manager, scene, placements, Down(4.5)));
    ASSERT_EQ(manager.Unload(prop.handle), Update::EvictOnUnload);
    EXPECT_EQ(manager.Memory().used_bytes, 64U);
    EXPECT_FALSE(manager.TraceReferenceRay(scene, Down(4.5)));
    ASSERT_EQ(manager.Unload(scene), Update::EvictOnUnload);
    EXPECT_EQ(manager.Memory().used_bytes, 0U);
    EXPECT_EQ(manager.Memory().peak_bytes, limit);
    ASSERT_EQ(extra.Commit(manager), Update::FullRebuild);
    EXPECT_EQ(manager.Memory().used_bytes, mesh_bytes);
    EXPECT_EQ(manager.Memory().rejected_allocations, 4U);
}

TEST(RhiAccelerationStructure, InvalidGeometryOrTransformCannotDamageCommittedData) {
    AccelerationStructureManager manager(RtPlan());
    TestMesh prop(Kind::StaticProp);
    ASSERT_EQ(prop.Commit(manager), Update::FullRebuild);
    TlasHandle scene;
    const auto placements = std::to_array<Placement>({{&prop}});
    ASSERT_EQ(Submit(manager, scene, placements), Update::FullRebuild);
    const auto before = manager.Memory();
    TestMesh invalid = prop;
    invalid.triangles.front().indices.x = 3;
    EXPECT_EQ(invalid.Commit(manager), Update::InvalidInput);
    invalid = prop;
    invalid.vertices.front().y = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(invalid.Commit(manager), Update::InvalidInput);
    auto bad = placements;
    bad.front().transform = glm::mat4(0.0F);
    EXPECT_EQ(Submit(manager, scene, bad), Update::InvalidInput);
    EXPECT_EQ(manager.Memory().used_bytes, before.used_bytes);
    EXPECT_EQ(manager.Memory().rejected_allocations, 0U);
    EXPECT_TRUE(Matches(manager, scene, placements, Down(0.5)));
}

TEST(RhiAccelerationStructure, MissingHardwareAndForcedFallbackRefuseBeforeAllocation) {
    auto caps = RtHardware();
    caps.has_acceleration_structures = false;
    const auto missing = ResolveLightingTier(caps, LightingTier::UltraRt);
    const auto forced = ResolveLightingTier(RtHardware(), LightingTier::UltraRt, true);
    for (const auto& plan : {missing, forced}) {
        AccelerationStructureManager manager(plan);
        EXPECT_EQ(manager.RefusalCode(),
                  plan.force_rt_off ? LightingRefusalCode::ForcedRtOff
                                    : LightingRefusalCode::MissingAccelerationStructures);
        TestMesh chunk(Kind::StreamedTerrain);
        TlasHandle scene;
        EXPECT_EQ(chunk.Commit(manager), Update::Unsupported);
        EXPECT_EQ(manager.CommitTlas(scene, {}), Update::Unsupported);
        EXPECT_EQ(manager.Unload(chunk.handle), Update::Unsupported);
        EXPECT_EQ(manager.Unload(scene), Update::Unsupported);
        EXPECT_FALSE(manager.TraceReferenceRay(scene, Down(0.5)));
        EXPECT_FALSE(scene);
        EXPECT_FALSE(chunk.handle);
        EXPECT_EQ(manager.Memory().used_bytes, 0U);
        EXPECT_EQ(manager.Memory().peak_bytes, 0U);
        EXPECT_EQ(manager.Memory().budget_bytes, 0U);
        EXPECT_EQ(manager.Memory().rejected_allocations, 0U);
    }
}

} // namespace
