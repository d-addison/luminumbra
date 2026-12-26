#pragma once

#include "TreeLod.h"
#include "luminumbra_common/core/GraphicsPresets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace Luminumbra::Rendering {

// A larger bias spends more pixels of error, bringing every transition closer.
// Keep the tier substitution separate so it never feeds back into hysteresis.
struct LodPolicy {
    float bias = 1.f;
    bool coarsePlacedHeroes = false;
    bool coarseHeldHeroes = false;

    static constexpr LodPolicy ForPreset(luminumbra::core::GraphicsPreset preset) {
        using luminumbra::core::GraphicsPreset;
        if (preset == GraphicsPreset::Low) {
            return {1.3f, true, true};
        }
        if (preset == GraphicsPreset::Ultra) {
            return {0.8f, false, false};
        }
        return {};
    }

    float distance(float metres) const {
        return metres / bias;
    }
};

struct LodView {
    float focalPixels = 0;
    LodPolicy policy{};
    bool aimingDownSights = false;

    // The live perspective matrix already contains cot(fov_y / 2), including
    // optical zoom. Use output pixels even when the G-buffer is downscaled.
    static LodView
    FromProjection(float height, float projectionY, LodPolicy policy = {}, bool aiming = false) {
        return {height * 0.5f * projectionY, policy, aiming};
    }

    float switch_distance(float deviation, float allowedPixels) const {
        return policy.distance(deviation * focalPixels / allowedPixels);
    }
};

struct MeshLodChain {
    std::array<float, kStaticPropLodCount> deviation{};
    bool held = false;
    bool hero = false;
};

inline constexpr int LodPixelLimit(bool held, bool hero) {
    return held || hero ? 1 : 2;
}

// Bushes stand by the thousand, so their budget is set in metres and not in pixels. A bush of
// size 1 takes its next mesh at these distances, one twice as big at twice as far.
inline constexpr std::array<float, 3> kBushLodDistance{20.f, 50.f, 150.f};

// The chain that makes SelectMeshLod() switch there at any resolution and zoom. The quality
// setting and the hysteresis still apply. The last mesh stays for the farthest level.
inline MeshLodChain BushLodChain(const LodView& view) {
    MeshLodChain chain;
    if (view.focalPixels > 0 && std::isfinite(view.focalPixels))
        for (std::size_t i = 0; i < kBushLodDistance.size(); ++i)
            chain.deviation[i + 1] = kBushLodDistance[i] *
                                     static_cast<float>(LodPixelLimit(false, false)) /
                                     view.focalPixels;
    return chain;
}

struct LodChoice {
    int level;
    int history; // Unshifted level, or -1 before the first measured selection.
};

// Each error is relative to LOD0. Evaluate coarsest first so teleports and
// zoom changes can cross multiple bands in one frame. Missing rows retain
// their original inclusive distance test, including gaps in a measured chain.
inline LodChoice SelectMeshLod(const LodView& view,
                               float distance,
                               float scale,
                               std::span<const float> deviation,
                               int legacy,
                               int previous,
                               bool held = false,
                               bool hero = false,
                               float band = 0.1f) {
    // ADS and tier substitution affect the draw only. Keep the measured band
    // intact so lowering the sight resumes ordinary zoom and hysteresis.
    const auto draw = [&](int level, int history) -> LodChoice {
        if (held && view.aimingDownSights) {
            return {0, history};
        }
        if (held && hero && view.policy.coarseHeldHeroes && level == 0 && deviation.size() > 1) {
            return {1, history};
        }
        return {level, history};
    };
    if (!(view.focalPixels > 0) || !std::isfinite(view.focalPixels) || deviation.size() < 2) {
        return draw(legacy, -1);
    }

    const int last = static_cast<int>(deviation.size()) - 1;
    int selected = 0;
    bool measured = false;
    for (int level = last; level > 0; --level) {
        const float error = deviation[static_cast<std::size_t>(level)];
        if (!(error > 0) || !std::isfinite(error)) {
            if (legacy >= level) {
                selected = std::max(selected, level);
            }
            continue;
        }
        measured = true;
        const auto limit = static_cast<float>(LodPixelLimit(held, hero));
        const float d = view.switch_distance(error * scale, limit);
        const bool eligible = previous < 0       ? distance >= d
                              : previous < level ? distance > (1.f + band) * d
                                                 : distance >= (1.f - band) * d;
        if (eligible) {
            selected = std::max(selected, level);
            break;
        }
    }
    if (!measured) {
        return draw(legacy, -1);
    }
    const bool shift = view.policy.coarsePlacedHeroes && hero && !held;
    return draw(std::min(selected + static_cast<int>(shift), last), selected);
}

} // namespace Luminumbra::Rendering
