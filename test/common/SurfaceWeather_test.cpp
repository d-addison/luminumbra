#include "luminumbra_common/systems/SurfaceWeather.h"

#include <gtest/gtest.h>

namespace {
using namespace Luminumbra::Systems;

SurfaceHistory RunTicks(SurfaceHistory state, SurfaceClimate climate, int ticks) {
    for (int i = 0; i < ticks; ++i)
        state.Step(climate);
    return state;
}

TEST(SurfaceWeather, FixedTicksSaturateDryAndReplayExactly) {
    const auto shower = RunTicks({}, {.rain = 1}, 60);
    EXPECT_GT(shower.film, RunTicks({}, {.rain = 0.3f}, 60).film);
    EXPECT_LT(shower.film, 1);
    const auto storm = RunTicks(shower, {.rain = 1}, 18000);
    EXPECT_EQ(storm, RunTicks({}, {.rain = 1}, 18060));
    EXPECT_EQ(storm.film, 1);
    EXPECT_EQ(storm.pores, 1);
    EXPECT_EQ(storm.moss, 1);
    EXPECT_EQ(storm.dust, 0);
    const auto drying = RunTicks(storm, {}, 300);
    EXPECT_LT(drying.film, storm.film);
    EXPECT_GT(drying.pores, drying.film);
    const auto dry = RunTicks(drying, {}, 36000);
    EXPECT_EQ(dry.film, 0);
    EXPECT_EQ(dry.pores, 0);
    EXPECT_EQ(dry.dust, 1);
    EXPECT_EQ(dry.moss, 0);
    EXPECT_LT(RunTicks(dry, {.rain = 1}, 30).dust, dry.dust);
}

TEST(SurfaceWeather, HeatWindAndSunEachAccelerateEvaporation) {
    const SurfaceHistory wet{.film = 1, .pores = 1};
    const auto cold = RunTicks(wet, {}, 60);
    for (const auto climate :
         {SurfaceClimate{.temperature = 1}, SurfaceClimate{.wind = 1}, SurfaceClimate{.sun = 1}}) {
        const auto faster = RunTicks(wet, climate, 60);
        EXPECT_LT(faster.film, cold.film);
        EXPECT_LT(faster.pores, cold.pores);
    }
}

TEST(SurfaceWeather, RegionalRainFollowsWorldCoordinatesAcrossNegativeBoundary) {
    SurfaceWeather history;
    const auto rain = [](float x, float) {
        return SurfaceClimate{.rain = x < 0 ? 1.0f : 0.0f};
    };
    for (unsigned tick = 1; tick <= 90; ++tick)
        history.Advance(tick, 0, 0, rain);
    const auto original = history;
    history.Advance(90, 0, 0, rain);
    EXPECT_EQ(history, original);
    EXPECT_EQ(history.global.film, 0);
    EXPECT_GT(history.regions[0].film, 0);
    history.Advance(91, -1, 0, rain);
    EXPECT_GT(history.regions[1].film, original.regions[0].film);
    EXPECT_LT(history.regions[0].film, history.regions[1].film);
    EXPECT_EQ(history.regions[3].film, 0);
    history.Advance(1, 0, 0, rain);
    SurfaceWeather restarted;
    restarted.Advance(1, 0, 0, rain);
    EXPECT_EQ(history, restarted);
}
} // namespace
