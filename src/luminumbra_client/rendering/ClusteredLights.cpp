#include "rendering/ClusteredLights.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

constexpr float kDirectionEpsilonSq = 1e-12f;
constexpr float kProjectionEpsilon = 1e-6f;
constexpr float kConservativeEpsilon = 1e-5f;
constexpr float kCosFortyFiveDegrees = 0.7071067811865475244f;

bool IsFiniteVec3(const glm::vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool IsFiniteMat4(const glm::mat4& matrix) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(matrix[col][row])) {
                return false;
            }
        }
    }
    return true;
}

bool IsValidLightKind(LocalLightKind kind) {
    return kind == LocalLightKind::Point || kind == LocalLightKind::Spot ||
           kind == LocalLightKind::EmissiveProxy;
}

std::string ValidateConfigAndCamera(const ClusterGridConfig& config,
                                    const glm::mat4& view,
                                    const glm::mat4& proj) {
    if (config.tiles_x == 0u || config.tiles_y == 0u || config.depth_slices == 0u) {
        return "invalid cluster grid dimensions: tiles_x, tiles_y, and depth_slices must be > 0";
    }
    const std::uint64_t xy_count =
        static_cast<std::uint64_t>(config.tiles_x) * static_cast<std::uint64_t>(config.tiles_y);
    if (xy_count > kMaxClusterGridCells ||
        static_cast<std::uint64_t>(config.depth_slices) > kMaxClusterGridCells / xy_count) {
        return "invalid cluster grid dimensions: total cluster count exceeds limit";
    }
    if (!std::isfinite(config.near_plane) || !std::isfinite(config.far_plane) ||
        config.near_plane <= 0.0f || config.far_plane <= config.near_plane) {
        return "invalid depth planes: require 0 < near_plane < far_plane";
    }
    if (config.max_scene_lights == 0u) {
        return "invalid scene budget: max_scene_lights must be > 0";
    }
    if (config.max_lights_per_cluster == 0u) {
        return "invalid cluster budget: max_lights_per_cluster must be > 0";
    }
    if (config.max_total_index_entries == 0u) {
        return "invalid index buffer budget: max_total_index_entries must be > 0";
    }
    if (!IsFiniteMat4(view) || !IsFiniteMat4(proj)) {
        return "invalid camera matrices: view and projection must be finite";
    }
    if (std::abs(proj[0][0]) <= kProjectionEpsilon || std::abs(proj[1][1]) <= kProjectionEpsilon ||
        (std::abs(proj[2][3]) <= kProjectionEpsilon &&
         std::abs(proj[3][3]) <= kProjectionEpsilon)) {
        return "invalid projection matrix: singular X/Y/W projection terms";
    }
    return {};
}

std::string ValidateLight(const LocalLight& light) {
    if (!IsValidLightKind(light.kind)) {
        return "light id=" + std::to_string(light.id) + " rejected: unknown light kind";
    }
    if (!IsFiniteVec3(light.position)) {
        return "light id=" + std::to_string(light.id) + " rejected: non-finite position";
    }
    if (!std::isfinite(light.radius) || light.radius <= 0.0f) {
        return "light id=" + std::to_string(light.id) +
               " rejected: non-positive or non-finite radius";
    }
    if (!IsFiniteVec3(light.color) || light.color.x < 0.0f || light.color.y < 0.0f ||
        light.color.z < 0.0f) {
        return "light id=" + std::to_string(light.id) + " rejected: invalid color";
    }
    if (!std::isfinite(light.intensity) || light.intensity < 0.0f) {
        return "light id=" + std::to_string(light.id) + " rejected: invalid intensity";
    }
    if (light.kind == LocalLightKind::Spot) {
        if (!IsFiniteVec3(light.direction) ||
            glm::dot(light.direction, light.direction) <= kDirectionEpsilonSq) {
            return "light id=" + std::to_string(light.id) +
                   " rejected: invalid spotlight direction";
        }
        if (!std::isfinite(light.inner_cos) || !std::isfinite(light.outer_cos) ||
            light.inner_cos < -1.0f || light.inner_cos > 1.0f || light.outer_cos < -1.0f ||
            light.outer_cos > 1.0f || light.inner_cos < light.outer_cos) {
            return "light id=" + std::to_string(light.id) +
                   " rejected: invalid spotlight cone cosines";
        }
    }
    return {};
}

auto CanonicalLightKey(const LocalLight& light) {
    return std::make_tuple(light.id,
                           static_cast<std::uint32_t>(light.kind),
                           light.position.x,
                           light.position.y,
                           light.position.z,
                           light.direction.x,
                           light.direction.y,
                           light.direction.z,
                           light.radius,
                           light.inner_cos,
                           light.outer_cos,
                           light.color.x,
                           light.color.y,
                           light.color.z,
                           light.intensity);
}

glm::vec3
UnprojectNdcAtViewDepth(const glm::mat4& proj, float ndc_x, float ndc_y, float view_depth) {
    const float z_view = -view_depth;
    const float clip_w = proj[2][3] * z_view + proj[3][3];
    const float x_view = (ndc_x * clip_w - proj[2][0] * z_view - proj[3][0]) / proj[0][0];
    const float y_view = (ndc_y * clip_w - proj[2][1] * z_view - proj[3][1]) / proj[1][1];
    return glm::vec3(x_view, y_view, z_view);
}

LocalLight TransformLightToViewSpace(const LocalLight& light, const glm::mat4& view) {
    LocalLight transformed = light;
    transformed.position = glm::vec3(view * glm::vec4(light.position, 1.0f));
    if (light.kind == LocalLightKind::Spot) {
        const glm::vec3 view_dir = glm::mat3(view) * light.direction;
        const float dir_len_sq = glm::dot(view_dir, view_dir);
        if (dir_len_sq > kDirectionEpsilonSq) {
            transformed.direction = view_dir / std::sqrt(dir_len_sq);
        } else {
            transformed.direction = glm::vec3(0.0f, 0.0f, -1.0f);
        }
    }
    return transformed;
}

bool SpotIntersectsClusterAabb(const LocalLight& view_light, const ClusterAabb& aabb) {
    if (!SphereIntersectsClusterAabb(view_light.position, view_light.radius, aabb)) {
        return false;
    }
    if (view_light.outer_cos <= 0.0f) {
        return true;
    }

    const float dir_len_sq = glm::dot(view_light.direction, view_light.direction);
    if (dir_len_sq <= kDirectionEpsilonSq) {
        return true;
    }
    const glm::vec3 dir = view_light.direction / std::sqrt(dir_len_sq);

    LocalLight normalized_spot = view_light;
    normalized_spot.direction = dir;
    const LocalLightBoundingSphere cone_bound = ComputeLightBoundingSphere(normalized_spot);
    if (!SphereIntersectsClusterAabb(
            cone_bound.center, cone_bound.radius + kConservativeEpsilon, aabb)) {
        return false;
    }

    const glm::vec3 box_center = 0.5f * (aabb.min_corner + aabb.max_corner);
    const glm::vec3 box_extents = 0.5f * (aabb.max_corner - aabb.min_corner);
    const glm::vec3 apex_to_center = box_center - view_light.position;

    const float center_proj = glm::dot(apex_to_center, dir);
    const float extent_proj = glm::dot(box_extents, glm::abs(dir));
    const float max_proj = center_proj + extent_proj;
    const float min_proj = center_proj - extent_proj;
    if (max_proj < -kConservativeEpsilon || min_proj > view_light.radius + kConservativeEpsilon) {
        return false;
    }

    const float cluster_radius = glm::length(box_extents);
    const float dist_sq = glm::dot(apex_to_center, apex_to_center);
    const float perp_sq = std::max(0.0f, dist_sq - center_proj * center_proj);
    const float perp = std::sqrt(perp_sq);
    const float sin_outer =
        std::sqrt(std::max(0.0f, 1.0f - view_light.outer_cos * view_light.outer_cos));
    const float lateral_dist = perp * view_light.outer_cos - center_proj * sin_outer;
    return lateral_dist <= cluster_radius + kConservativeEpsilon;
}

struct InvalidLightRecord {
    std::uint32_t id = 0;
    std::string reason;
};

void CollectAndFilterLights(std::span<const LocalLight> input_lights,
                            std::uint32_t max_scene_lights,
                            ClusterLightBudgetResult& result) {
    std::vector<LocalLight> valid_lights;
    valid_lights.reserve(input_lights.size());
    std::vector<InvalidLightRecord> invalid_records;

    for (const LocalLight& raw_light : input_lights) {
        const std::string error = ValidateLight(raw_light);
        if (!error.empty()) {
            invalid_records.push_back(InvalidLightRecord{raw_light.id, error});
            continue;
        }
        LocalLight normalized = raw_light;
        if (normalized.kind == LocalLightKind::Spot) {
            normalized.direction = glm::normalize(normalized.direction);
        }
        valid_lights.push_back(normalized);
    }

    std::sort(invalid_records.begin(),
              invalid_records.end(),
              [](const InvalidLightRecord& lhs, const InvalidLightRecord& rhs) {
                  return std::tie(lhs.id, lhs.reason) < std::tie(rhs.id, rhs.reason);
              });
    for (const InvalidLightRecord& record : invalid_records) {
        ++result.rejected_count;
        result.refusal_reasons.push_back(record.reason);
    }

    std::sort(
        valid_lights.begin(), valid_lights.end(), [](const LocalLight& lhs, const LocalLight& rhs) {
            return CanonicalLightKey(lhs) < CanonicalLightKey(rhs);
        });

    const std::size_t valid_count = valid_lights.size();
    if (valid_count > static_cast<std::size_t>(max_scene_lights)) {
        const std::size_t overflow = valid_count - static_cast<std::size_t>(max_scene_lights);
        result.rejected_count += static_cast<std::uint32_t>(overflow);
        result.refusal_reasons.push_back("scene light budget exceeded: accepted " +
                                         std::to_string(max_scene_lights) + " of " +
                                         std::to_string(valid_count) + " valid lights (" +
                                         std::to_string(overflow) + " rejected)");
        valid_lights.resize(static_cast<std::size_t>(max_scene_lights));
    }

    result.accepted_lights = std::move(valid_lights);
}

void AssignLightsToClusters(const ClusterGridConfig& config,
                            const glm::mat4& view,
                            const glm::mat4& proj,
                            ClusterLightBudgetResult& result) {
    const std::size_t total_clusters = static_cast<std::size_t>(config.tiles_x) *
                                       static_cast<std::size_t>(config.tiles_y) *
                                       static_cast<std::size_t>(config.depth_slices);
    result.cluster_offsets.assign(total_clusters, 0u);
    result.cluster_counts.assign(total_clusters, 0u);

    std::vector<LocalLight> view_lights;
    view_lights.reserve(result.accepted_lights.size());
    for (const LocalLight& light : result.accepted_lights) {
        view_lights.push_back(TransformLightToViewSpace(light, view));
    }

    std::vector<std::uint32_t> slice_candidates;
    slice_candidates.reserve(view_lights.size());

    std::uint32_t clusters_exceeding_cap = 0;
    std::uint32_t per_cluster_dropped = 0;
    std::uint32_t total_index_dropped = 0;

    for (std::uint32_t slice_z = 0; slice_z < config.depth_slices; ++slice_z) {
        const float slice_near_depth = ClusterSliceDepth(config, slice_z);
        const float slice_far_depth = ClusterSliceDepth(config, slice_z + 1u);
        const float slice_min_z = -slice_far_depth;
        const float slice_max_z = -slice_near_depth;

        slice_candidates.clear();
        for (std::size_t idx = 0; idx < view_lights.size(); ++idx) {
            const LocalLight& light = view_lights[idx];
            if (light.position.z + light.radius >= slice_min_z &&
                light.position.z - light.radius <= slice_max_z) {
                slice_candidates.push_back(static_cast<std::uint32_t>(idx));
            }
        }

        for (std::uint32_t tile_y = 0; tile_y < config.tiles_y; ++tile_y) {
            for (std::uint32_t tile_x = 0; tile_x < config.tiles_x; ++tile_x) {
                const std::size_t flat_index =
                    (static_cast<std::size_t>(slice_z) * static_cast<std::size_t>(config.tiles_y) +
                     static_cast<std::size_t>(tile_y)) *
                        static_cast<std::size_t>(config.tiles_x) +
                    static_cast<std::size_t>(tile_x);

                result.cluster_offsets[flat_index] =
                    static_cast<std::uint32_t>(result.light_indices.size());

                if (slice_candidates.empty()) {
                    continue;
                }

                const ClusterAabb aabb = ComputeClusterAabb(config, proj, tile_x, tile_y, slice_z);
                std::uint32_t cluster_count = 0;
                bool cluster_capped = false;

                for (const std::uint32_t light_idx : slice_candidates) {
                    if (!LightIntersectsClusterAabb(view_lights[light_idx], aabb)) {
                        continue;
                    }
                    if (cluster_count >= config.max_lights_per_cluster) {
                        cluster_capped = true;
                        ++per_cluster_dropped;
                        ++result.dropped_cluster_assignments;
                        continue;
                    }
                    if (result.light_indices.size() >=
                        static_cast<std::size_t>(config.max_total_index_entries)) {
                        ++total_index_dropped;
                        ++result.dropped_cluster_assignments;
                        continue;
                    }
                    result.light_indices.push_back(light_idx);
                    ++cluster_count;
                }

                if (cluster_capped) {
                    ++clusters_exceeding_cap;
                }
                result.cluster_counts[flat_index] = cluster_count;
            }
        }
    }

    if (clusters_exceeding_cap > 0u) {
        result.refusal_reasons.push_back(
            "per-cluster light cap exceeded: " + std::to_string(clusters_exceeding_cap) +
            " cluster(s) exceeded max_lights_per_cluster=" +
            std::to_string(config.max_lights_per_cluster) + " (" +
            std::to_string(per_cluster_dropped) + " assignments dropped)");
    }
    if (total_index_dropped > 0u) {
        result.refusal_reasons.push_back(
            "cluster index buffer budget exceeded: max_total_index_entries=" +
            std::to_string(config.max_total_index_entries) + " (" +
            std::to_string(total_index_dropped) + " assignments dropped)");
    }
}

} // namespace

float ClusterSliceDepth(const ClusterGridConfig& config, std::uint32_t slice_boundary) {
    if (config.depth_slices == 0u || slice_boundary == 0u) {
        return config.near_plane;
    }
    if (slice_boundary >= config.depth_slices) {
        return config.far_plane;
    }
    const double near_d = static_cast<double>(config.near_plane);
    const double far_d = static_cast<double>(config.far_plane);
    const double fraction =
        static_cast<double>(slice_boundary) / static_cast<double>(config.depth_slices);
    return static_cast<float>(near_d * std::pow(far_d / near_d, fraction));
}

ClusterAabb ComputeClusterAabb(const ClusterGridConfig& config,
                               const glm::mat4& proj,
                               std::uint32_t tile_x,
                               std::uint32_t tile_y,
                               std::uint32_t slice_z) {
    const float inv_tiles_x = 1.0f / static_cast<float>(config.tiles_x);
    const float inv_tiles_y = 1.0f / static_cast<float>(config.tiles_y);
    const float ndc_x0 = -1.0f + 2.0f * static_cast<float>(tile_x) * inv_tiles_x;
    const float ndc_x1 = -1.0f + 2.0f * static_cast<float>(tile_x + 1u) * inv_tiles_x;
    const float ndc_y0 = -1.0f + 2.0f * static_cast<float>(tile_y) * inv_tiles_y;
    const float ndc_y1 = -1.0f + 2.0f * static_cast<float>(tile_y + 1u) * inv_tiles_y;

    const float near_depth = ClusterSliceDepth(config, slice_z);
    const float far_depth = ClusterSliceDepth(config, slice_z + 1u);

    const std::array<float, 2> xs{ndc_x0, ndc_x1};
    const std::array<float, 2> ys{ndc_y0, ndc_y1};
    const std::array<float, 2> depths{near_depth, far_depth};

    glm::vec3 min_corner(std::numeric_limits<float>::infinity());
    glm::vec3 max_corner(-std::numeric_limits<float>::infinity());

    for (const float depth : depths) {
        for (const float ndc_y : ys) {
            for (const float ndc_x : xs) {
                const glm::vec3 corner = UnprojectNdcAtViewDepth(proj, ndc_x, ndc_y, depth);
                min_corner = glm::min(min_corner, corner);
                max_corner = glm::max(max_corner, corner);
            }
        }
    }

    return ClusterAabb{min_corner, max_corner};
}

std::optional<ClusterCoord> LocateCluster(const ClusterGridConfig& config,
                                          const glm::mat4& view,
                                          const glm::mat4& proj,
                                          const glm::vec3& world_position) {
    if (!ValidateConfigAndCamera(config, view, proj).empty() || !IsFiniteVec3(world_position)) {
        return std::nullopt;
    }

    const glm::vec4 view_pos = view * glm::vec4(world_position, 1.0f);
    const float view_depth = -view_pos.z;
    if (!std::isfinite(view_depth) || view_depth < config.near_plane ||
        view_depth > config.far_plane) {
        return std::nullopt;
    }

    const glm::vec4 clip = proj * view_pos;
    if (!std::isfinite(clip.x) || !std::isfinite(clip.y) || !std::isfinite(clip.w) ||
        clip.w <= 1e-7f) {
        return std::nullopt;
    }

    const float ndc_x = clip.x / clip.w;
    const float ndc_y = clip.y / clip.w;
    if (ndc_x < -1.0f || ndc_x > 1.0f || ndc_y < -1.0f || ndc_y > 1.0f) {
        return std::nullopt;
    }

    const float u = (ndc_x + 1.0f) * 0.5f;
    const float v = (ndc_y + 1.0f) * 0.5f;
    const float scaled_x = std::floor(u * static_cast<float>(config.tiles_x));
    const float scaled_y = std::floor(v * static_cast<float>(config.tiles_y));
    const std::uint32_t tile_x =
        std::min(config.tiles_x - 1u, static_cast<std::uint32_t>(std::max(0.0f, scaled_x)));
    const std::uint32_t tile_y =
        std::min(config.tiles_y - 1u, static_cast<std::uint32_t>(std::max(0.0f, scaled_y)));

    const double near_d = static_cast<double>(config.near_plane);
    const double far_d = static_cast<double>(config.far_plane);
    const double depth_d = static_cast<double>(view_depth);
    const double log_ratio = std::log(far_d / near_d);
    const double log_depth = std::log(depth_d / near_d);
    const double scaled = (log_depth / log_ratio) * static_cast<double>(config.depth_slices);

    std::uint32_t slice_z = 0;
    if (scaled > 0.0) {
        const auto floored = static_cast<std::uint32_t>(std::floor(scaled));
        slice_z = std::min(config.depth_slices - 1u, floored);
    }
    while (slice_z + 1u < config.depth_slices &&
           view_depth >= ClusterSliceDepth(config, slice_z + 1u)) {
        ++slice_z;
    }
    while (slice_z > 0u && view_depth < ClusterSliceDepth(config, slice_z)) {
        --slice_z;
    }

    const std::uint32_t flat_index = (slice_z * config.tiles_y + tile_y) * config.tiles_x + tile_x;
    return ClusterCoord{tile_x, tile_y, slice_z, flat_index};
}

LocalLightBoundingSphere ComputeLightBoundingSphere(const LocalLight& light) {
    if (light.kind != LocalLightKind::Spot || light.outer_cos <= 0.0f) {
        return LocalLightBoundingSphere{light.position, light.radius};
    }

    const float dir_len_sq = glm::dot(light.direction, light.direction);
    if (dir_len_sq <= kDirectionEpsilonSq) {
        return LocalLightBoundingSphere{light.position, light.radius};
    }
    const glm::vec3 dir = light.direction / std::sqrt(dir_len_sq);

    if (light.outer_cos >= kCosFortyFiveDegrees) {
        const float bound_radius = light.radius / (2.0f * light.outer_cos);
        return LocalLightBoundingSphere{light.position + dir * bound_radius, bound_radius};
    }

    const float sin_outer = std::sqrt(std::max(0.0f, 1.0f - light.outer_cos * light.outer_cos));
    const glm::vec3 center = light.position + dir * (light.radius * light.outer_cos);
    const float bound_radius = light.radius * sin_outer;
    return LocalLightBoundingSphere{center, bound_radius};
}

bool SphereIntersectsClusterAabb(const glm::vec3& center, float radius, const ClusterAabb& aabb) {
    if (!IsFiniteVec3(center) || !std::isfinite(radius) || radius < 0.0f) {
        return false;
    }
    const glm::vec3 closest = glm::clamp(center, aabb.min_corner, aabb.max_corner);
    const glm::vec3 delta = center - closest;
    return glm::dot(delta, delta) <= radius * radius;
}

bool LightIntersectsClusterAabb(const LocalLight& view_space_light, const ClusterAabb& aabb) {
    if (view_space_light.kind == LocalLightKind::Spot) {
        return SpotIntersectsClusterAabb(view_space_light, aabb);
    }
    return SphereIntersectsClusterAabb(view_space_light.position, view_space_light.radius, aabb);
}

ClusterLightBudgetResult BuildClusteredLightGrid(const ClusterGridConfig& config,
                                                 const glm::mat4& view,
                                                 const glm::mat4& proj,
                                                 std::span<const LocalLight> input_lights) {
    ClusterLightBudgetResult result{};
    result.config = config;

    const std::string config_error = ValidateConfigAndCamera(config, view, proj);
    if (!config_error.empty()) {
        result.rejected_count = static_cast<std::uint32_t>(input_lights.size());
        result.refusal_reasons.push_back(config_error);
        return result;
    }

    CollectAndFilterLights(input_lights, config.max_scene_lights, result);
    AssignLightsToClusters(config, view, proj, result);
    return result;
}

glm::vec3 EvaluateSingleLocalLight(const LocalLight& light, const LocalLightSurface& surface) {
    if (!ValidateLight(light).empty() || !IsFiniteVec3(surface.world_position) ||
        !IsFiniteVec3(surface.world_normal) || !IsFiniteVec3(surface.albedo)) {
        return glm::vec3(0.0f);
    }
    const float normal_len_sq = glm::dot(surface.world_normal, surface.world_normal);
    if (normal_len_sq <= kDirectionEpsilonSq) {
        return glm::vec3(0.0f);
    }
    const glm::vec3 normal = surface.world_normal / std::sqrt(normal_len_sq);

    const glm::vec3 to_light = light.position - surface.world_position;
    const float dist_sq = glm::dot(to_light, to_light);
    const float radius_sq = light.radius * light.radius;
    if (dist_sq >= radius_sq) {
        return glm::vec3(0.0f);
    }

    const float dist = std::sqrt(dist_sq);
    const float ratio = dist / light.radius;
    const float ratio2 = ratio * ratio;
    const float window = std::max(0.0f, 1.0f - ratio2 * ratio2);
    const float attenuation = (window * window) / (dist_sq + 1.0f);

    const glm::vec3 light_dir = (dist > kProjectionEpsilon) ? (to_light / dist) : normal;
    const float raw_ndotl = glm::dot(normal, light_dir);

    float angular_factor = 1.0f;
    float diffuse = std::max(0.0f, raw_ndotl);

    if (light.kind == LocalLightKind::Spot) {
        const glm::vec3 spot_dir = glm::normalize(light.direction);
        const float spot_cos = glm::dot(spot_dir, -light_dir);
        if (spot_cos <= light.outer_cos) {
            return glm::vec3(0.0f);
        }
        const float cos_span = light.inner_cos - light.outer_cos;
        if (cos_span > kProjectionEpsilon) {
            const float t = std::clamp((spot_cos - light.outer_cos) / cos_span, 0.0f, 1.0f);
            angular_factor = t * t * (3.0f - 2.0f * t);
        }
    } else if (light.kind == LocalLightKind::EmissiveProxy) {
        constexpr float kEmissiveWrap = 0.25f;
        diffuse = std::max(0.0f, (raw_ndotl + kEmissiveWrap) / (1.0f + kEmissiveWrap));
    }

    const float weight = light.intensity * attenuation * angular_factor * diffuse;
    return surface.albedo * light.color * weight;
}

glm::vec3 EvaluateClusteredLocalLighting(const ClusterLightBudgetResult& grid,
                                         const glm::mat4& view,
                                         const glm::mat4& proj,
                                         const LocalLightSurface& surface) {
    if (grid.cluster_offsets.empty() || grid.cluster_counts.empty()) {
        return glm::vec3(0.0f);
    }
    const std::optional<ClusterCoord> coord =
        LocateCluster(grid.config, view, proj, surface.world_position);
    if (!coord) {
        return glm::vec3(0.0f);
    }
    const std::size_t flat_index = static_cast<std::size_t>(coord->flat_index);
    if (flat_index >= grid.cluster_offsets.size() || flat_index >= grid.cluster_counts.size()) {
        return glm::vec3(0.0f);
    }

    const std::size_t offset = static_cast<std::size_t>(grid.cluster_offsets[flat_index]);
    const std::size_t count = static_cast<std::size_t>(grid.cluster_counts[flat_index]);
    if (offset > grid.light_indices.size() || count > grid.light_indices.size() - offset) {
        return glm::vec3(0.0f);
    }

    glm::vec3 radiance{0.0f, 0.0f, 0.0f};
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t light_idx = static_cast<std::size_t>(grid.light_indices[offset + i]);
        if (light_idx < grid.accepted_lights.size()) {
            radiance += EvaluateSingleLocalLight(grid.accepted_lights[light_idx], surface);
        }
    }
    return radiance;
}

glm::vec3 EvaluateBruteForceLocalLighting(std::span<const LocalLight> lights,
                                          const LocalLightSurface& surface) {
    glm::vec3 radiance{0.0f, 0.0f, 0.0f};
    for (const LocalLight& light : lights) {
        radiance += EvaluateSingleLocalLight(light, surface);
    }
    return radiance;
}

} // namespace Luminumbra::Rendering
