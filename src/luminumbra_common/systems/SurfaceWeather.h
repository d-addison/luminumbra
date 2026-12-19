#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Systems {

// Cosmetic history only. Inputs are normalized, with snow excluded from rain.
struct SurfaceClimate {
    float rain = 0;
    float temperature = 0;
    float wind = 0;
    float sun = 0;
};

struct SurfaceHistory {
    float film = 0;
    float pores = 0;
    float dust = 0;
    float moss = 0;
    bool operator==(const SurfaceHistory&) const = default;

    void Step(SurfaceClimate climate) {
        constexpr float dt = 1.0f / 30.0f;
        const auto unit = [](float value) {
            return std::clamp(value, 0.0f, 1.0f);
        };
        const float rain = unit(climate.rain);
        const float evaporation = (1 - rain) * (0.5f + 0.5f * unit(climate.temperature) +
                                                0.75f * unit(climate.wind) + unit(climate.sun));
        film = unit(film + dt * (rain * .25f - evaporation * .04f));
        pores = unit(pores + dt * (rain * .10f - evaporation * .008f));
        const float dry = 1 - std::max(film, pores);
        dust = unit(dust + dt * (dry * (1 - rain) / 180 - rain / 3));
        moss = unit(moss + dt * (pores / 480 - dry / 300));
    }
};

// Four samples per axis fit in one shader matrix per channel. Histories follow
// world coordinates when the anchor crosses a boundary, including below zero.
struct SurfaceWeather {
    static constexpr float spacing = 48.0f;
    static constexpr int side = 4;
    SurfaceHistory global;
    std::array<SurfaceHistory, side * side> regions{};
    float originX = 0;
    float originZ = 0;
    std::uint64_t tick = 0;
    bool operator==(const SurfaceWeather&) const = default;

    template<class Sample>
    void Advance(std::uint64_t next, float x, float z, const Sample& sample) {
        if (next < tick)
            *this = {};
        if (tick == next)
            return;
        const auto origin = [](float coord) {
            return (std::floor(coord / spacing) - 1.5f) * spacing;
        };
        const float left = origin(x);
        const float top = origin(z);
        if (!tick || left != originX || top != originZ) {
            const auto previous = regions;
            const auto shift = [](float distance) {
                return static_cast<int>(std::clamp(distance / spacing, -4.0f, 4.0f));
            };
            const int dx = shift(left - originX);
            const int dz = shift(top - originZ);
            for (int row = 0; row < side; ++row) {
                for (int col = 0; col < side; ++col) {
                    const int a = col + dx;
                    const int b = row + dz;
                    regions[static_cast<std::size_t>(row * side + col)] =
                        tick && a >= 0 && a < side && b >= 0 && b < side
                            ? previous[static_cast<std::size_t>(b * side + a)]
                            : global;
                }
            }
            originX = left;
            originZ = top;
        }
        tick = next;
        global.Step(sample(x, z));
        for (std::size_t i = 0; i < regions.size(); ++i) {
            regions[i].Step(sample(left + spacing * static_cast<float>(i % side),
                                   top + spacing * static_cast<float>(i / side)));
        }
    }
};
} // namespace Luminumbra::Systems
