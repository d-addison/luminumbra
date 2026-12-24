#pragma once

#include "StaticPropSpatialIndex.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// The square ground tile that owns a prop. Streamed scatter arrives and leaves
// by tile, so a change rebuilds the bounds of its own tiles and no others.
using StaticPropRegionKey = std::pair<int, int>;
inline constexpr float kStaticPropRegionSize = 128.0f;

inline StaticPropRegionKey StaticPropRegionOf(float x, float z) {
    constexpr int kUnbounded = std::numeric_limits<int>::min();
    const double column = std::floor(double{x} / kStaticPropRegionSize);
    const double row = std::floor(double{z} / kStaticPropRegionSize);
    constexpr double kLimit = 1.0e9;
    if (!(std::abs(column) < kLimit) || !(std::abs(row) < kLimit))
        return {kUnbounded, kUnbounded};
    return {static_cast<int>(column), static_cast<int>(row)};
}

// One StaticPropSpatialIndex per occupied region over stable prop slots. A query
// returns, in ascending order, every slot that can draw and possibly a few that
// cannot, as one index over all props would. The draw list is the same either way.
class StaticPropRegionIndex {
public:
    using Work = StaticPropSpatialIndex::Work;

    void Clear() {
        m_regions.clear();
        m_candidates.clear();
        m_dirty = false;
    }
    void Insert(StaticPropRegionKey key, std::size_t slot) {
        auto& region = m_regions[key];
        region.dirty = true;
        m_dirty = true;
        region.slots.push_back(slot);
    }
    void Remove(StaticPropRegionKey key, std::size_t slot) {
        const auto found = m_regions.find(key);
        if (found == m_regions.end())
            return;
        auto& slots = found->second.slots;
        const auto entry = std::find(slots.begin(), slots.end(), slot);
        if (entry == slots.end())
            return;
        *entry = slots.back();
        slots.pop_back();
        if (slots.empty()) {
            m_regions.erase(found);
            return;
        }
        found->second.dirty = true;
        m_dirty = true;
    }
    // Slots of one region in no particular order; empty when nothing stands there.
    const std::vector<std::size_t>& Slots(StaticPropRegionKey key) const {
        static const std::vector<std::size_t> kNone;
        const auto found = m_regions.find(key);
        return found == m_regions.end() ? kNone : found->second.slots;
    }
    void InvalidateAll() {
        for (auto& [key, region] : m_regions)
            region.dirty = true;
        m_dirty = !m_regions.empty();
    }
    bool dirty() const {
        return m_dirty;
    }
    // `build` maps a region's slots to an index whose items keep the slot order.
    // Returns the regions rebuilt. A throw leaves the remaining regions dirty.
    template<class Build>
    std::size_t RebuildDirty(Build&& build) {
        std::size_t rebuilt = 0;
        if (!m_dirty)
            return rebuilt;
        for (auto& [key, region] : m_regions) {
            if (!region.dirty)
                continue;
            region.index = build(region.slots);
            region.dirty = false;
            ++rebuilt;
        }
        m_dirty = false;
        return rebuilt;
    }
    const std::vector<std::size_t>& Query(const std::array<float, 3>& camera,
                                          const std::array<std::array<float, 4>, 6>& planes,
                                          bool impostors) {
        m_work = {};
        m_candidates.clear();
        for (auto& [key, region] : m_regions) {
            for (const auto item : region.index.Collect(camera, planes, impostors))
                m_candidates.push_back(region.slots[item]);
            m_work.cells += region.index.work().cells;
        }
        SortPropIndices(m_candidates, m_sortScratch);
        m_work.instances = m_candidates.size();
        return m_candidates;
    }
    const Work& work() const {
        return m_work;
    }

private:
    struct Region {
        std::vector<std::size_t> slots;
        StaticPropSpatialIndex index;
        bool dirty = true;
    };
    std::map<StaticPropRegionKey, Region> m_regions;
    std::vector<std::size_t> m_candidates, m_sortScratch;
    Work m_work{};
    bool m_dirty = false;
};

} // namespace Luminumbra::Rendering
