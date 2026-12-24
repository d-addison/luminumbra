#pragma once

// Live-population quotas for the shared particle pool. Weather, contact and
// ambient content own disjoint reserves that add up to the whole pool, so no
// category can starve another. Authored emitters use whatever is left and are
// the first to give a slot back. Render-only: nothing here reaches world state.

#include "EffectBudget.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {

enum class ParticleCategory : std::uint8_t {
    Authored = 0, // scenario and preview emitters; ring eviction, lowest priority
    Weather,      // rain and snow
    Contact,      // waterfall spray and the splashes of falling rain
    Ambient,      // motes of the biome around the camera
    Effect,       // instances prepared by the effect host
    Count
};

inline constexpr std::uint32_t kWeatherParticleReserve = 32768u;
inline constexpr std::uint32_t kContactParticleReserve = 8192u;
inline constexpr std::uint32_t kAmbientParticlesPerBiome = 4096u;
// Shared by ambient motes and host effects.
inline constexpr std::uint32_t kAmbientParticlesTotal = 24576u;
static_assert(kWeatherParticleReserve + kContactParticleReserve + kAmbientParticlesTotal ==
              kHardMaxParticlesPerFrame);

[[nodiscard]] constexpr std::uint32_t particle_category_cap(ParticleCategory category) noexcept {
    switch (category) {
        case ParticleCategory::Weather:
            return kWeatherParticleReserve;
        case ParticleCategory::Contact:
            return kContactParticleReserve;
        case ParticleCategory::Ambient:
            return kAmbientParticlesPerBiome;
        case ParticleCategory::Effect:
            return kAmbientParticlesTotal;
        case ParticleCategory::Authored:
        case ParticleCategory::Count:
            break;
    }
    return kHardMaxParticlesPerFrame;
}

struct ParticleCategoryUsage {
    std::uint32_t live = 0;
    // Counters of the most recent update.
    std::uint32_t requested = 0;
    std::uint32_t accepted = 0;
    std::uint32_t refused = 0;
    EffectRefusalReason reason = EffectRefusalReason::None;
};

struct ParticleQuotaTelemetry {
    std::array<ParticleCategoryUsage, static_cast<std::size_t>(ParticleCategory::Count)> usage{};
    // Emitters turned away at the emitter cap since the last full clear.
    std::uint32_t refused_emitters = 0;

    [[nodiscard]] ParticleCategoryUsage& of(ParticleCategory category) noexcept {
        return usage[static_cast<std::size_t>(category)];
    }
    [[nodiscard]] const ParticleCategoryUsage& of(ParticleCategory category) const noexcept {
        return usage[static_cast<std::size_t>(category)];
    }

    void begin_update() noexcept {
        for (auto& entry : usage) {
            entry = ParticleCategoryUsage{.live = entry.live};
        }
    }

    void
    refuse(ParticleCategory category, std::uint32_t count, EffectRefusalReason reason) noexcept {
        if (count == 0u) {
            return;
        }
        auto& entry = of(category);
        entry.refused += count;
        entry.reason = reason;
    }

    // Every request is accounted for and every refusal names its reason.
    [[nodiscard]] bool consistent() const noexcept {
        for (const auto& entry : usage) {
            if (entry.requested != entry.accepted + entry.refused ||
                (entry.refused > 0u) != (entry.reason != EffectRefusalReason::None)) {
                return false;
            }
        }
        return true;
    }
};

} // namespace Luminumbra::Rendering
