#pragma once

#include <cstdint>
#include <luminumbra/PropStory.h>
#include <stdexcept>

namespace Luminumbra::Rendering {

// Resolved row shared by the static and instanced draw paths.
// Shared materials and authoritative entity data never own sampled values.
struct PropVariation {
    float tint = 0;
    float dirt = 0;
    float edgeWear = 0;

    bool operator==(const PropVariation&) const = default;
};
static_assert(sizeof(PropVariation) == 3 * sizeof(float));

struct PropVariationRanges {
    static constexpr float maxTint = .25f;
    float tint = 0;
    float dirt = 0;
    float edgeWear = 0;

    [[nodiscard]] constexpr PropVariation Sample(std::uint64_t seed) const {
        if (!(tint >= 0 && tint <= maxTint && dirt >= 0 && dirt <= 1 && edgeWear >= 0 &&
              edgeWear <= 1))
            throw std::invalid_argument("Invalid prop variation ranges");
        // Three consecutive SplitMix64 outputs. Use binary32-exact bin midpoints
        // so neither endpoint is sampled. Channel assignment never depends on
        // which other ranges are enabled.
        const auto unit = [seed](std::uint64_t lane) {
            auto bits = seed + lane * 0x9e3779b97f4a7c15ull;
            bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9ull;
            bits = (bits ^ (bits >> 27)) * 0x94d049bb133111ebull;
            bits ^= bits >> 31;
            return static_cast<float>((bits >> 41) * 2 + 1) * 0x1p-24f;
        };
        return {tint == 0 ? 0.f : tint * (unit(1) * 2 - 1),
                dirt == 0 ? 0.f : dirt * unit(2),
                edgeWear == 0 ? 0.f : edgeWear * unit(3)};
    }
};

// Live surface state from the simulation, unlike the authored variation above.
// Zero leaves the material alone. Grime is soot or soil the prop picked up.
struct PropSurfaceState {
    float char_fraction = 0;
    float ember_glow = 0;
    float grime = 0;

    [[nodiscard]] constexpr bool Valid() const {
        const auto unit = [](float value) {
            return value >= 0 && value <= 1;
        };
        return unit(char_fraction) && unit(ember_glow) && unit(grime);
    }
    bool operator==(const PropSurfaceState&) const = default;
};

// Optional client component alongside StaticMeshComponent, also accepted by StaticScene.
struct PropAppearance {
    PropVariationRanges ranges{};
    std::uint64_t seed = 0;
    Props::StoryPlacement story{};
    PropSurfaceState surface{};

    // Cosmetic placements reconstruct initial wear from their stable seed.
    // Leave the default constructor neutral for parts without a story.
    [[nodiscard]] static constexpr PropAppearance
    Cosmetic(PropVariationRanges ranges, std::uint64_t seed, std::uint64_t placement_tick) {
        const auto initial = PropVariationRanges{0, 1, 1}.Sample(seed);
        Props::StoryState base;
        base.age = static_cast<std::uint8_t>(initial.edgeWear * 32.f);
        base.neglect = static_cast<std::uint8_t>(initial.dirt * 32.f);
        base.flags = Props::StoryState::decay;
        return {ranges, seed, {base, placement_tick}, {}};
    }

    [[nodiscard]] constexpr PropVariation Sample() const {
        if (!story.base.Valid()) {
            throw std::invalid_argument("Invalid prop story flags or padding");
        }
        if (!surface.Valid()) {
            throw std::invalid_argument("Prop surface state outside the unit interval");
        }
        return ranges.Sample(seed);
    }
};

} // namespace Luminumbra::Rendering
