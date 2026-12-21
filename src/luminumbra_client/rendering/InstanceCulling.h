#pragma once

#include "GBufferInstanceData.h"
#include "HizPyramidReference.h"
#include "InstanceSubmissionStats.h"
#include "MeshLod.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

// std430 records shared with instance_cull.comp. The same upload supplies the
// divisor-one attributes, so baseInstance always addresses the original surface.
struct CullInstance {
    glm::mat4 model{1.f};
    StaticInstanceSurface surface{};
    float scale = 1;
    u32 group = 0;
    u32 slot = 0; // stable cache index, independent of spatial query ordering
    u32 reserved = 0;
};
static_assert(sizeof(CullInstance) == 112 && offsetof(CullInstance, scale) == 96);

struct CullLevel {
    glm::vec4 sphere{};
    float deviation = 0;
    float wind = 0;
    u32 indices = 0;
    u32 bin = 0;
};
struct CullGroup {
    std::array<CullLevel, kStaticPropLodCount> levels{};
    float radius = 0; // origin-centred enclosure of all levels before scale
    float wind = 0;
    u32 hero = 0;
    u32 reserved = 0;
};
static_assert(sizeof(CullLevel) == 32 && sizeof(CullGroup) == 176);

struct CullBin {
    u32 first = 0;
    u32 capacity = 0;
};
static_assert(sizeof(CullBin) == 8 && sizeof(CullCounters) == 16);

// Both backends require one writer per history slot and enough room for
// every member of a family to choose the same mesh. Count aliased levels once.
class CullLayout {
public:
    std::size_t command_count(std::span<const CullInstance> items,
                              std::span<const CullGroup> groups,
                              std::span<const CullBin> bins,
                              std::size_t slots) {
        if (items.empty() || items.size() > kStaticInstanceCapacity || groups.empty() ||
            groups.size() > items.size() || bins.empty() ||
            bins.size() > groups.size() * kStaticPropLodCount || items.size() > slots)
            return 0;
        seen.assign(slots, false);
        sizes.assign(groups.size(), 0);
        required.assign(bins.size(), 0);
        for (const auto& item : items) {
            if (item.group >= groups.size() || item.slot >= slots || seen[item.slot])
                return 0;
            seen[item.slot] = true;
            ++sizes[item.group];
        }
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const auto& levels = groups[i].levels;
            for (auto it = levels.begin(); it != levels.end(); ++it) {
                if (!it->indices || it->bin >= bins.size())
                    return 0;
                if (std::ranges::find(levels.begin(), it, it->bin, &CullLevel::bin) == it)
                    required[it->bin] += sizes[i];
            }
        }
        std::size_t total = 0;
        for (std::size_t i = 0; i < bins.size(); ++i) {
            const auto& bin = bins[i];
            if (bin.first != total || !bin.capacity || bin.capacity > items.size() ||
                bin.capacity < required[i])
                return 0;
            total += bin.capacity;
            if (total > items.size() * kStaticPropLodCount)
                return 0;
        }
        return total;
    }

private:
    std::vector<bool> seen;
    std::vector<u32> sizes, required;
};

struct CullView {
    std::array<glm::vec4, 6> planes{};
    glm::mat4 previous{1.f};
    glm::mat4 current{1.f};
    glm::vec3 camera{};
    float focal = 0;
    float bias = 1;
    u32 coarse_heroes = 0;
    u32 count = 0;
    u32 use_hiz = 0;
};
static_assert(sizeof(CullView) == 256);

// Project the enclosing box. A near-plane crossing or an incomplete screen
// footprint cannot prove occlusion. The chosen mip spans at most 2x2 texels.
inline bool InstanceOccluded(const Hiz::Pyramid& depth,
                             const glm::mat4& projection,
                             glm::vec3 center,
                             float radius) {
    if (depth.levels.empty())
        return false;
    glm::vec2 lo(1), hi(-1);
    float nearest = 0;
    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec3 sign(corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1);
        const auto clip = projection * glm::vec4(center + sign * radius, 1.f);
        if (!(clip.w > 0 && clip.z >= 0 && clip.z < clip.w))
            return false;
        const auto xy = glm::vec2(clip) / clip.w;
        if (!glm::all(glm::lessThanEqual(glm::abs(xy), glm::vec2(1))))
            return false;
        lo = glm::min(lo, xy);
        hi = glm::max(hi, xy);
        nearest = std::max(nearest, clip.z / clip.w);
    }
    const auto extent = depth.extents.front();
    const glm::vec2 size(extent.width, extent.height);
    auto first = glm::uvec2((lo * .5f + .5f) * size);
    auto last = glm::uvec2((hi * .5f + .5f) * size);
    std::size_t level = 0;
    while (level + 1 < depth.levels.size() &&
           (last.x - first.x > 1 || last.y - first.y > 1)) {
        first >>= 1u;
        last >>= 1u;
        ++level;
    }
    const auto mip = depth.extents[level];
    for (auto y = first.y; y <= last.y; ++y) {
        for (auto x = first.x; x <= last.x; ++x) {
            const auto i = Hiz::TexelIndex(
                std::min(x, mip.width - 1), std::min(y, mip.height - 1), mip.width);
            if (!(nearest + .00001f < depth.levels[level][i]))
                return false;
        }
    }
    return true;
}

// CPU reference uses the shipping selector, including legacy rows and the
// unshifted history for placed heroes. A negative draw level means culled.
inline LodChoice CullInstanceCpu(const CullView& view,
                                 const CullGroup& group,
                                 const CullInstance& item,
                                 int previous,
                                 CullCounters& counters,
                                 const Hiz::Pyramid* prior = nullptr,
                                 const Hiz::Pyramid* current = nullptr) {
    const auto outside = [&](glm::vec3 center, float radius) {
        for (const auto& plane : view.planes) {
            if (glm::dot(plane, glm::vec4(center, 1)) < -radius)
                return true;
        }
        return false;
    };
    const auto position = glm::vec3(item.model[3]);
    const auto radius = group.radius * item.scale + group.wind;
    if (outside(position, radius)) {
        ++counters.frustum;
        return {-1, previous};
    }
    if (view.use_hiz && prior && current) {
        ++counters.tested;
        if (InstanceOccluded(*prior, view.previous, position, radius) &&
            InstanceOccluded(*current, view.current, position, radius)) {
            ++counters.occluded;
            return {-1, previous};
        }
    }
    const float distance = glm::length(position - view.camera);
    std::array<float, kStaticPropLodCount> deviations{};
    for (std::size_t i = 0; i < deviations.size(); ++i)
        deviations[i] = group.levels[i].deviation;
    const LodView lod{view.focal, {view.bias, view.coarse_heroes != 0, false}};
    auto choice = SelectMeshLod(lod,
                                distance,
                                item.scale,
                                deviations,
                                SelectStaticPropLod(distance),
                                previous,
                                false,
                                group.hero != 0);
    const auto& level = group.levels[static_cast<std::size_t>(choice.level)];
    const auto center = glm::vec3(item.model * glm::vec4(glm::vec3(level.sphere), 1));
    if (outside(center, level.sphere.w * item.scale + level.wind)) {
        ++counters.frustum;
        choice.level = -1;
    } else {
        ++counters.visible;
    }
    return choice;
}

} // namespace Luminumbra::Rendering
