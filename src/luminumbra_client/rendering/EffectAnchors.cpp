#include "EffectAnchors.h"

#include <algorithm>
#include <cmath>
#include <tuple>

namespace Luminumbra::Rendering {

void EffectAnchorSet::offer(const EffectAnchor& anchor) {
    if (m_selected) {
        m_anchors.clear();
        m_refused = 0;
        m_selected = false;
    }
    const glm::vec3& p = anchor.position;
    if (anchor.emitter.empty() || !(anchor.strength > 0.0f) || !std::isfinite(anchor.strength) ||
        !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
        return;
    }
    if (m_anchors.size() == kMaxOffers) {
        ++m_refused;
        return;
    }
    m_anchors.push_back(anchor);
}

std::span<const EffectAnchor> EffectAnchorSet::select(const glm::vec3& camera) {
    if (m_selected) { // nothing was offered since the last frame
        m_anchors.clear();
        m_refused = 0;
    }
    m_selected = true;
    const auto distance = [&](const EffectAnchor& anchor) {
        return glm::length(anchor.position - camera);
    };
    std::erase_if(m_anchors, [&](const EffectAnchor& a) { return !(distance(a) <= kReachM); });
    // Quarter-metre steps: equal distances stay ties under rounding noise.
    const auto rank = [&](const EffectAnchor& a) {
        return std::tuple(a.source, std::lround(distance(a) * 4.0f), a.parent, a.index);
    };
    std::ranges::stable_sort(m_anchors, {}, rank);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < m_anchors.size(); ++i) {
        const auto end = m_anchors.begin() + static_cast<std::ptrdiff_t>(kept);
        if (std::none_of(m_anchors.begin(), end, [&](const EffectAnchor& a) {
                return a.same_place(m_anchors[i]);
            })) {
            if (kept != i) {
                m_anchors[kept] = std::move(m_anchors[i]);
            }
            ++kept;
        }
    }
    m_anchors.resize(kept);
    return m_anchors;
}

} // namespace Luminumbra::Rendering
