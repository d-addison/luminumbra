#pragma once

#include "ShadowMap.h"
#include "luminumbra_common/authoring/StaticPropLod.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <numeric>

namespace Luminumbra::Rendering {

inline constexpr std::uint64_t kMaxTrianglesPerVisibleInstance = 800;

// One view and pass. A merged draw replaces its members with one visible instance.
// Keep only integer sums so batching and traversal order cannot affect the verdict.
struct ModelDetailStats {
    std::array<std::uint64_t, Authoring::kStaticPropLodCount> lod_histogram{};
    std::uint64_t merged_proxies = 0;
    std::uint64_t submitted_triangles = 0;

    void submit(int level, std::uint64_t triangles, std::uint64_t instances = 1) {
        lod_histogram.at(static_cast<std::size_t>(level)) += instances;
        submitted_triangles += triangles * instances;
    }

    void merge(const ModelDetailStats& other) {
        for (std::size_t i = 0; i < lod_histogram.size(); ++i)
            lod_histogram[i] += other.lod_histogram[i];
        merged_proxies += other.merged_proxies;
        submitted_triangles += other.submitted_triangles;
    }

    std::uint64_t visible_instances() const {
        return std::accumulate(lod_histogram.begin(), lod_histogram.end(), merged_proxies);
    }

    double triangles_per_visible_instance() const {
        const auto count = visible_instances();
        return count ? static_cast<double>(submitted_triangles) / static_cast<double>(count) : 0;
    }

    bool over_budget() const {
        return submitted_triangles > kMaxTrianglesPerVisibleInstance * visible_instances();
    }

    bool operator==(const ModelDetailStats&) const = default;
};

struct ModelDetailFrame {
    ModelDetailStats gbuffer;
    ModelDetailStats glass;
    std::array<ModelDetailStats, ShadowMap::CASCADE_COUNT> shadow_cascades{};
};

} // namespace Luminumbra::Rendering
