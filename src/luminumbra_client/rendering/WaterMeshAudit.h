#pragma once

#include "luminumbra_common/world/Chunk.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {
// Provisional issue #1547 slab audit bounds, pending native capture confirmation.
inline constexpr double kWaterNearVerticalMaxNormalY = 0.2;
inline constexpr double kWaterTiltedMaxNormalY = 0.9;
// Issue #1547 eye-plane tolerance, in world metres.
inline constexpr double kWaterEyePlaneEpsilon = 0.01;
// Issue #1547 verdict bars: no tilted-above-eye or near-vertical triangles.
inline constexpr std::uint64_t kWaterMaxTiltedAboveHorizonTriangles = 0;
inline constexpr std::uint64_t kWaterMaxNearVerticalTriangles = 0;
inline bool WaterNearVertical(double normal_y) {
    return normal_y < kWaterNearVerticalMaxNormalY;
}
inline bool WaterTilted(double normal_y) {
    return normal_y < kWaterTiltedMaxNormalY;
}
struct WaterMeshSummary {
    bool judged = true;
    std::uint64_t triangles = 0;
    std::uint64_t near_vertical_triangles = 0;
    // Partitioned sorted lists: one float per nondegenerate triangle in total,
    // bounded by index count / 3. Each list reserves at most that many floats.
    std::vector<float> horizontal_lowest_y;
    std::vector<float> tilted_lowest_y;
};
struct WaterMeshHorizonFrame {
    std::uint64_t above_horizon_triangles = 0;
    std::uint64_t tilted_above_horizon_triangles = 0;
    std::uint64_t near_vertical_triangles = 0;
    std::uint64_t triangles = 0;
    std::uint64_t unaudited_chunks = 0;
};
inline WaterMeshSummary SummarizeWaterMesh(std::span<const VoxelVertex> vertices,
                                           std::span<const u32> indices,
                                           const glm::vec3& world_origin) {
    WaterMeshSummary result;
    if (indices.size() % 3 != 0 || !std::isfinite(world_origin.y)) {
        result.judged = false;
        return result;
    }
    // Validate before allocation or indexing; scratch never exceeds index count / 3.
    for (const auto index : indices) {
        if (index >= vertices.size()) {
            result.judged = false;
            return result;
        }
        const auto& p = vertices[index].position;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
            !std::isfinite(p.y + world_origin.y)) {
            result.judged = false;
            return result;
        }
    }
    result.horizontal_lowest_y.reserve(indices.size() / 3);
    result.tilted_lowest_y.reserve(indices.size() / 3);
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        const auto a = glm::dvec3(vertices[indices[i]].position);
        const auto b = glm::dvec3(vertices[indices[i + 1]].position);
        const auto c = glm::dvec3(vertices[indices[i + 2]].position);
        const auto normal = glm::cross(b - a, c - a);
        const double area = glm::length(normal);
        if (area == 0.0) {
            continue;
        }
        const double normal_y = std::abs(normal.y) / area;
        const float lowest = static_cast<float>(std::min({a.y, b.y, c.y}) + world_origin.y);
        ++result.triangles;
        if (WaterTilted(normal_y)) {
            result.tilted_lowest_y.push_back(lowest);
        } else {
            result.horizontal_lowest_y.push_back(lowest);
        }
        if (WaterNearVertical(normal_y)) {
            ++result.near_vertical_triangles;
        }
    }
    std::sort(result.horizontal_lowest_y.begin(), result.horizontal_lowest_y.end());
    std::sort(result.tilted_lowest_y.begin(), result.tilted_lowest_y.end());
    return result;
}
inline WaterMeshHorizonFrame CountAboveEye(std::span<const WaterMeshSummary> summaries,
                                           double eye_y) {
    WaterMeshHorizonFrame result;
    for (const auto& summary : summaries) {
        if (!summary.judged || !std::isfinite(eye_y)) {
            ++result.unaudited_chunks;
            continue;
        }
        const auto count = [eye_y](const std::vector<float>& heights) {
            return static_cast<std::uint64_t>(
                heights.end() -
                std::upper_bound(heights.begin(), heights.end(), eye_y + kWaterEyePlaneEpsilon));
        };
        const auto tilted_count = count(summary.tilted_lowest_y);
        result.above_horizon_triangles += count(summary.horizontal_lowest_y) + tilted_count;
        result.tilted_above_horizon_triangles += tilted_count;
        result.near_vertical_triangles += summary.near_vertical_triangles;
        result.triangles += summary.triangles;
    }
    return result;
}
} // namespace Luminumbra::Rendering
