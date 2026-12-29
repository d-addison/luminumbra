#pragma once

#include "SurfaceDetail.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::SurfaceStateModel {

// Tileable close-up relief for cloth, wood, leather and stone, generated once
// at load. U runs along the wood fibres, like the authored plank strips.
inline constexpr int kGrainSide = 256;

namespace GrainDetail {
[[nodiscard]] inline float Hash(int x, int y, unsigned seed) {
    auto bits = static_cast<std::uint32_t>(x) * 0x8da6b343u ^
                static_cast<std::uint32_t>(y) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    bits = (bits ^ (bits >> 15)) * 0x2c1b3c6du;
    bits = (bits ^ (bits >> 12)) * 0x297a2d39u;
    return static_cast<float>((bits ^ (bits >> 15)) & 0xffffffu) / 16777215.f;
}

[[nodiscard]] inline int Wrap(int value, int period) {
    return (value % period + period) % period;
}

// Value noise that repeats after `px` by `py` cells.
[[nodiscard]] inline float Noise(float u, float v, int px, int py, unsigned seed) {
    const float x = u * static_cast<float>(px), y = v * static_cast<float>(py);
    const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
    const float fx = Smooth(x - std::floor(x)), fy = Smooth(y - std::floor(y));
    const auto at = [&](int dx, int dy) {
        return Hash(Wrap(ix + dx, px), Wrap(iy + dy, py), seed);
    };
    return std::lerp(std::lerp(at(0, 0), at(1, 0), fx), std::lerp(at(0, 1), at(1, 1), fx), fy);
}

// Distance from the nearest border between `cells` by `cells` random blobs.
[[nodiscard]] inline float Crease(float u, float v, int cells, unsigned seed) {
    const float x = u * static_cast<float>(cells), y = v * static_cast<float>(cells);
    const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
    float first = 8, second = 8;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int cx = Wrap(ix + dx, cells), cy = Wrap(iy + dy, cells);
            const float px = static_cast<float>(ix + dx) + .15f + .7f * Hash(cx, cy, seed) - x;
            const float py = static_cast<float>(iy + dy) + .15f + .7f * Hash(cx, cy, seed + 1) - y;
            const float distance = std::hypot(px, py);
            second = std::min(second, std::max(first, distance));
            first = std::min(first, distance);
        }
    }
    return second - first;
}

[[nodiscard]] inline float Height(Grain grain, float u, float v) {
    switch (grain) {
        case Grain::ClothWeave: {
            // Plain weave: threads alternate over and under their neighbours.
            constexpr int threads = 16;
            const float x = u * threads, y = v * threads;
            const auto round_thread = [](float at) {
                const float offset = 2.f * (at - std::floor(at)) - 1.f;
                return std::sqrt(std::max(0.f, 1.f - .85f * offset * offset));
            };
            const float lift = .5f * std::sin(std::numbers::pi_v<float> * x) *
                               std::sin(std::numbers::pi_v<float> * y);
            const float side = (static_cast<int>(x) + static_cast<int>(y)) % 2 == 0 ? 1.f : -1.f;
            const float warp = round_thread(x) * (.6f + .8f * side * std::abs(lift));
            const float weft = round_thread(y) * (.6f - .8f * side * std::abs(lift));
            return std::max(warp, weft) * (.85f + .15f * Noise(u, v, 64, 64, 11));
        }
        case Grain::WoodGrain: {
            const float drift = .04f * (Noise(u, v, 3, 2, 21) - .5f);
            const float fibre =
                .6f * Noise(u, v + drift, 4, 40, 22) + .4f * Noise(u, v + drift, 9, 110, 23);
            const float pore = Unit(4.f * (Noise(u, v + drift, 14, 90, 24) - .72f));
            return fibre * (1.f - .7f * pore);
        }
        case Grain::LeatherGrain:
            return Unit(3.2f * Crease(u, v, 22, 31)) * (.75f + .25f * Noise(u, v, 40, 40, 33)) +
                   .25f * Noise(u, v, 5, 5, 34);
        case Grain::StoneGrain: {
            const float body = .35f * Noise(u, v, 6, 6, 41) + .35f * Noise(u, v, 17, 17, 42) +
                               .3f * Noise(u, v, 47, 47, 43);
            const float pit = Unit(5.f * (Noise(u, v, 31, 31, 44) - .74f));
            return body * (1.f - .6f * pit);
        }
        case Grain::None:
            break;
    }
    return 0;
}
} // namespace GrainDetail

// RGBA8 texels of one layer, laid out as documented on GrainDescriptor.
[[nodiscard]] inline std::vector<std::uint8_t> GrainTile(Grain grain) {
    constexpr auto count = static_cast<std::size_t>(kGrainSide) * kGrainSide;
    std::vector<float> height(count);
    const auto at = [](int x, int y) {
        return static_cast<std::size_t>(GrainDetail::Wrap(y, kGrainSide)) * kGrainSide +
               static_cast<std::size_t>(GrainDetail::Wrap(x, kGrainSide));
    };
    for (int y = 0; y < kGrainSide; ++y)
        for (int x = 0; x < kGrainSide; ++x)
            height[at(x, y)] = GrainDetail::Height(grain,
                                                   (static_cast<float>(x) + .5f) / kGrainSide,
                                                   (static_cast<float>(y) + .5f) / kGrainSide);
    const auto [low, high] = std::minmax_element(height.begin(), height.end());
    const float base = *low, range = std::max(1e-6f, *high - *low);
    double total = 0;
    for (auto& value : height) {
        value = (value - base) / range;
        total += value;
    }
    const float mean = static_cast<float>(total / static_cast<double>(count));
    std::vector<std::array<float, 2>> slopes(count);
    std::vector<float> steepness;
    steepness.reserve(count);
    for (int y = 0; y < kGrainSide; ++y) {
        for (int x = 0; x < kGrainSide; ++x) {
            const float du = height[at(x - 1, y)] - height[at(x + 1, y)];
            const float dv = height[at(x, y - 1)] - height[at(x, y + 1)];
            slopes[at(x, y)] = {du, dv};
            steepness.push_back(std::hypot(du, dv));
        }
    }
    // Scale by a high percentile, so one sharp edge does not flatten the rest.
    const auto high_slope = steepness.begin() + static_cast<std::ptrdiff_t>(count * 98 / 100);
    std::nth_element(steepness.begin(), high_slope, steepness.end());
    const float gain = 1.f / std::max(1e-6f, *high_slope);
    const auto unorm = [](float value) {
        return static_cast<std::uint8_t>(std::lround(255.f * Unit(value)));
    };
    std::vector<std::uint8_t> texels;
    texels.reserve(count * 4);
    for (std::size_t i = 0; i < count; ++i) {
        const float length = std::max(1.f, gain * std::hypot(slopes[i][0], slopes[i][1]));
        texels.push_back(unorm(.5f + .5f * gain * slopes[i][0] / length));
        texels.push_back(unorm(.5f + .5f * gain * slopes[i][1] / length));
        texels.push_back(unorm(.5f + .5f * (mean - height[i]))); // hollows are rougher
        texels.push_back(unorm(height[i]));
    }
    return texels;
}

// Close-up relief guessed from the words of a material's id. Only for content
// that does not author its grain: see GrainOf in static_scene/StaticGrain.h.
[[nodiscard]] inline Grain GrainFor(std::string_view material_id) {
    constexpr auto words = std::to_array<std::pair<std::string_view, Grain>>({
        {"cloth", Grain::ClothWeave},     {"linen", Grain::ClothWeave},
        {"wool", Grain::ClothWeave},      {"canvas", Grain::ClothWeave},
        {"fabric", Grain::ClothWeave},    {"sailcloth", Grain::ClothWeave},
        {"wood", Grain::WoodGrain},       {"oak", Grain::WoodGrain},
        {"pine", Grain::WoodGrain},       {"timber", Grain::WoodGrain},
        {"plank", Grain::WoodGrain},      {"planks", Grain::WoodGrain},
        {"leather", Grain::LeatherGrain}, {"hide", Grain::LeatherGrain},
        {"stone", Grain::StoneGrain},     {"granite", Grain::StoneGrain},
        {"limestone", Grain::StoneGrain}, {"sandstone", Grain::StoneGrain},
        {"slate", Grain::StoneGrain},     {"rock", Grain::StoneGrain},
    });
    // The last word wins: "wood_stone_inlay" and "stone" are both stone.
    Grain result = Grain::None;
    while (!material_id.empty()) {
        const auto end = material_id.find_first_of("_-. ");
        const auto word = material_id.substr(0, end);
        for (const auto& [name, grain] : words)
            if (word == name)
                result = grain;
        if (end == std::string_view::npos)
            break;
        material_id.remove_prefix(end + 1);
    }
    return result;
}

// Parallax depth as a share of the tile, and the steps that resolve it.
[[nodiscard]] inline DetailRequest GrainRequest(Grain grain) {
    switch (grain) {
        case Grain::ClothWeave:
            return {grain, 1, 8, .012f};
        case Grain::WoodGrain:
            return {grain, 1, 8, .008f};
        case Grain::LeatherGrain:
            return {grain, 1, 8, .012f};
        case Grain::StoneGrain:
            return {grain, 1, 16, .03f};
        case Grain::None:
            break;
    }
    return {};
}
} // namespace Luminumbra::Rendering::SurfaceStateModel
