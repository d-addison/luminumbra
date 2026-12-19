#pragma once

#include "luminumbra_common/world/WaterfallSites.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>
#include <tuple>

namespace Luminumbra::Rendering::Falls {

inline constexpr std::size_t limit = 32;
using Site = World::WaterfallSite;
struct Spray {
    std::size_t index;
    glm::vec3 foot;
    float width, drop, live;
};
struct Frame {
    std::array<Spray, limit> selected{};
    std::size_t count = 0;
    std::span<const Spray> spray() const {
        return {selected.data(), count};
    }
};

// Baked indices refer to the immutable, sorted generated site table. Keep
// visibility out of that table and out of the descriptor hash. Zero the same
// frame's factors for every rejected draw, including sub-threshold trickles.
inline Frame Select(std::span<const Site> sites, std::span<float> factors, glm::vec3 camera) {
    if (sites.size() != factors.size())
        throw std::invalid_argument("missing waterfall site");
    Frame frame;
    const auto rank = [&](std::size_t i) {
        const auto p = sites[i].crest;
        const auto v = p - camera;
        return std::tuple{glm::dot(v, v), p.x, p.z, p.y, i};
    };
    for (std::size_t i = 0; i < sites.size(); ++i) {
        const float live = factors[i];
        factors[i] = 0;
        if (!std::isfinite(live) || live < .02f || !std::isfinite(std::get<0>(rank(i))))
            continue;
        auto at = frame.count;
        while (at > 0 && rank(i) < rank(frame.selected[at - 1].index)) {
            if (at < limit)
                frame.selected[at] = frame.selected[at - 1];
            --at;
        }
        if (at == limit)
            continue;
        const auto& site = sites[i];
        frame.selected[at] = {i, site.foot, site.width, site.drop_height, std::min(live, 1.f)};
        frame.count = std::min(frame.count + 1, limit);
    }
    for (const auto& spray : frame.spray())
        factors[spray.index] = spray.live;
    return frame;
}
struct Roar {
    const Site* site = nullptr;
    float live_factor = 0;
};
inline Roar
Nearest(std::span<const Site> sites, std::span<const float> factors, glm::vec3 listener) {
    Roar best;
    float nearest = 400.f * 400.f;
    for (std::size_t i = 0; i < std::min(sites.size(), factors.size()); ++i) {
        const auto delta = sites[i].crest - listener;
        const float distance = glm::dot(delta, delta);
        if (std::isfinite(factors[i]) && factors[i] >= .02f && distance < nearest) {
            nearest = distance;
            best = {&sites[i], std::min(factors[i], 1.f)};
        }
    }
    return best;
}
inline bool Synchronized(const Frame& frame,
                         std::span<const Site> sites,
                         std::span<const float> factors,
                         glm::vec3 listener,
                         Roar actual) {
    if (sites.size() != factors.size() || frame.count > limit)
        return false;
    const auto expected = Nearest(sites, factors, listener);
    if (actual.site != expected.site || actual.live_factor != expected.live_factor)
        return false;
    for (std::size_t i = 0; i < factors.size(); ++i) {
        const auto entries = frame.spray();
        const auto matches = std::ranges::count(entries, i, &Spray::index);
        if (matches != (factors[i] > 0 ? 1 : 0))
            return false;
    }
    return std::ranges::all_of(frame.spray(), [&](const Spray& s) {
        return s.index < factors.size() && s.live == factors[s.index];
    });
}
} // namespace Luminumbra::Rendering::Falls
