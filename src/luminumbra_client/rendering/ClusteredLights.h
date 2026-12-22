#pragma once

#include <cstdint>
#include <glm/glm.hpp>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

inline constexpr std::uint32_t kLegacyUniformLightLimit = 32;
inline constexpr std::uint32_t kDefaultMaxSceneLights = 1024;
inline constexpr std::uint32_t kDefaultMaxLightsPerCluster = 64;
inline constexpr std::uint32_t kMaxClusterGridCells = 1u << 20u;

struct ClusterGridConfig {
    std::uint32_t tiles_x = 16;
    std::uint32_t tiles_y = 9;
    std::uint32_t depth_slices = 24;
    float near_plane = 0.1f;
    float far_plane = 1000.0f;
    std::uint32_t max_scene_lights = kDefaultMaxSceneLights;
    std::uint32_t max_lights_per_cluster = kDefaultMaxLightsPerCluster;
    std::uint32_t max_total_index_entries = 16u * 9u * 24u * kDefaultMaxLightsPerCluster;

    bool operator==(const ClusterGridConfig&) const = default;
};

enum class LocalLightKind : std::uint32_t {
    Point = 0,
    Spot = 1,
    EmissiveProxy = 2,
};

struct LocalLight {
    std::uint32_t id = 0;
    LocalLightKind kind = LocalLightKind::Point;
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::vec3 direction{0.0f, -1.0f, 0.0f};
    float radius = 1.0f;
    float inner_cos = 1.0f;
    float outer_cos = 0.0f;
    glm::vec3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;

    bool operator==(const LocalLight&) const = default;
};

struct ClusterAabb {
    glm::vec3 min_corner{0.0f, 0.0f, 0.0f};
    glm::vec3 max_corner{0.0f, 0.0f, 0.0f};

    bool operator==(const ClusterAabb&) const = default;
};

struct ClusterCoord {
    std::uint32_t tile_x = 0;
    std::uint32_t tile_y = 0;
    std::uint32_t slice_z = 0;
    std::uint32_t flat_index = 0;

    bool operator==(const ClusterCoord&) const = default;
};

struct LocalLightBoundingSphere {
    glm::vec3 center{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;

    bool operator==(const LocalLightBoundingSphere&) const = default;
};

struct LocalLightSurface {
    glm::vec3 world_position{0.0f, 0.0f, 0.0f};
    glm::vec3 world_normal{0.0f, 1.0f, 0.0f};
    glm::vec3 albedo{1.0f, 1.0f, 1.0f};

    bool operator==(const LocalLightSurface&) const = default;
};

struct ClusterLightBudgetResult {
    ClusterGridConfig config{};
    std::vector<LocalLight> accepted_lights;
    std::uint32_t rejected_count = 0;
    std::uint32_t dropped_cluster_assignments = 0;
    std::vector<std::string> refusal_reasons;
    std::vector<std::uint32_t> cluster_offsets;
    std::vector<std::uint32_t> cluster_counts;
    std::vector<std::uint32_t> light_indices;

    bool operator==(const ClusterLightBudgetResult&) const = default;
};

// Logarithmic positive view-space depth plane along camera -Z for boundary index
// in [0, config.depth_slices].
float ClusterSliceDepth(const ClusterGridConfig& config, std::uint32_t slice_boundary);

// Exact view-space AABB enclosing the frustum cell (tile_x, tile_y, slice_z).
ClusterAabb ComputeClusterAabb(const ClusterGridConfig& config,
                               const glm::mat4& proj,
                               std::uint32_t tile_x,
                               std::uint32_t tile_y,
                               std::uint32_t slice_z);

// Locate the cluster containing world_position, or std::nullopt when outside
// the frustum or when grid/camera inputs are invalid.
std::optional<ClusterCoord> LocateCluster(const ClusterGridConfig& config,
                                          const glm::mat4& view,
                                          const glm::mat4& proj,
                                          const glm::vec3& world_position);

// Tight bounding sphere enclosing a light's active volume in its coordinate space.
LocalLightBoundingSphere ComputeLightBoundingSphere(const LocalLight& light);

// Exact sphere-vs-AABB intersection (inclusive of tangent boundaries).
bool SphereIntersectsClusterAabb(const glm::vec3& center, float radius, const ClusterAabb& aabb);

// Conservative view-space light-vs-AABB intersection for Point, Spot, and EmissiveProxy.
bool LightIntersectsClusterAabb(const LocalLight& view_space_light, const ClusterAabb& aabb);

// Pure, deterministic, GL-free clustered forward-plus light grid builder.
ClusterLightBudgetResult BuildClusteredLightGrid(const ClusterGridConfig& config,
                                                 const glm::mat4& view,
                                                 const glm::mat4& proj,
                                                 std::span<const LocalLight> input_lights);

// Shared single-light reference evaluation (zero outside radius or outer cone).
glm::vec3 EvaluateSingleLocalLight(const LocalLight& light, const LocalLightSurface& surface);

// CPU reference forward-plus evaluation reading only the lights assigned to
// the surface's cluster.
glm::vec3 EvaluateClusteredLocalLighting(const ClusterLightBudgetResult& grid,
                                         const glm::mat4& view,
                                         const glm::mat4& proj,
                                         const LocalLightSurface& surface);

// Brute-force reference evaluation summing all valid lights in the span.
glm::vec3 EvaluateBruteForceLocalLighting(std::span<const LocalLight> lights,
                                          const LocalLightSurface& surface);

} // namespace Luminumbra::Rendering
