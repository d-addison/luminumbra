#pragma once

#include "../../../include/luminumbra/core/Types.h"
#include "../world/WaterfallSites.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <span>
#include <vector>

namespace Luminumbra::Systems {

// A generated river fall has one receiving pool. The finite-volume solver can
// have a full column of moving water on a bank or against the sea. Reconstruct
// the supported free surface separately from that inventory. This is a pure
// world-space query, including for samples from another chunk's border.
class WaterCascade {
public:
    WaterCascade(std::span<const World::WaterfallSite> sites, glm::vec2 lower, glm::vec2 upper) {
        for (const auto& site : sites) {
            const glm::vec2 crest(site.crest.x, site.crest.z);
            const auto delta = crest - glm::clamp(crest, lower, upper);
            if (!site.lake_outlet && site.run_length > 0.0f && site.drop_height > 0.0f &&
                glm::dot(delta, delta) < kRadius * kRadius) {
                m_sites.push_back(&site);
            }
        }
    }

    [[nodiscard]] bool empty() const {
        return m_sites.empty();
    }

    // Work only on transient samples. A missing depth in a legacy neighbour
    // is encoded with the maximum integer and provides no bed evidence.
    void project(glm::vec2 centre, float& level, std::int32_t& depth_mm, float pitch) const {
        if (depth_mm <= 0 || depth_mm == std::numeric_limits<std::int32_t>::max() ||
            !std::isfinite(level)) {
            return;
        }
        const float bed = level - static_cast<float>(depth_mm) * 0.001f;
        level = surface(centre, bed, level);
        // Keep the last partially submerged cell so the spill intersects the
        // bank within a quad. Stopping at the first dry centre leaves a row
        // of open, stair-stepped half cells. Only originally wet cells can
        // participate, and the depth threshold still applies to their source.
        if (level < bed - pitch) {
            depth_mm = 0;
        }
    }

    [[nodiscard]] float surface(glm::vec2 position, float bed, float level) const {
        float supported = level;
        for (const auto* site : m_sites) {
            const auto offset = position - glm::vec2(site->crest.x, site->crest.z);
            const float distance = glm::length(offset);
            if (distance >= kRadius) {
                continue;
            }
            // Descend from lip to pool across the width of the channel. Beyond
            // its banks the spill drops one metre per metre toward pool level.
            const auto flow = site->flow_dir;
            const float along = glm::dot(offset, flow);
            const float across = std::abs(glm::dot(offset, glm::vec2(-flow.y, flow.x)));
            const float bank = std::max(0.0f, across - 0.5f * site->width);
            const float grade = site->drop_height / site->run_length;
            const float spill = std::max(site->foot.y, site->crest.y - grade * along - bank);

            // At a river mouth taper the outflow to half a metre at the
            // shoreline. One metre of bed rise admits one more metre of depth.
            const float outlet = SEA_LEVEL + 0.5f + 2.0f * std::max(0.0f, bed - SEA_LEVEL);
            const float ceiling = std::min(spill, outlet);
            // Include the landing beyond the surveyed run. Blend back to
            // live water over the last survey interval before the next lip.
            const float weight = std::min(1.0f, (kRadius - distance) / kFade);
            supported = std::min(supported, level + weight * (ceiling - level));
        }
        return supported;
    }

private:
    static constexpr float kRadius = World::WaterfallDetectParams{}.cluster_radius;
    static constexpr float kFade = World::WaterfallDetectParams{}.lattice_step;
    static_assert(kFade > 0.0f && kFade < kRadius);
    std::vector<const World::WaterfallSite*> m_sites;
};

} // namespace Luminumbra::Systems
