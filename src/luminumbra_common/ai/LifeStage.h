#pragma once

#include "core/DeterministicRng.h"

#include <cstdint>

namespace luminumbra::ai {

enum class LifeStage : std::uint8_t {
    Young,
    Adult,
    Old
};

inline constexpr std::uint32_t kEndlessLifespan = 0xFFFFFFFFu;

// The one rule for how old an animal counts as, for breeding, models, sounds and behaviour.
// It depends only on saved state, so a stage survives saves, visitors and distant simulation.
// An animal without a natural end of life never grows old.
[[nodiscard]] constexpr LifeStage LifeStageOf(std::uint32_t age_ticks,
                                              std::uint32_t maturity_ticks,
                                              std::uint32_t lifespan_ticks = kEndlessLifespan,
                                              std::uint32_t old_age_percent = 75) {
    if (age_ticks < maturity_ticks)
        return LifeStage::Young;
    if (lifespan_ticks == kEndlessLifespan)
        return LifeStage::Adult;
    const auto old_from = static_cast<std::uint64_t>(lifespan_ticks) * old_age_percent / 100;
    return age_ticks >= old_from ? LifeStage::Old : LifeStage::Adult;
}

// Every value from min to max is equally likely; a maximum below the minimum counts as the minimum.
[[nodiscard]] constexpr std::uint32_t
DrawLifespan(std::uint32_t min_ticks, std::uint32_t max_ticks, std::uint64_t random) {
    if (max_ticks <= min_ticks)
        return min_ticks;
    const auto choices = static_cast<std::uint64_t>(max_ticks) - min_ticks + 1;
    return static_cast<std::uint32_t>(min_ticks + random % choices);
}

struct StartingLife {
    std::uint32_t age_ticks = 0;
    std::uint32_t lifespan_ticks = kEndlessLifespan;
    std::uint32_t cooldown_ticks = 0;
};

// An animal that is already there when the world begins is somewhere in the middle of its life.
// Ages spread over whole lifespans, so a new world has every stage and no wave of deaths.
[[nodiscard]] inline StartingLife DrawStartingLife(std::uint32_t min_ticks,
                                                   std::uint32_t max_ticks,
                                                   std::uint32_t max_cooldown_ticks,
                                                   std::uint64_t seed) {
    using Rng = core::DeterministicRng;
    const auto lifespan = DrawLifespan(min_ticks, max_ticks, Rng::mix(seed ^ 1));
    return {static_cast<std::uint32_t>(Rng::mix(seed ^ 2) % lifespan),
            lifespan,
            static_cast<std::uint32_t>(Rng::mix(seed ^ 3) %
                                       (static_cast<std::uint64_t>(max_cooldown_ticks) + 1))};
}

} // namespace luminumbra::ai
