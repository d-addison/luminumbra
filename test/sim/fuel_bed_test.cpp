// sim.fire: the tended fuel bed. Covers every state change and refusal, ember
// relighting, fuel accounting, rain, wind, drying, isolation from fire spread,
// and catch-up: one long Advance must equal the same ticks taken one at a time.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "components/CombustionComponents.h"
#include "components/CoreComponents.h"
#include "components/FuelBedComponent.h"
#include "systems/FireSpreadSystem.h"
#include "systems/FuelBedSystem.h"

namespace {

namespace Comp = ::Luminumbra::Components;
using Bed = Comp::FuelBedComponent;
using Log = Comp::FuelLog;
using State = Comp::FuelBedState;
using LogFire = Comp::FuelLogFire;
using luminumbra::sim::FuelBedAdvance;
using luminumbra::sim::FuelBedChange;
using luminumbra::sim::FuelBedEnvironment;
using luminumbra::sim::FuelBedRefusal;
using luminumbra::sim::FuelBedRules;
using luminumbra::sim::FuelBedTuning;

constexpr std::uint64_t kSecond = 30;
constexpr std::uint64_t kMinute = 60 * kSecond;
constexpr std::uint32_t kSoaked = Comp::kSoakedMoisture;

constexpr FuelBedEnvironment kCalm{};
constexpr FuelBedEnvironment kLightRain{250, 1000, 0};
constexpr FuelBedEnvironment kHeavyRain{1000, 1000, 0};
constexpr FuelBedEnvironment kShelteredStorm{1000, 0, 0};
constexpr FuelBedEnvironment kGale{0, 1000, 3'000};

const FuelBedRules kRules;

Bed Laid(std::size_t logs) {
    Bed bed;
    for (std::size_t i = 0; i < logs; ++i)
        EXPECT_TRUE(kRules.AddLog(bed, kRules.DryLog()).ok());
    return bed;
}

Bed Burning(std::size_t logs) {
    Bed bed = Laid(logs);
    EXPECT_TRUE(kRules.Light(bed).ok());
    return bed;
}

// One log burnt down to fresh embers.
Bed Embers() {
    Bed bed = Burning(1);
    kRules.Advance(bed, kCalm, 6 * kMinute);
    EXPECT_EQ(kRules.StateOf(bed), State::Embers);
    return bed;
}

std::uint64_t FuelIn(const Bed& bed) {
    std::uint64_t fuel = 0;
    for (const auto& slot : bed.slots)
        fuel += slot.log.fuel;
    return fuel;
}

std::uint64_t TicksUntilNotBurning(Bed bed, const FuelBedEnvironment& environment) {
    std::uint64_t ticks = 0;
    while (kRules.StateOf(bed) == State::Burning && ticks < 60 * kMinute) {
        kRules.Advance(bed, environment, 1);
        ++ticks;
    }
    return ticks;
}

struct Lcg {
    std::uint32_t state;
    std::uint32_t Next(std::uint32_t limit) {
        state = state * 1664525u + 1013904223u;
        return (state >> 8) % limit;
    }
    // Zero half of the time. Two statements, so every compiler draws in the same order.
    std::uint32_t Maybe(std::uint32_t limit) {
        const bool nonzero = Next(2) != 0;
        return nonzero ? Next(limit) : 0;
    }
};

// A mixed sequence of actions and weather. `advance` decides how time passes.
template<typename AdvanceFn>
Bed PlayMixedScript(std::uint32_t seed, int steps, const AdvanceFn& advance) {
    Lcg random{seed};
    Bed bed;
    for (int i = 0; i < steps; ++i) {
        switch (random.Next(6)) {
            case 0:
            case 1:
                kRules.AddLog(
                    bed,
                    {1 + random.Next(kRules.Tuning().log_fuel), random.Next(4) * (kSoaked / 4)});
                break;
            case 2:
                kRules.TakeLog(bed, random.Next(4));
                break;
            case 3:
            case 4:
                kRules.Light(bed);
                break;
            default:
                kRules.Extinguish(bed);
                break;
        }
        const FuelBedEnvironment environment{
            random.Maybe(1001), random.Next(1001), random.Next(2'000)};
        advance(bed, environment, 1 + random.Next(4'000));
        EXPECT_TRUE(kRules.Valid(bed)) << "seed " << seed << " step " << i;
    }
    return bed;
}

// ---------------------------------------------------------------- states

TEST(FuelBed, FollowsTheWholeLifeOfAFire) {
    Bed bed;
    EXPECT_EQ(kRules.StateOf(bed), State::Cold);
    ASSERT_TRUE(kRules.AddLog(bed, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Laid);
    ASSERT_TRUE(kRules.Light(bed).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Burning);

    const FuelBedAdvance report = kRules.Advance(bed, kCalm, 12 * kMinute);
    EXPECT_EQ(kRules.StateOf(bed), State::BurntOut);
    const std::vector<FuelBedChange> expected{
        {6 * kMinute, 3, State::Burning, State::Embers},
        {11 * kMinute, 4, State::Embers, State::BurntOut},
    };
    EXPECT_EQ(report.changes, expected);

    ASSERT_TRUE(kRules.AddLog(bed, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Laid);
}

TEST(FuelBed, TakingWoodBackReturnsToColdOrBurntOut) {
    Bed fresh = Laid(1);
    ASSERT_TRUE(kRules.TakeLog(fresh, 0).ok());
    EXPECT_EQ(kRules.StateOf(fresh), State::Cold);

    Bed used = Burning(1);
    ASSERT_TRUE(kRules.Extinguish(used).ok());
    const auto taken = kRules.TakeLog(used, 0);
    ASSERT_TRUE(taken.ok());
    EXPECT_EQ(taken.log, kRules.DryLog());
    EXPECT_EQ(kRules.StateOf(used), State::Embers);
    kRules.Advance(used, kCalm, kMinute);
    EXPECT_EQ(kRules.StateOf(used), State::BurntOut);
}

TEST(FuelBed, LaidWoodGetsWetAndDriesAgain) {
    Bed bed = Laid(2);
    kRules.Advance(bed, kHeavyRain, 2 * kMinute);
    EXPECT_EQ(kRules.StateOf(bed), State::Wet);
    kRules.Advance(bed, kCalm, 40 * kMinute);
    EXPECT_EQ(kRules.StateOf(bed), State::Laid);
}

TEST(FuelBed, SwappingInDryWoodMakesAWetBedUsable) {
    Bed bed;
    ASSERT_TRUE(kRules.AddLog(bed, {1'000, kSoaked}).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Wet);
    ASSERT_TRUE(kRules.TakeLog(bed, 0).ok());
    ASSERT_TRUE(kRules.AddLog(bed, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Laid);
}

TEST(FuelBed, CountsEveryStateChangeOnce) {
    Bed bed = Laid(2); // Cold to Laid; the second log changes nothing
    EXPECT_EQ(bed.transitions, 1u);
    kRules.Light(bed);
    EXPECT_EQ(bed.transitions, 2u);
    kRules.Light(bed); // refused
    EXPECT_EQ(bed.transitions, 2u);
    kRules.Extinguish(bed);
    EXPECT_EQ(bed.transitions, 3u);
}

// ---------------------------------------------------------------- refusals

TEST(FuelBed, RefusesWithAReasonAndChangesNothing) {
    const auto refused = [](Bed bed, FuelBedRefusal reason, const auto& action) {
        const Bed before = bed;
        const auto result = action(bed);
        EXPECT_EQ(result.refusal, reason);
        EXPECT_FALSE(result.ok());
        EXPECT_EQ(result.log, Log{});
        EXPECT_EQ(bed, before);
    };
    const auto light = [](Bed& bed) {
        return kRules.Light(bed);
    };
    const auto extinguish = [](Bed& bed) {
        return kRules.Extinguish(bed);
    };
    const auto add = [](const Log& log) {
        return [log](Bed& bed) {
            return kRules.AddLog(bed, log);
        };
    };
    const auto take = [](std::size_t slot) {
        return [slot](Bed& bed) {
            return kRules.TakeLog(bed, slot);
        };
    };
    Bed wet;
    ASSERT_TRUE(kRules.AddLog(wet, {1'000, kSoaked}).ok());
    Bed burnt_out = Embers();
    kRules.Advance(burnt_out, kCalm, 5 * kMinute);
    ASSERT_EQ(kRules.StateOf(burnt_out), State::BurntOut);

    refused({}, FuelBedRefusal::NoWood, light);
    refused(burnt_out, FuelBedRefusal::NoWood, light);
    refused(Embers(), FuelBedRefusal::NoWood, light);
    refused(wet, FuelBedRefusal::WoodWet, light);
    refused(Burning(1), FuelBedRefusal::AlreadyBurning, light);

    refused({}, FuelBedRefusal::NotBurning, extinguish);
    refused(Laid(1), FuelBedRefusal::NotBurning, extinguish);
    refused(wet, FuelBedRefusal::NotBurning, extinguish);
    refused(Embers(), FuelBedRefusal::NotBurning, extinguish);
    refused(burnt_out, FuelBedRefusal::NotBurning, extinguish);

    refused(Laid(4), FuelBedRefusal::BedFull, add(kRules.DryLog()));
    refused(Burning(4), FuelBedRefusal::BedFull, add(kRules.DryLog()));
    refused({}, FuelBedRefusal::InvalidLog, add({0, 0}));
    refused({}, FuelBedRefusal::InvalidLog, add({kRules.Tuning().log_fuel + 1, 0}));
    refused({}, FuelBedRefusal::InvalidLog, add({1, kSoaked + 1}));

    refused({}, FuelBedRefusal::EmptySlot, take(0));
    refused(Laid(1), FuelBedRefusal::EmptySlot, take(1));
    refused(Laid(4), FuelBedRefusal::EmptySlot, take(4));
    refused(Burning(1), FuelBedRefusal::LogBurning, take(0));
}

TEST(FuelBed, RejectsCorruptStateWeatherAndTuning) {
    const auto throws = [](const Bed& bed) {
        Bed copy = bed;
        EXPECT_FALSE(kRules.Valid(bed));
        EXPECT_THROW(kRules.Advance(copy, kCalm, 1), std::invalid_argument);
        EXPECT_THROW(kRules.Light(copy), std::invalid_argument);
        EXPECT_EQ(copy, bed);
    };
    Bed bed = Laid(1);
    bed.slots[0].log.fuel = kRules.Tuning().log_fuel + 1;
    throws(bed);
    bed = Laid(1);
    bed.slots[0].fire = LogFire::Smothered; // no embers
    throws(bed);
    bed = Laid(1);
    bed.slots[0].fire = LogFire::Count;
    throws(bed);
    bed = Laid(1);
    bed.embers = 1; // unlit dry wood on embers would have caught
    bed.ash = true;
    throws(bed);
    bed = Burning(1);
    bed.embers = 1;
    throws(bed);
    bed = Burning(1);
    bed.ash = false;
    throws(bed);
    bed = Burning(1);
    bed.slots[0].log.moisture = kSoaked;
    throws(bed);
    bed = Embers();
    bed.embers = kRules.Tuning().ember_ticks * 1000 + 1;
    throws(bed);
    bed = {};
    bed.slots[2].log.moisture = 1; // an empty slot must be all zero
    throws(bed);

    Bed good = Burning(1);
    EXPECT_THROW(kRules.Advance(good, {1001, 0, 0}, 1), std::invalid_argument);
    EXPECT_THROW(kRules.Advance(good, {0, 1001, 0}, 1), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(kRules.AdvanceMoisture(kSoaked + 1, 0, false, 1)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(kRules.AdvanceMoisture(0, 1001, false, 1)),
                 std::invalid_argument);

    FuelBedTuning tuning;
    tuning.burn_per_tick = 0;
    EXPECT_THROW(FuelBedRules{tuning}, std::invalid_argument);
    tuning = {};
    tuning.wet_moisture = kSoaked;
    EXPECT_THROW(FuelBedRules{tuning}, std::invalid_argument);
    tuning = {};
    tuning.flame_heat_milli[3] = 1001;
    EXPECT_THROW(FuelBedRules{tuning}, std::invalid_argument);
}

// ---------------------------------------------------------------- fuel

TEST(FuelBed, UsesOneLogEverySixMinutes) {
    for (std::size_t logs = 1; logs <= 4; ++logs) {
        const Bed bed = Burning(logs);
        EXPECT_EQ(TicksUntilNotBurning(bed, kCalm), logs * 6 * kMinute);
        for (std::size_t burnt = 0; burnt < logs; ++burnt) {
            Bed later = bed;
            kRules.Advance(later, kCalm, burnt * 6 * kMinute + 3 * kMinute);
            EXPECT_EQ(kRules.Read(later).burning_logs, logs - burnt);
        }
    }
}

TEST(FuelBed, MoreLogsMakeABiggerFire) {
    std::uint32_t previous = 0;
    for (std::size_t logs = 1; logs <= 4; ++logs) {
        const auto readings = kRules.Read(Burning(logs));
        EXPECT_EQ(readings.burning_logs, logs);
        EXPECT_EQ(readings.ember_milli, 0u);
        EXPECT_GT(readings.heat_milli, previous);
        previous = readings.heat_milli;
    }
    EXPECT_EQ(previous, 1000u);
    EXPECT_EQ(kRules.Read(Laid(4)).heat_milli, 0u);
}

TEST(FuelBed, NeverCreatesOrLosesFuel) {
    for (std::uint32_t seed = 1; seed <= 40; ++seed) {
        Lcg random{seed};
        Bed bed;
        std::uint64_t added = 0;
        std::uint64_t taken = 0;
        std::uint64_t burnt = 0;
        for (int i = 0; i < 60; ++i) {
            const Log log{1 + random.Next(kRules.Tuning().log_fuel), random.Maybe(kSoaked + 1)};
            if (kRules.AddLog(bed, log).ok())
                added += log.fuel;
            taken += kRules.TakeLog(bed, random.Next(12)).log.fuel;
            random.Next(4) == 0 ? kRules.Extinguish(bed) : kRules.Light(bed);
            burnt += kRules
                         .Advance(bed,
                                  {random.Maybe(1001), 1000, random.Next(2'000)},
                                  random.Next(8'000))
                         .fuel_burnt;
            ASSERT_EQ(added, taken + burnt + FuelIn(bed)) << "seed " << seed << " step " << i;
        }
        EXPECT_GT(taken, 0u);
        EXPECT_GT(burnt, 0u);
    }
}

TEST(FuelBed, OnlyFlamesUseFuel) {
    Bed wet;
    ASSERT_TRUE(kRules.AddLog(wet, {5'000, kSoaked}).ok());
    Bed smothered = Burning(2);
    kRules.Extinguish(smothered);
    for (Bed bed : {Laid(3), wet, smothered}) {
        const auto fuel = FuelIn(bed);
        EXPECT_EQ(kRules.Advance(bed, kGale, kMinute / 2).fuel_burnt, 0u);
        EXPECT_EQ(FuelIn(bed), fuel);
    }
}

// ---------------------------------------------------------------- embers

TEST(FuelBed, EmbersCoolSlowlyAndGiveHeat) {
    Bed bed = Embers();
    const auto fresh = kRules.Read(bed);
    EXPECT_EQ(fresh.ember_milli, 1000u);
    EXPECT_EQ(fresh.heat_milli, kRules.Tuning().ember_heat_milli);
    EXPECT_LT(fresh.heat_milli, kRules.Read(Burning(1)).heat_milli);
    kRules.Advance(bed, kCalm, 150 * kSecond);
    EXPECT_EQ(kRules.Read(bed).ember_milli, 500u);
    EXPECT_EQ(kRules.Read(bed).heat_milli, kRules.Tuning().ember_heat_milli / 2);
    kRules.Advance(bed, kCalm, 150 * kSecond - 1);
    EXPECT_EQ(kRules.StateOf(bed), State::Embers);
    kRules.Advance(bed, kCalm, 1);
    EXPECT_EQ(kRules.StateOf(bed), State::BurntOut);
    EXPECT_EQ(kRules.Read(bed).heat_milli, 0u);
}

TEST(FuelBed, EmbersLightNewDryWoodUntilTheyDie) {
    Bed bed = Embers();
    kRules.Advance(bed, kCalm, 5 * kMinute - 1);
    Bed late = bed;
    ASSERT_TRUE(kRules.AddLog(bed, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Burning);
    EXPECT_EQ(bed.embers, 0u);

    kRules.Advance(late, kCalm, 1);
    ASSERT_TRUE(kRules.AddLog(late, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.StateOf(late), State::Laid);
}

TEST(FuelBed, EmbersDryWetWoodAndThenLightIt) {
    Bed bed = Embers();
    ASSERT_TRUE(kRules.AddLog(bed, {kRules.Tuning().log_fuel, kSoaked}).ok());
    EXPECT_EQ(kRules.StateOf(bed), State::Embers);
    const auto report = kRules.Advance(bed, kCalm, 5 * kMinute);
    ASSERT_EQ(report.changes.size(), 1u);
    EXPECT_EQ(report.changes[0].after, State::Burning);
    EXPECT_GT(report.changes[0].tick, kMinute);

    Bed fading = Embers();
    kRules.Advance(fading, kCalm, 4 * kMinute);
    ASSERT_TRUE(kRules.AddLog(fading, {kRules.Tuning().log_fuel, kSoaked}).ok());
    kRules.Advance(fading, kCalm, kMinute);
    EXPECT_EQ(kRules.StateOf(fading), State::Wet);
}

TEST(FuelBed, RainCoolsEmbersFaster) {
    const auto life = [](const FuelBedEnvironment& environment) {
        Bed bed = Embers();
        return kRules.Advance(bed, environment, 10 * kMinute).changes.at(0).tick;
    };
    EXPECT_EQ(life(kCalm), 5 * kMinute);
    EXPECT_EQ(life(kShelteredStorm), 5 * kMinute);
    EXPECT_LT(life(kLightRain), life(kCalm));
    EXPECT_LT(life(kHeavyRain), life(kLightRain));
}

// ---------------------------------------------------------------- put out by hand

TEST(FuelBed, SmotheringKeepsWoodAndLeavesShortEmbers) {
    Bed bed = Burning(3);
    kRules.Advance(bed, kCalm, 2 * kMinute);
    const auto fuel = FuelIn(bed);
    ASSERT_TRUE(kRules.Extinguish(bed).ok());
    EXPECT_EQ(FuelIn(bed), fuel);
    EXPECT_EQ(kRules.Read(bed).burning_logs, 0u);
    EXPECT_GT(kRules.Read(bed).heat_milli, 0u);

    // The wood that was put out must stay out, although it is dry.
    EXPECT_TRUE(kRules.Advance(bed, kCalm, 1).changes.empty());
    const auto report = kRules.Advance(bed, kCalm, 5 * kMinute);
    ASSERT_EQ(report.changes.size(), 1u);
    EXPECT_EQ(report.changes[0], (FuelBedChange{kMinute - 1, 4, State::Embers, State::Laid}));
    EXPECT_EQ(FuelIn(bed), fuel);
}

TEST(FuelBed, SmotheredWoodRelightsByHandOrFromNewWood) {
    Bed smothered = Burning(2);
    ASSERT_TRUE(kRules.Extinguish(smothered).ok());
    Bed by_hand = smothered;
    ASSERT_TRUE(kRules.Light(by_hand).ok());
    EXPECT_EQ(kRules.Read(by_hand).burning_logs, 2u);
    ASSERT_TRUE(kRules.AddLog(smothered, kRules.DryLog()).ok());
    EXPECT_EQ(kRules.Read(smothered).burning_logs, 3u);
}

// ---------------------------------------------------------------- weather

TEST(FuelBed, HeavyRainPutsAnyOpenFireOutInSixtyToNinetySeconds) {
    for (const std::uint32_t rain : {500u, 700u, 1000u}) {
        for (std::size_t logs = 1; logs <= 4; ++logs) {
            Bed damp = Burning(logs); // light rain first must not shorten it below the window
            kRules.Advance(damp, {499, 1000, 0}, 3 * kMinute);
            for (Bed bed : {Burning(logs), damp}) {
                const auto ticks = TicksUntilNotBurning(bed, {rain, 1000, 0});
                EXPECT_GE(ticks, 60 * kSecond) << rain << " " << logs;
                EXPECT_LE(ticks, 90 * kSecond) << rain << " " << logs;
                kRules.Advance(bed, {rain, 1000, 0}, ticks);
                EXPECT_EQ(kRules.StateOf(bed), State::Wet);
                EXPECT_EQ(bed.embers, 0u);
                EXPECT_EQ(kRules.Read(bed).heat_milli, 0u);
                EXPECT_GT(FuelIn(bed), 0u);
                for (const auto& slot : bed.slots) {
                    EXPECT_EQ(slot.log.moisture, slot.log.fuel != 0 ? kSoaked : 0u);
                }
            }
        }
    }
}

TEST(FuelBed, HeavyRainShrinksTheFlameSteadily) {
    Bed bed = Burning(4);
    std::uint32_t previous = kRules.Read(bed).heat_milli;
    for (int i = 0; i < 6; ++i) {
        kRules.Advance(bed, kHeavyRain, 10 * kSecond);
        EXPECT_LT(kRules.Read(bed).heat_milli, previous);
        previous = kRules.Read(bed).heat_milli;
    }
    EXPECT_LT(previous, 400u);
}

TEST(FuelBed, LightRainWeakensButNeverPutsOut) {
    for (const std::uint32_t rain : {1u, 250u, 499u}) {
        const FuelBedEnvironment light{rain, 1000, 0};
        Bed wet = Burning(4);
        Bed dry = wet;
        kRules.Advance(wet, light, 3 * kMinute);
        kRules.Advance(dry, kCalm, 3 * kMinute);
        EXPECT_EQ(kRules.Read(wet).burning_logs, 4u);
        EXPECT_LT(kRules.Read(wet).heat_milli, kRules.Read(dry).heat_milli);
        EXPECT_GE(kRules.Read(wet).heat_milli, 800u);

        Bed last = Burning(1);
        EXPECT_EQ(kRules.Advance(last, light, 6 * kMinute).changes.at(0).after, State::Embers);
    }
    Bed wet = Burning(2);
    Bed dry = wet;
    EXPECT_GT(kRules.Advance(wet, kLightRain, kMinute).fuel_burnt,
              kRules.Advance(dry, kCalm, kMinute).fuel_burnt);
    kRules.Advance(wet, kCalm, kMinute); // and it recovers
    EXPECT_EQ(kRules.Read(wet).heat_milli, kRules.Read(dry).heat_milli);
}

TEST(FuelBed, OnlyTheOpenShareOfTheRainCounts) {
    Bed sheltered = Burning(4);
    Bed calm = sheltered;
    kRules.Advance(sheltered, kShelteredStorm, 10 * kMinute);
    kRules.Advance(calm, kCalm, 10 * kMinute);
    EXPECT_EQ(sheltered, calm);

    Bed laid = Laid(1);
    kRules.Advance(laid, kShelteredStorm, 60 * kMinute);
    EXPECT_EQ(laid, Laid(1));

    Bed half = Burning(4);
    Bed equal = half;
    kRules.Advance(half, {800, 500, 0}, 5 * kMinute);
    kRules.Advance(equal, {400, 1000, 0}, 5 * kMinute);
    EXPECT_EQ(half, equal);
    EXPECT_EQ(kRules.StateOf(half), State::Burning);
}

TEST(FuelBed, WindBurnsFasterButNeverPutsOut) {
    const auto calm = TicksUntilNotBurning(Burning(1), kCalm);
    const auto breeze = TicksUntilNotBurning(Burning(1), {0, 1000, 500});
    const auto gale = TicksUntilNotBurning(Burning(1), kGale);
    EXPECT_LT(breeze, calm);
    EXPECT_LT(gale, breeze);
    EXPECT_EQ(gale, 4 * kMinute);

    Bed bed = Burning(1);
    constexpr FuelBedEnvironment kExtreme{0, 1000, (std::numeric_limits<std::uint32_t>::max)()};
    const auto report = kRules.Advance(bed, kExtreme, 4 * kMinute);
    EXPECT_EQ(report.fuel_burnt, kRules.Tuning().log_fuel);
    EXPECT_EQ(kRules.StateOf(bed), State::Embers); // it burned down, it was not blown out
    EXPECT_EQ(kRules.Read(bed).ember_milli, 1000u);
}

TEST(FuelBed, WetWoodDriesFasterBesideAFire) {
    const auto ticks_to_dry = [](Bed bed) {
        std::uint64_t ticks = 0;
        while (bed.slots[1].log.moisture > kRules.Tuning().wet_moisture && ticks < 60 * kMinute) {
            kRules.Advance(bed, kCalm, 1);
            ++ticks;
        }
        return ticks;
    };
    Bed cold = Laid(1);
    ASSERT_TRUE(kRules.AddLog(cold, {kRules.Tuning().log_fuel, kSoaked}).ok());
    Bed hot = cold;
    ASSERT_TRUE(kRules.Light(hot).ok());
    EXPECT_EQ(kRules.Read(hot).burning_logs, 1u); // the soaked log does not catch yet
    const auto slow = ticks_to_dry(cold);
    const auto fast = ticks_to_dry(hot);
    EXPECT_GT(fast, 2 * kMinute);
    EXPECT_LT(fast, 5 * kMinute);
    EXPECT_GT(slow, 5 * fast);
    kRules.Advance(hot, kCalm, fast);
    EXPECT_EQ(kRules.Read(hot).burning_logs, 2u);

    // The same rule serves wood outside a bed.
    EXPECT_EQ(kRules.AdvanceMoisture(kSoaked, 0, false, 100),
              kSoaked - 100 * kRules.Tuning().air_dry_per_tick);
    EXPECT_EQ(kRules.AdvanceMoisture(kSoaked, 0, true, 100),
              kSoaked - 100 * kRules.Tuning().fire_dry_per_tick);
    EXPECT_EQ(kRules.AdvanceMoisture(500, 0, false, 1'000'000), 0u);
    EXPECT_EQ(kRules.AdvanceMoisture(0, 1000, false, 1'000'000), kSoaked);
}

TEST(FuelBed, QuantizesWeatherSamples) {
    const auto env = luminumbra::sim::QuantizeFuelBedEnvironment(0.25f, 1.0f, {3.0f, 4.0f});
    EXPECT_EQ(env.rain_milli, 250u);
    EXPECT_EQ(env.sky_open_milli, 1000u);
    EXPECT_EQ(env.wind_cm_s, 500u);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const auto bad = luminumbra::sim::QuantizeFuelBedEnvironment(nan, 7.0f, {-1.0e30f, 0.0f});
    EXPECT_EQ(bad.rain_milli, 0u);
    EXPECT_EQ(bad.sky_open_milli, 1000u);
    EXPECT_EQ(bad.wind_cm_s, 100'000u);
    EXPECT_EQ(luminumbra::sim::QuantizeFuelBedEnvironment(-1.0f, 0.0f, {}).rain_milli, 0u);
}

// ---------------------------------------------------------------- catch-up and determinism

TEST(FuelBed, OneLongAdvanceEqualsSingleTicks) {
    std::set<std::pair<State, State>> seen;
    for (std::uint32_t seed = 1; seed <= 60; ++seed) {
        PlayMixedScript(
            seed, 25, [&](Bed& bed, const FuelBedEnvironment& environment, std::uint64_t ticks) {
                Bed stepped = bed;
                std::vector<FuelBedChange> changes;
                std::uint64_t burnt = 0;
                for (std::uint64_t i = 1; i <= ticks; ++i) {
                    const auto one = kRules.Advance(stepped, environment, 1);
                    burnt += one.fuel_burnt;
                    for (auto change : one.changes) {
                        change.tick = i;
                        changes.push_back(change);
                        seen.emplace(change.before, change.after);
                    }
                }
                const auto whole = kRules.Advance(bed, environment, ticks);
                ASSERT_EQ(bed, stepped) << "seed " << seed;
                ASSERT_EQ(whole.fuel_burnt, burnt);
                ASSERT_EQ(whole.changes, changes);
            });
    }
    // The scripts must have reached every change that time alone can cause.
    const std::set<std::pair<State, State>> expected{{State::Laid, State::Wet},
                                                     {State::Wet, State::Laid},
                                                     {State::Burning, State::Embers},
                                                     {State::Burning, State::Wet},
                                                     {State::Embers, State::Burning},
                                                     {State::Embers, State::BurntOut},
                                                     {State::Embers, State::Laid},
                                                     {State::Embers, State::Wet}};
    EXPECT_EQ(seen, expected);
}

TEST(FuelBed, CatchUpCostDoesNotGrowWithTime) {
    std::uint32_t most = 0;
    for (std::uint32_t seed = 1; seed <= 300; ++seed) {
        PlayMixedScript(
            seed, 12, [&](Bed& bed, const FuelBedEnvironment& environment, std::uint64_t ticks) {
                Bed forever = bed;
                const auto report = kRules.Advance(
                    forever, environment, (std::numeric_limits<std::uint64_t>::max)());
                most = (std::max)(most, report.segments);
                kRules.Advance(bed, environment, ticks);
            });
    }
    EXPECT_LE(most, 24u);
    Bed bed = Burning(1);
    EXPECT_EQ(kRules.Advance(bed, kCalm, 0).segments, 0u);
    EXPECT_EQ(bed, Burning(1));
}

TEST(FuelBed, MixedScriptMatchesThePinnedDigest) {
    // Every platform must reproduce this value. Change it only with the rules.
    std::uint64_t digest = 14695981039346656037ull;
    const auto mix = [&digest](std::uint64_t value) {
        for (int byte = 0; byte < 8; ++byte) {
            digest ^= (value >> (8 * byte)) & 255u;
            digest *= 1099511628211ull;
        }
    };
    for (std::uint32_t seed = 1; seed <= 20; ++seed) {
        PlayMixedScript(
            seed, 40, [&](Bed& bed, const FuelBedEnvironment& environment, std::uint64_t ticks) {
                mix(kRules.Advance(bed, environment, ticks).fuel_burnt);
                for (const auto& slot : bed.slots) {
                    mix(slot.log.fuel);
                    mix(slot.log.moisture);
                    mix(static_cast<std::uint64_t>(slot.fire));
                }
                mix(bed.embers);
                mix(bed.ash ? 1 : 0);
                mix(bed.transitions);
                mix(kRules.Read(bed).heat_milli);
            });
    }
    EXPECT_EQ(digest, 5139258938748361717ull);
}

// ---------------------------------------------------------------- the spread system

entt::entity SpawnGrass(entt::registry& registry, float x, Comp::BurnState state) {
    const auto entity = registry.create();
    registry.emplace<Comp::TransformComponent>(entity).position = {x, 0.0f, 0.0f};
    auto& fuel = registry.emplace<Comp::CombustibleComponent>(entity);
    fuel.set_state(state);
    fuel.burn_ticks_remaining = state == Comp::BurnState::Burning ? 90 : 0;
    return entity;
}

TEST(FuelBed, NeverLightsPlantsBesideIt) {
    entt::registry registry;
    const auto grass = SpawnGrass(registry, 0.1f, Comp::BurnState::Unburnt);
    const auto hearth = registry.create();
    registry.emplace<Comp::TransformComponent>(hearth);
    registry.emplace<Comp::FuelBedComponent>(hearth, Burning(4));
    for (std::uint64_t tick = 1; tick <= 26 * kMinute; ++tick) {
        kRules.Advance(registry.get<Comp::FuelBedComponent>(hearth), kGale, 1);
        const auto stats =
            luminumbra::sim::RunFireSpreadOnTick(registry, tick, glm::vec2(15.0f, 0.0f));
        ASSERT_EQ(stats.considered, 1);
        ASSERT_EQ(stats.ignited, 0);
    }
    EXPECT_EQ(registry.get<Comp::CombustibleComponent>(grass).state(), Comp::BurnState::Unburnt);

    // Control: an ordinary burning thing in the same place does light it.
    SpawnGrass(registry, 0.0f, Comp::BurnState::Burning);
    EXPECT_EQ(luminumbra::sim::RunFireSpreadOnTick(registry, 1).ignited, 1);
}

TEST(FuelBed, IsNotLitOrChangedByASpreadingFire) {
    entt::registry registry;
    SpawnGrass(registry, 0.0f, Comp::BurnState::Burning);
    const auto hearth = registry.create();
    registry.emplace<Comp::TransformComponent>(hearth);
    registry.emplace<Comp::FuelBedComponent>(hearth, Laid(2));
    for (std::uint64_t tick = 1; tick <= 100; ++tick)
        luminumbra::sim::RunFireSpreadOnTick(registry, tick);
    EXPECT_EQ(registry.get<Comp::FuelBedComponent>(hearth), Laid(2));
}

class WoodRow final : public Comp::BurnMaterials {
    const Comp::BurnMaterial* Lookup(std::string_view id) const override {
        static constexpr Comp::BurnMaterial kRow{1000, 200, 100, 800, 100, 5};
        return id == "wood" ? &kRow : nullptr;
    }
};

TEST(FuelBed, LeavesPropEmberRulesAsTheyWere) {
    // Ordinary props still lose half their heat each ember tick.
    entt::registry registry;
    const auto entity = registry.create();
    registry.emplace<Comp::TransformComponent>(entity);
    registry.emplace<Comp::SimulationIdentityComponent>(entity).id = 7;
    auto& fuel = registry.emplace<Comp::CombustibleComponent>(entity);
    fuel.fuel_milli = 100;
    fuel.burn_ticks_remaining = 1;
    fuel.set_state(Comp::BurnState::Burning);
    auto& prop = registry.emplace<Comp::PropCombustionComponent>(entity);
    prop.material_id = "wood";
    prop.ignition_permitted = true;
    const WoodRow materials;
    std::vector<std::uint16_t> heat;
    for (std::uint64_t tick = 1; tick <= 6; ++tick) {
        luminumbra::sim::RunFireSpreadOnTick<true>(
            registry, tick, {}, {}, {}, nullptr, {&materials, {}});
        heat.push_back(registry.get<Comp::PropCombustionComponent>(entity).heat_milli);
    }
    EXPECT_EQ(heat, (std::vector<std::uint16_t>{800, 400, 200, 100, 50, 0}));
}

} // namespace
