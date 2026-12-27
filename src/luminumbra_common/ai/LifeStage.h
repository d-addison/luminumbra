#pragma once

#include "core/DeterministicRng.h"

#include <algorithm>
#include <cstdint>
#include <nlohmann/json.hpp>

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

// Ratios are thousandths of the species' base model or behaviour. Physical dimensions
// are in millimetres, including the full height of a capsule standing on its feet.
struct GrowthPose {
    int size = 1000;
    int head = 1000;
    int legs = 1000;
    int trunk = 1000;
    int coat = 1000;
    int speed = 1000;
    int gait = 1000;
    int voice = 1000;
    int eye_mm = 0;
    int radius_mm = 400;
    int height_mm = 2600;
    bool operator==(const GrowthPose&) const = default;
};

struct GrowthProfile {
    // Scale the world's lifetime interval, including in time-compressed simulations.
    unsigned lifespan = 1000;
    unsigned maturity_percent = 25;
    unsigned old_percent = 75;
    unsigned follow_m = 0;
    GrowthPose young, adult, old;

    [[nodiscard]] constexpr std::uint32_t Lifetime(std::uint32_t ticks) const {
        return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
            std::uint64_t{ticks} * lifespan / 1000, 1, kEndlessLifespan - 1));
    }

    [[nodiscard]] constexpr std::uint32_t Maturity(std::uint32_t life) const {
        return static_cast<std::uint32_t>(std::uint64_t{life} * maturity_percent / 100);
    }

    [[nodiscard]] constexpr LifeStage Stage(std::uint32_t age, std::uint32_t life) const {
        if (life == kEndlessLifespan)
            return LifeStage::Adult;
        return LifeStageOf(age, Maturity(life), life, old_percent);
    }

    [[nodiscard]] constexpr GrowthPose At(std::uint32_t age, std::uint32_t life) const {
        const auto stage = Stage(age, life);
        if (stage == LifeStage::Adult)
            return adult;
        const bool growing = stage == LifeStage::Young;
        const auto start = static_cast<std::uint32_t>(std::uint64_t{life} * old_percent / 100);
        // Grow through childhood. The older build settles over the first half of old age.
        const std::int64_t span = growing ? Maturity(life) : std::max(1u, (life - start) / 2);
        const std::int64_t elapsed = growing ? age : std::min<std::int64_t>(age - start, span);
        const auto& a = growing ? young : adult;
        const auto& b = growing ? adult : old;
        const auto blend = [&](int GrowthPose::*field) {
            return static_cast<int>(
                ((span - elapsed) * (a.*field) + elapsed * (b.*field) + span / 2) / span);
        };
        return {blend(&GrowthPose::size),
                blend(&GrowthPose::head),
                blend(&GrowthPose::legs),
                blend(&GrowthPose::trunk),
                blend(&GrowthPose::coat),
                blend(&GrowthPose::speed),
                blend(&GrowthPose::gait),
                blend(&GrowthPose::voice),
                blend(&GrowthPose::eye_mm),
                blend(&GrowthPose::radius_mm),
                blend(&GrowthPose::height_mm)};
    }
};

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

// Reads one species `growth` row. Every field is required and range-checked; a row that is not
// exactly that is refused and `output` stays as it was.
inline bool ParseGrowth(const nlohmann::json& row, GrowthProfile& output) {
    using Json = nlohmann::json;
    const auto read = [](const Json& object, const char* key, int lo, int hi, auto& field) {
        const auto it = object.find(key);
        if (it == object.end() || !it->is_number_unsigned())
            return false;
        const auto value = it->get<std::uint64_t>();
        if (value < static_cast<unsigned>(lo) || value > static_cast<unsigned>(hi))
            return false;
        field = static_cast<int>(value);
        return true;
    };
    const auto pose = [&](const char* key, GrowthPose& p) {
        const auto it = row.find(key);
        if (it == row.end() || !it->is_object() || it->size() != 11)
            return false;
        const auto& data = *it;
        return read(data, "size", 200, 1500, p.size) && read(data, "head", 500, 1500, p.head) &&
               read(data, "legs", 500, 1500, p.legs) && read(data, "trunk", 500, 1500, p.trunk) &&
               read(data, "coat", 0, 1500, p.coat) && read(data, "speed", 100, 1000, p.speed) &&
               read(data, "gait", 500, 1800, p.gait) && read(data, "voice", 100, 1400, p.voice) &&
               read(data, "height_mm", 250, 3000, p.height_mm) &&
               read(data, "eye_mm", 50, p.height_mm, p.eye_mm) &&
               read(data, "radius_mm", 60, std::min(800, (p.height_mm - 2) / 2), p.radius_mm);
    };
    GrowthProfile profile;
    if (!row.is_object() || row.size() != 7 ||
        !read(row, "lifespan", 500, 2000, profile.lifespan) ||
        !read(row, "maturity_percent", 5, 50, profile.maturity_percent) ||
        !read(row, "old_percent", 55, 95, profile.old_percent) ||
        !read(row, "follow_m", 0, 32, profile.follow_m) || !pose("young", profile.young) ||
        !pose("adult", profile.adult) || !pose("old", profile.old) ||
        profile.young.size >= profile.adult.size)
        return false;
    output = profile;
    return true;
}

} // namespace luminumbra::ai
