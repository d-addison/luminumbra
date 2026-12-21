#include "rendering/ClusteredLights.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

using Luminumbra::Rendering::BuildClusteredLightGrid;
using Luminumbra::Rendering::ClusterAabb;
using Luminumbra::Rendering::ClusterCoord;
using Luminumbra::Rendering::ClusterGridConfig;
using Luminumbra::Rendering::ClusterLightBudgetResult;
using Luminumbra::Rendering::ClusterSliceDepth;
using Luminumbra::Rendering::ComputeClusterAabb;
using Luminumbra::Rendering::ComputeLightBoundingSphere;
using Luminumbra::Rendering::EvaluateBruteForceLocalLighting;
using Luminumbra::Rendering::EvaluateClusteredLocalLighting;
using Luminumbra::Rendering::kLegacyUniformLightLimit;
using Luminumbra::Rendering::LocalLight;
using Luminumbra::Rendering::LocalLightBoundingSphere;
using Luminumbra::Rendering::LocalLightKind;
using Luminumbra::Rendering::LocalLightSurface;
using Luminumbra::Rendering::LocateCluster;
using Luminumbra::Rendering::SphereIntersectsClusterAabb;

glm::mat4 MakeReversedZProjection(float fov_y_deg, float aspect, float near_p, float far_p) {
    return glm::perspectiveRH_ZO(glm::radians(fov_y_deg), aspect, far_p, near_p);
}

glm::mat4 MakeStandardGlProjection(float fov_y_deg, float aspect, float near_p, float far_p) {
    return glm::perspectiveRH_NO(glm::radians(fov_y_deg), aspect, near_p, far_p);
}

bool ClusterContainsLightId(const ClusterLightBudgetResult& result,
                            std::uint32_t flat_cluster_index,
                            std::uint32_t light_id) {
    const std::size_t idx = static_cast<std::size_t>(flat_cluster_index);
    const std::size_t offset = static_cast<std::size_t>(result.cluster_offsets[idx]);
    const std::size_t count = static_cast<std::size_t>(result.cluster_counts[idx]);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t accepted_idx = static_cast<std::size_t>(result.light_indices[offset + i]);
        if (result.accepted_lights[accepted_idx].id == light_id) {
            return true;
        }
    }
    return false;
}

bool SamplePointInsideSpotCone(const LocalLight& view_spot, const glm::vec3& point) {
    const glm::vec3 offset = point - view_spot.position;
    const float dist_sq = glm::dot(offset, offset);
    if (dist_sq > view_spot.radius * view_spot.radius) {
        return false;
    }
    if (dist_sq <= 1e-12f) {
        return true;
    }
    const glm::vec3 dir = glm::normalize(view_spot.direction);
    const float cos_angle = glm::dot(offset / std::sqrt(dist_sq), dir);
    return cos_angle >= view_spot.outer_cos;
}

bool AnyAabbSampleInsideSpotCone(const LocalLight& view_spot, const ClusterAabb& aabb) {
    constexpr std::array<float, 3> kFractions{0.0f, 0.5f, 1.0f};
    for (const float fx : kFractions) {
        for (const float fy : kFractions) {
            for (const float fz : kFractions) {
                const glm::vec3 sample =
                    aabb.min_corner + glm::vec3(fx, fy, fz) * (aabb.max_corner - aabb.min_corner);
                if (SamplePointInsideSpotCone(view_spot, sample)) {
                    return true;
                }
            }
        }
    }
    return false;
}

void VerifyExhaustiveAssignmentForProjection(const glm::mat4& proj) {
    ClusterGridConfig config{};
    config.tiles_x = 8;
    config.tiles_y = 6;
    config.depth_slices = 12;
    config.near_plane = 0.5f;
    config.far_plane = 80.0f;
    config.max_scene_lights = 128;
    config.max_lights_per_cluster = 32;
    config.max_total_index_entries = 8u * 6u * 12u * 32u;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));

    const LocalLight point_light{
        .id = 10,
        .kind = LocalLightKind::Point,
        .position = glm::vec3(-2.5f, 1.0f, -10.0f),
        .direction = glm::vec3(0.0f, -1.0f, 0.0f),
        .radius = 3.5f,
        .inner_cos = 1.0f,
        .outer_cos = 0.0f,
        .color = glm::vec3(1.0f, 0.7f, 0.3f),
        .intensity = 2.0f,
    };
    const LocalLight spot_light{
        .id = 20,
        .kind = LocalLightKind::Spot,
        .position = glm::vec3(0.0f, 0.0f, -12.0f),
        .direction = glm::vec3(1.0f, 0.0f, 0.0f),
        .radius = 5.0f,
        .inner_cos = 0.90f,
        .outer_cos = 0.70f,
        .color = glm::vec3(0.4f, 0.9f, 1.0f),
        .intensity = 4.0f,
    };
    const LocalLight wide_spot_light{
        .id = 25,
        .kind = LocalLightKind::Spot,
        .position = glm::vec3(1.5f, -1.2f, -18.0f),
        .direction = glm::vec3(0.0f, -1.0f, 0.0f),
        .radius = 4.0f,
        .inner_cos = 0.5f,
        .outer_cos = -1.0f,
        .color = glm::vec3(0.8f, 0.4f, 1.0f),
        .intensity = 2.5f,
    };
    const LocalLight emissive_light{
        .id = 30,
        .kind = LocalLightKind::EmissiveProxy,
        .position = glm::vec3(2.0f, -0.5f, -8.0f),
        .direction = glm::vec3(0.0f, -1.0f, 0.0f),
        .radius = 2.8f,
        .inner_cos = 1.0f,
        .outer_cos = 0.0f,
        .color = glm::vec3(0.3f, 1.0f, 0.5f),
        .intensity = 1.5f,
    };
    const LocalLight behind_camera_light{
        .id = 40,
        .kind = LocalLightKind::Point,
        .position = glm::vec3(0.0f, 0.0f, 12.0f),
        .direction = glm::vec3(0.0f, -1.0f, 0.0f),
        .radius = 2.0f,
        .inner_cos = 1.0f,
        .outer_cos = 0.0f,
        .color = glm::vec3(1.0f, 1.0f, 1.0f),
        .intensity = 1.0f,
    };

    const std::vector<LocalLight> lights{
        point_light, spot_light, wide_spot_light, emissive_light, behind_camera_light};
    const ClusterLightBudgetResult result = BuildClusteredLightGrid(config, view, proj, lights);

    ASSERT_EQ(result.accepted_lights.size(), lights.size());
    EXPECT_EQ(result.rejected_count, 0u);
    EXPECT_TRUE(result.refusal_reasons.empty());
    ASSERT_EQ(result.cluster_offsets.size(),
              static_cast<std::size_t>(config.tiles_x) * config.tiles_y * config.depth_slices);
    ASSERT_EQ(result.cluster_counts.size(), result.cluster_offsets.size());

    std::uint32_t point_clusters = 0;
    std::uint32_t spot_clusters = 0;
    std::uint32_t spot_culled_behind_apex = 0;
    std::uint32_t emissive_clusters = 0;
    std::uint32_t behind_camera_clusters = 0;

    const LocalLightBoundingSphere spot_bound = ComputeLightBoundingSphere(spot_light);

    for (std::uint32_t slice_z = 0; slice_z < config.depth_slices; ++slice_z) {
        for (std::uint32_t tile_y = 0; tile_y < config.tiles_y; ++tile_y) {
            for (std::uint32_t tile_x = 0; tile_x < config.tiles_x; ++tile_x) {
                const std::uint32_t flat_idx =
                    (slice_z * config.tiles_y + tile_y) * config.tiles_x + tile_x;
                const ClusterAabb aabb = ComputeClusterAabb(config, proj, tile_x, tile_y, slice_z);

                const bool point_expected =
                    SphereIntersectsClusterAabb(point_light.position, point_light.radius, aabb);
                const bool point_actual = ClusterContainsLightId(result, flat_idx, point_light.id);
                EXPECT_EQ(point_actual, point_expected);
                if (point_actual) {
                    ++point_clusters;
                }

                const bool emissive_expected = SphereIntersectsClusterAabb(
                    emissive_light.position, emissive_light.radius, aabb);
                const bool emissive_actual =
                    ClusterContainsLightId(result, flat_idx, emissive_light.id);
                EXPECT_EQ(emissive_actual, emissive_expected);
                if (emissive_actual) {
                    ++emissive_clusters;
                }

                const bool wide_spot_expected = SphereIntersectsClusterAabb(
                    wide_spot_light.position, wide_spot_light.radius, aabb);
                const bool wide_spot_actual =
                    ClusterContainsLightId(result, flat_idx, wide_spot_light.id);
                EXPECT_EQ(wide_spot_actual, wide_spot_expected);

                const bool spot_actual = ClusterContainsLightId(result, flat_idx, spot_light.id);
                const bool spot_apex_sphere =
                    SphereIntersectsClusterAabb(spot_light.position, spot_light.radius, aabb);
                if (AnyAabbSampleInsideSpotCone(spot_light, aabb)) {
                    EXPECT_TRUE(spot_actual);
                }
                if (spot_actual) {
                    EXPECT_TRUE(spot_apex_sphere);
                    EXPECT_TRUE(SphereIntersectsClusterAabb(
                        spot_bound.center, spot_bound.radius + 1e-4f, aabb));
                    ++spot_clusters;
                } else if (spot_apex_sphere && aabb.max_corner.x < 0.0f) {
                    ++spot_culled_behind_apex;
                }

                if (ClusterContainsLightId(result, flat_idx, behind_camera_light.id)) {
                    ++behind_camera_clusters;
                }
            }
        }
    }

    EXPECT_GT(point_clusters, 0u);
    EXPECT_GT(spot_clusters, 0u);
    EXPECT_GT(spot_culled_behind_apex, 0u);
    EXPECT_GT(emissive_clusters, 0u);
    EXPECT_EQ(behind_camera_clusters, 0u);
}

std::vector<LocalLight> MakeFortyEightLightScene() {
    std::vector<LocalLight> lights;
    lights.reserve(48);

    // First 32 lights occupy the near band z in [-8, -20] with radius 4.5 m.
    for (std::uint32_t i = 0; i < 32u; ++i) {
        const std::uint32_t row = i / 8u;
        const std::uint32_t col = i % 8u;
        const float x = -5.25f + static_cast<float>(col) * 1.5f;
        const float y = 2.0f + static_cast<float>(i % 3u) * 0.6f;
        const float z = -8.0f - static_cast<float>(row) * 4.0f;

        LocalLight light{};
        light.id = 100u + i;
        light.position = glm::vec3(x, y, z);
        light.radius = 4.5f;
        light.color = glm::vec3(0.45f + 0.015f * static_cast<float>(col),
                                0.35f + 0.08f * static_cast<float>(row),
                                0.65f);
        light.intensity = 3.0f;

        if (i % 3u == 0u) {
            light.kind = LocalLightKind::Point;
        } else if (i % 3u == 1u) {
            light.kind = LocalLightKind::Spot;
            light.direction = glm::normalize(glm::vec3(0.0f, -1.0f, 0.0f));
            light.inner_cos = 0.85f;
            light.outer_cos = 0.50f;
        } else {
            light.kind = LocalLightKind::EmissiveProxy;
        }
        lights.push_back(light);
    }

    // Lights 32..47 occupy the mid-far band z in [-28, -40] with radius 7.0 m.
    for (std::uint32_t i = 32u; i < 48u; ++i) {
        const std::uint32_t local = i - 32u;
        const std::uint32_t row = local / 8u;
        const std::uint32_t col = local % 8u;
        const float x = -7.0f + static_cast<float>(col) * 2.0f;
        const float y = 2.4f + static_cast<float>(local % 2u) * 0.4f;
        const float z = -28.0f - static_cast<float>(row) * 8.0f;

        LocalLight light{};
        light.id = 100u + i;
        light.position = glm::vec3(x, y, z);
        light.radius = 7.0f;
        light.color = glm::vec3(0.95f, 0.55f + 0.05f * static_cast<float>(col), 0.35f);
        light.intensity = 6.0f;

        if (local % 3u == 0u) {
            light.kind = LocalLightKind::Point;
        } else if (local % 3u == 1u) {
            light.kind = LocalLightKind::Spot;
            light.direction = glm::normalize(glm::vec3(0.0f, -1.0f, 0.0f));
            light.inner_cos = 0.85f;
            light.outer_cos = 0.50f;
        } else {
            light.kind = LocalLightKind::EmissiveProxy;
        }
        lights.push_back(light);
    }

    return lights;
}

std::vector<LocalLight> SelectNearestLegacyLights(const std::vector<LocalLight>& lights,
                                                  const glm::vec3& camera_pos) {
    std::vector<LocalLight> sorted = lights;
    std::sort(
        sorted.begin(), sorted.end(), [&camera_pos](const LocalLight& lhs, const LocalLight& rhs) {
            const glm::vec3 dl = lhs.position - camera_pos;
            const glm::vec3 dr = rhs.position - camera_pos;
            return glm::dot(dl, dl) < glm::dot(dr, dr);
        });
    if (sorted.size() > static_cast<std::size_t>(kLegacyUniformLightLimit)) {
        sorted.resize(static_cast<std::size_t>(kLegacyUniformLightLimit));
    }
    return sorted;
}

TEST(ClusteredLights, ExhaustiveClusterAssignmentCoversAllIntersectingClustersForAllLightKinds) {
    const float aspect = 16.0f / 9.0f;
    VerifyExhaustiveAssignmentForProjection(MakeReversedZProjection(60.0f, aspect, 0.5f, 80.0f));
    VerifyExhaustiveAssignmentForProjection(MakeStandardGlProjection(60.0f, aspect, 0.5f, 80.0f));
}

TEST(ClusteredLights, PermutationInvarianceGuaranteesExactDeterminism) {
    ClusterGridConfig config{};
    config.tiles_x = 8;
    config.tiles_y = 6;
    config.depth_slices = 12;
    config.near_plane = 0.25f;
    config.far_plane = 100.0f;
    config.max_scene_lights = 128;
    config.max_lights_per_cluster = 64;
    config.max_total_index_entries = 8u * 6u * 12u * 64u;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(1.0f, 2.0f, 4.0f), glm::vec3(0.0f, 1.0f, -15.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(55.0f, 16.0f / 9.0f, 0.25f, 100.0f);

    std::vector<LocalLight> base_lights;
    base_lights.reserve(68);
    for (std::uint32_t i = 0; i < 64u; ++i) {
        LocalLight light{};
        light.id = 1000u + i * 13u;
        light.kind = static_cast<LocalLightKind>(i % 3u);
        light.position = glm::vec3(-8.0f + static_cast<float>(i % 8u) * 2.2f,
                                   -1.0f + static_cast<float>((i / 8u) % 4u) * 1.4f,
                                   -4.0f - static_cast<float>(i / 4u) * 2.5f);
        light.direction = glm::normalize(glm::vec3(0.2f, -1.0f, -0.15f));
        light.radius = 4.0f + static_cast<float>(i % 5u) * 0.75f;
        light.inner_cos = 0.88f;
        light.outer_cos = 0.55f;
        light.color = glm::vec3(0.6f, 0.7f, 0.8f);
        light.intensity = 2.0f + static_cast<float>(i % 4u) * 0.5f;
        base_lights.push_back(light);
    }

    // Mix invalid lights so rejection counts and refusal reasons must also be order-invariant.
    LocalLight bad_radius{};
    bad_radius.id = 5000;
    bad_radius.radius = 0.0f;
    base_lights.push_back(bad_radius);

    LocalLight bad_spot{};
    bad_spot.id = 5001;
    bad_spot.kind = LocalLightKind::Spot;
    bad_spot.direction = glm::vec3(0.0f, 0.0f, 0.0f);
    base_lights.push_back(bad_spot);

    const ClusterLightBudgetResult baseline =
        BuildClusteredLightGrid(config, view, proj, base_lights);

    ASSERT_EQ(baseline.accepted_lights.size(), 64u);
    EXPECT_EQ(baseline.rejected_count, 2u);
    EXPECT_EQ(baseline.refusal_reasons.size(), 2u);

    for (std::size_t i = 1; i < baseline.accepted_lights.size(); ++i) {
        EXPECT_LT(baseline.accepted_lights[i - 1].id, baseline.accepted_lights[i].id);
    }
    for (std::size_t c = 0; c < baseline.cluster_counts.size(); ++c) {
        const std::size_t offset = static_cast<std::size_t>(baseline.cluster_offsets[c]);
        const std::size_t count = static_cast<std::size_t>(baseline.cluster_counts[c]);
        for (std::size_t i = 1; i < count; ++i) {
            EXPECT_LT(baseline.light_indices[offset + i - 1], baseline.light_indices[offset + i]);
        }
    }

    std::vector<LocalLight> reversed = base_lights;
    std::reverse(reversed.begin(), reversed.end());
    EXPECT_EQ(BuildClusteredLightGrid(config, view, proj, reversed), baseline);

    constexpr std::array<std::uint32_t, 5> kSeeds{11u, 42u, 1337u, 9001u, 77777u};
    for (const std::uint32_t seed : kSeeds) {
        std::vector<LocalLight> shuffled = base_lights;
        std::mt19937 rng(seed);
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        const ClusterLightBudgetResult candidate =
            BuildClusteredLightGrid(config, view, proj, shuffled);
        EXPECT_EQ(candidate, baseline);
    }
}

TEST(ClusteredLights, SceneLightBudgetCapEnforcedWithExplicitRefusalReason) {
    ClusterGridConfig config{};
    config.tiles_x = 8;
    config.tiles_y = 6;
    config.depth_slices = 8;
    config.near_plane = 0.5f;
    config.far_plane = 100.0f;
    config.max_scene_lights = 48;
    config.max_lights_per_cluster = 64;
    config.max_total_index_entries = 8u * 6u * 8u * 64u;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);

    std::vector<LocalLight> lights;
    lights.reserve(72);
    for (std::uint32_t i = 0; i < 72u; ++i) {
        LocalLight light{};
        light.id = 200u + i;
        light.kind = LocalLightKind::Point;
        light.position = glm::vec3(0.0f, 0.0f, -10.0f - static_cast<float>(i % 12u));
        light.radius = 3.0f;
        lights.push_back(light);
    }

    const ClusterLightBudgetResult capped = BuildClusteredLightGrid(config, view, proj, lights);
    EXPECT_EQ(capped.accepted_lights.size(), 48u);
    EXPECT_EQ(capped.rejected_count, 24u);
    ASSERT_FALSE(capped.refusal_reasons.empty());
    EXPECT_NE(capped.refusal_reasons.front().find("scene light budget exceeded"),
              std::string::npos);

    // Negative control: lifting max_scene_lights above 72 accepts all lights without refusal.
    config.max_scene_lights = 128;
    config.max_lights_per_cluster = 128;
    config.max_total_index_entries = 8u * 6u * 8u * 128u;
    const ClusterLightBudgetResult uncapped = BuildClusteredLightGrid(config, view, proj, lights);
    EXPECT_EQ(uncapped.accepted_lights.size(), 72u);
    EXPECT_EQ(uncapped.rejected_count, 0u);
    EXPECT_TRUE(uncapped.refusal_reasons.empty());
}

TEST(ClusteredLights, PerClusterLightCapEnforcedWithExplicitRefusalReason) {
    ClusterGridConfig config{};
    config.tiles_x = 8;
    config.tiles_y = 6;
    config.depth_slices = 8;
    config.near_plane = 0.5f;
    config.far_plane = 100.0f;
    config.max_scene_lights = 128;
    config.max_lights_per_cluster = 16;
    config.max_total_index_entries = 8u * 6u * 8u * 64u;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);

    std::vector<LocalLight> overlapping;
    overlapping.reserve(40);
    for (std::uint32_t i = 0; i < 40u; ++i) {
        LocalLight light{};
        light.id = 300u + i;
        light.kind = LocalLightKind::Point;
        light.position = glm::vec3(0.0f, 0.0f, -8.0f);
        light.radius = 4.0f;
        overlapping.push_back(light);
    }

    const ClusterLightBudgetResult capped =
        BuildClusteredLightGrid(config, view, proj, overlapping);
    EXPECT_EQ(capped.accepted_lights.size(), 40u);
    EXPECT_EQ(capped.rejected_count, 0u);
    EXPECT_GT(capped.dropped_cluster_assignments, 0u);
    ASSERT_FALSE(capped.refusal_reasons.empty());
    EXPECT_NE(capped.refusal_reasons.front().find("per-cluster light cap exceeded"),
              std::string::npos);

    std::uint32_t max_observed = 0;
    for (const std::uint32_t count : capped.cluster_counts) {
        EXPECT_LE(count, config.max_lights_per_cluster);
        max_observed = std::max(max_observed, count);
    }
    EXPECT_EQ(max_observed, config.max_lights_per_cluster);

    // Negative control: lifting max_lights_per_cluster accommodates all 40 lights cleanly.
    config.max_lights_per_cluster = 64;
    const ClusterLightBudgetResult uncapped =
        BuildClusteredLightGrid(config, view, proj, overlapping);
    EXPECT_EQ(uncapped.dropped_cluster_assignments, 0u);
    EXPECT_TRUE(uncapped.refusal_reasons.empty());
}

TEST(ClusteredLights, TotalIndexBufferCapEnforcedWithExplicitRefusalReason) {
    ClusterGridConfig config{};
    config.tiles_x = 8;
    config.tiles_y = 6;
    config.depth_slices = 8;
    config.near_plane = 0.5f;
    config.far_plane = 100.0f;
    config.max_scene_lights = 128;
    config.max_lights_per_cluster = 64;
    config.max_total_index_entries = 12;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);

    std::vector<LocalLight> lights;
    for (std::uint32_t i = 0; i < 20u; ++i) {
        LocalLight light{};
        light.id = 400u + i;
        light.position = glm::vec3(0.0f, 0.0f, -10.0f);
        light.radius = 5.0f;
        lights.push_back(light);
    }

    const ClusterLightBudgetResult capped = BuildClusteredLightGrid(config, view, proj, lights);
    EXPECT_LE(capped.light_indices.size(), 12u);
    EXPECT_GT(capped.dropped_cluster_assignments, 0u);
    ASSERT_FALSE(capped.refusal_reasons.empty());
    EXPECT_NE(capped.refusal_reasons.front().find("cluster index buffer budget exceeded"),
              std::string::npos);

    // Negative control: sufficient total index budget yields zero drops and no refusals.
    config.max_total_index_entries = 8u * 6u * 8u * 64u;
    const ClusterLightBudgetResult uncapped = BuildClusteredLightGrid(config, view, proj, lights);
    EXPECT_EQ(uncapped.dropped_cluster_assignments, 0u);
    EXPECT_TRUE(uncapped.refusal_reasons.empty());
}

TEST(ClusteredLights, InvalidLightsAndInvalidConfigsAreRejectedWithExplicitReasons) {
    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);
    const ClusterGridConfig valid_config{};

    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    const float inf_val = std::numeric_limits<float>::infinity();

    std::vector<LocalLight> invalid_lights;
    {
        LocalLight l{};
        l.id = 1;
        l.radius = 0.0f;
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 2;
        l.radius = -3.0f;
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 3;
        l.radius = nan_val;
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 4;
        l.radius = inf_val;
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 5;
        l.position = glm::vec3(nan_val, 0.0f, -5.0f);
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 6;
        l.intensity = -1.0f;
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 7;
        l.kind = LocalLightKind::Spot;
        l.direction = glm::vec3(0.0f, 0.0f, 0.0f);
        invalid_lights.push_back(l);
    }
    {
        LocalLight l{};
        l.id = 8;
        l.kind = LocalLightKind::Spot;
        l.direction = glm::vec3(0.0f, -1.0f, 0.0f);
        l.inner_cos = 0.4f;
        l.outer_cos = 0.8f;
        invalid_lights.push_back(l);
    }

    const ClusterLightBudgetResult bad_lights_result =
        BuildClusteredLightGrid(valid_config, view, proj, invalid_lights);
    EXPECT_TRUE(bad_lights_result.accepted_lights.empty());
    EXPECT_EQ(bad_lights_result.rejected_count, invalid_lights.size());
    EXPECT_EQ(bad_lights_result.refusal_reasons.size(), invalid_lights.size());
    for (const std::string& reason : bad_lights_result.refusal_reasons) {
        EXPECT_FALSE(reason.empty());
    }

    ClusterGridConfig bad_depth_config = valid_config;
    bad_depth_config.near_plane = 10.0f;
    bad_depth_config.far_plane = 5.0f;
    const ClusterLightBudgetResult bad_depth_result =
        BuildClusteredLightGrid(bad_depth_config, view, proj, invalid_lights);
    EXPECT_TRUE(bad_depth_result.accepted_lights.empty());
    EXPECT_TRUE(bad_depth_result.cluster_offsets.empty());
    ASSERT_FALSE(bad_depth_result.refusal_reasons.empty());
    EXPECT_FALSE(bad_depth_result.refusal_reasons.front().empty());

    glm::mat4 non_finite_proj = proj;
    non_finite_proj[0][0] = nan_val;
    const ClusterLightBudgetResult bad_proj_result =
        BuildClusteredLightGrid(valid_config, view, non_finite_proj, invalid_lights);
    EXPECT_TRUE(bad_proj_result.cluster_offsets.empty());
    ASSERT_FALSE(bad_proj_result.refusal_reasons.empty());
    EXPECT_FALSE(bad_proj_result.refusal_reasons.front().empty());
}

TEST(ClusteredLights, FortyEightLightsMatchBruteForceWhileLegacy32LightCapDiverges) {
    ClusterGridConfig config{};
    config.tiles_x = 16;
    config.tiles_y = 9;
    config.depth_slices = 24;
    config.near_plane = 0.5f;
    config.far_plane = 120.0f;
    config.max_scene_lights = 1024;
    config.max_lights_per_cluster = 64;
    config.max_total_index_entries = 16u * 9u * 24u * 64u;

    const glm::vec3 camera_pos(0.0f, 3.0f, 0.0f);
    const glm::mat4 view =
        glm::lookAt(camera_pos, glm::vec3(0.0f, 3.0f, -10.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 120.0f);

    const std::vector<LocalLight> lights = MakeFortyEightLightScene();
    ASSERT_EQ(lights.size(), 48u);
    ASSERT_GT(lights.size(), kLegacyUniformLightLimit);

    const ClusterLightBudgetResult grid = BuildClusteredLightGrid(config, view, proj, lights);
    ASSERT_EQ(grid.accepted_lights.size(), 48u);
    EXPECT_EQ(grid.rejected_count, 0u);
    EXPECT_EQ(grid.dropped_cluster_assignments, 0u);
    EXPECT_TRUE(grid.refusal_reasons.empty());

    const std::vector<LocalLight> legacy_first_32(
        lights.begin(), lights.begin() + static_cast<std::ptrdiff_t>(kLegacyUniformLightLimit));
    const std::vector<LocalLight> legacy_nearest_32 = SelectNearestLegacyLights(lights, camera_pos);

    float max_clustered_error = 0.0f;
    float max_legacy_first32_error = 0.0f;
    float max_legacy_nearest32_error = 0.0f;
    std::uint32_t evaluated_probes = 0;
    std::uint32_t lit_far_band_probes = 0;

    // Sample surfaces directly under every light (both near 0..31 and mid-far 32..47 bands).
    for (std::size_t i = 0; i < lights.size(); ++i) {
        const LocalLight& light = lights[i];
        LocalLightSurface surface{};
        surface.world_position = glm::vec3(light.position.x, 0.0f, light.position.z);
        surface.world_normal = glm::vec3(0.0f, 1.0f, 0.0f);
        surface.albedo = glm::vec3(0.85f, 0.85f, 0.85f);

        const std::optional<ClusterCoord> coord =
            LocateCluster(config, view, proj, surface.world_position);
        ASSERT_TRUE(coord.has_value());
        if (!coord) {
            return;
        }

        const glm::vec3 reference = EvaluateBruteForceLocalLighting(lights, surface);
        const glm::vec3 clustered = EvaluateClusteredLocalLighting(grid, view, proj, surface);
        const glm::vec3 legacy_first = EvaluateBruteForceLocalLighting(legacy_first_32, surface);
        const glm::vec3 legacy_nearest =
            EvaluateBruteForceLocalLighting(legacy_nearest_32, surface);

        EXPECT_NEAR(clustered.x, reference.x, 1e-4f);
        EXPECT_NEAR(clustered.y, reference.y, 1e-4f);
        EXPECT_NEAR(clustered.z, reference.z, 1e-4f);

        max_clustered_error = std::max(max_clustered_error, glm::length(clustered - reference));
        max_legacy_first32_error =
            std::max(max_legacy_first32_error, glm::length(legacy_first - reference));
        max_legacy_nearest32_error =
            std::max(max_legacy_nearest32_error, glm::length(legacy_nearest - reference));
        ++evaluated_probes;

        if (i >= static_cast<std::size_t>(kLegacyUniformLightLimit) &&
            glm::length(reference) > 0.1f) {
            ++lit_far_band_probes;
        }
    }

    EXPECT_EQ(evaluated_probes, 48u);
    EXPECT_EQ(lit_far_band_probes, 16u);
    EXPECT_LT(max_clustered_error, 1e-4f);
    EXPECT_GT(max_legacy_first32_error, 0.25f);
    EXPECT_GT(max_legacy_nearest32_error, 0.25f);
}

TEST(ClusteredLights, HighLightCount128LightsMatchesBruteForceReference) {
    ClusterGridConfig config{};
    config.tiles_x = 16;
    config.tiles_y = 9;
    config.depth_slices = 24;
    config.near_plane = 0.5f;
    config.far_plane = 150.0f;

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 3.0f, 0.0f), glm::vec3(0.0f, 3.0f, -10.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.5f, 150.0f);

    std::vector<LocalLight> lights;
    lights.reserve(128);
    for (std::uint32_t i = 0; i < 128u; ++i) {
        const std::uint32_t col = i % 8u;
        const std::uint32_t row = i / 8u;
        LocalLight light{};
        light.id = 1000u + i;
        light.kind = static_cast<LocalLightKind>(i % 3u);
        light.position = glm::vec3(
            -5.25f + static_cast<float>(col) * 1.5f, 2.5f, -9.0f - static_cast<float>(row) * 5.0f);
        light.direction = glm::normalize(glm::vec3(0.0f, -1.0f, 0.0f));
        light.radius = 5.5f;
        light.inner_cos = 0.85f;
        light.outer_cos = 0.50f;
        light.color = glm::vec3(0.8f, 0.6f, 0.9f);
        light.intensity = 4.0f;
        lights.push_back(light);
    }

    const ClusterLightBudgetResult grid = BuildClusteredLightGrid(config, view, proj, lights);
    ASSERT_EQ(grid.accepted_lights.size(), 128u);
    EXPECT_TRUE(grid.refusal_reasons.empty());

    for (std::size_t i = 0; i < lights.size(); i += 4) {
        const LocalLightSurface surface{
            .world_position = glm::vec3(lights[i].position.x, 0.0f, lights[i].position.z),
            .world_normal = glm::vec3(0.0f, 1.0f, 0.0f),
            .albedo = glm::vec3(0.9f, 0.9f, 0.9f),
        };
        ASSERT_TRUE(LocateCluster(config, view, proj, surface.world_position).has_value());
        const glm::vec3 reference = EvaluateBruteForceLocalLighting(lights, surface);
        const glm::vec3 clustered = EvaluateClusteredLocalLighting(grid, view, proj, surface);
        EXPECT_LT(glm::length(clustered - reference), 1e-4f);
    }
}

TEST(ClusteredLights, LogarithmicDepthSlicingAndLocateClusterAreConsistent) {
    ClusterGridConfig config{};
    config.tiles_x = 16;
    config.tiles_y = 9;
    config.depth_slices = 16;
    config.near_plane = 0.2f;
    config.far_plane = 200.0f;

    EXPECT_FLOAT_EQ(ClusterSliceDepth(config, 0u), config.near_plane);
    EXPECT_FLOAT_EQ(ClusterSliceDepth(config, config.depth_slices), config.far_plane);

    const float expected_ratio = std::pow(config.far_plane / config.near_plane,
                                          1.0f / static_cast<float>(config.depth_slices));
    for (std::uint32_t s = 0; s < config.depth_slices; ++s) {
        const float d0 = ClusterSliceDepth(config, s);
        const float d1 = ClusterSliceDepth(config, s + 1u);
        EXPECT_GT(d1, d0);
        EXPECT_NEAR(d1 / d0, expected_ratio, 1e-4f);
    }

    const glm::mat4 view = glm::lookAt(
        glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 proj = MakeReversedZProjection(60.0f, 16.0f / 9.0f, 0.2f, 200.0f);

    // Points outside frustum return std::nullopt.
    EXPECT_FALSE(LocateCluster(config, view, proj, glm::vec3(0.0f, 0.0f, 1.0f)).has_value());
    EXPECT_FALSE(LocateCluster(config, view, proj, glm::vec3(0.0f, 0.0f, -0.1f)).has_value());
    EXPECT_FALSE(LocateCluster(config, view, proj, glm::vec3(0.0f, 0.0f, -250.0f)).has_value());
    EXPECT_FALSE(LocateCluster(config, view, proj, glm::vec3(500.0f, 0.0f, -10.0f)).has_value());

    // Points inside frustum (including exact slice boundaries) fall inside their cluster AABB.
    for (std::uint32_t s = 0; s < config.depth_slices; ++s) {
        const float d0 = ClusterSliceDepth(config, s);
        const float d1 = ClusterSliceDepth(config, s + 1u);
        const float mid_depth = 0.5f * (d0 + d1);
        const glm::vec3 world_pos(0.0f, 0.0f, -mid_depth);

        const std::optional<ClusterCoord> coord = LocateCluster(config, view, proj, world_pos);
        ASSERT_TRUE(coord.has_value());
        if (!coord) {
            return;
        }
        EXPECT_EQ(coord->slice_z, s);
        const ClusterAabb aabb =
            ComputeClusterAabb(config, proj, coord->tile_x, coord->tile_y, coord->slice_z);
        EXPECT_GE(world_pos.x, aabb.min_corner.x - 1e-4f);
        EXPECT_LE(world_pos.x, aabb.max_corner.x + 1e-4f);
        EXPECT_GE(world_pos.y, aabb.min_corner.y - 1e-4f);
        EXPECT_LE(world_pos.y, aabb.max_corner.y + 1e-4f);
        EXPECT_GE(world_pos.z, aabb.min_corner.z - 1e-4f);
        EXPECT_LE(world_pos.z, aabb.max_corner.z + 1e-4f);
    }
}

} // namespace
