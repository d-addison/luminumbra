#pragma once

#include "rendering/GeneratedTrees.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <vector>

namespace Luminumbra::Client::App {

// A tapered card that measures how far a lobe's leaves reach. Inputs are a finite
// centre, unit outward normal and positive half extents from the palette lobe.
inline std::array<glm::vec3, 4> BuildBushLeafCard(const glm::vec3& center,
                                                  const glm::vec3& normal,
                                                  float half_width,
                                                  float half_height) {
    const glm::vec3 reference = std::abs(normal.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
    // Vary the blade angle across the lobe and taper toward the tip.
    const glm::vec3 tangent = glm::normalize(glm::cross(reference, normal));
    const float angle = 0.7f * normal.x + 0.45f * normal.y;
    const glm::vec3 blade =
        std::cos(angle) * tangent + std::sin(angle) * glm::cross(normal, tangent);
    const glm::vec3 right = blade * half_width;
    const glm::vec3 base = glm::cross(normal, blade) * half_height;
    const glm::vec3 tip = base * 0.35f;
    return {
        center - right - base, center + right - tip, center + right + tip, center - right + base};
}

// The lobes of one palette bush and the box around them. Scatter keeps landmarks clear by
// this height and every saved view was placed with it, so new leaves must fit the same box.
struct BushShape {
    std::vector<Rendering::BushLobe> lobes;
    glm::vec3 lo{1.0e9f};
    glm::vec3 hi{-1.0e9f};
};

inline constexpr int kBushPaletteSize = 6;

inline BushShape BuildBushShape(int p) {
    constexpr float t = 1.6180339887f;
    constexpr auto ico = std::to_array<glm::vec3>({{-1, t, 0},
                                                   {1, t, 0},
                                                   {-1, -t, 0},
                                                   {1, -t, 0},
                                                   {0, -1, t},
                                                   {0, 1, t},
                                                   {0, -1, -t},
                                                   {0, 1, -t},
                                                   {t, 0, -1},
                                                   {t, 0, 1},
                                                   {-t, 0, -1},
                                                   {-t, 0, 1}});
    // Unsigned only: a signed product overflows, and optimized builds miscompile that.
    const auto h01 = [](int a, int b) {
        const std::uint32_t ua =
            static_cast<std::uint32_t>(static_cast<std::int64_t>(a)) * 73856093u;
        const std::uint32_t ub =
            static_cast<std::uint32_t>(static_cast<std::int64_t>(b)) * 19349663u;
        std::uint64_t z = static_cast<std::uint64_t>(ua ^ ub) + 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z = z ^ (z >> 31);
        return static_cast<float>(static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0));
    };
    BushShape shape;
    const int lobes = 2 + static_cast<int>(h01(p, 41) * 2.0f); // 2..3
    for (int l = 0; l < lobes; ++l) {
        // Low and spread out, so the cluster reads as a mound.
        const glm::vec3 centre((h01(p * 7 + l, 11) - 0.5f) * 0.9f,
                               0.18f + 0.30f * h01(p * 7 + l, 12),
                               (h01(p * 7 + l, 13) - 0.5f) * 0.9f);
        // Wider than tall, so it sits like a shrub, not a ball.
        const glm::vec3 scale(0.40f + 0.30f * h01(p * 7 + l, 14),
                              0.26f + 0.22f * h01(p * 7 + l, 15),
                              0.40f + 0.30f * h01(p * 7 + l, 16));
        shape.lobes.push_back({centre, scale});
        for (int i = 0; i < 12; ++i) {
            const glm::vec3 normal = glm::normalize(ico[static_cast<std::size_t>(i)]);
            const float radius = 0.78f + 0.42f * h01((p * 7 + l) * 13 + i, 7);
            const glm::vec3 center = centre + normal * radius * scale * 0.7f;
            for (const auto& position : BuildBushLeafCard(center, normal, 0.24f, 0.18f)) {
                shape.lo = glm::min(shape.lo, position);
                shape.hi = glm::max(shape.hi, position);
            }
        }
    }
    return shape;
}

} // namespace Luminumbra::Client::App
