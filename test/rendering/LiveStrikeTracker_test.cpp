#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "luminumbra_client/audio/IAudioManager.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/LightningBolt.h"
#include "luminumbra_client/rendering/LiveStrikeComposer.h"
#include "luminumbra_client/rendering/LiveStrikeTracker.h"
#include "luminumbra_client/rendering/LiveStrikeVisibility.h"
#include "luminumbra_common/systems/WindFieldSystem.h"

namespace {

using Luminumbra::Rendering::ComposeLiveStrikes;
using Luminumbra::Rendering::EvaluateLiveStrike;
using Luminumbra::Rendering::IsLiveBoltPenUp;
using Luminumbra::Rendering::kLiveBoltPenUp;
using Luminumbra::Rendering::LiveSegmentTouchesView;
using Luminumbra::Rendering::LiveStrikeCameraWeather;
using Luminumbra::Rendering::LiveStrikeTracker;
using Luminumbra::Rendering::LiveStrikeVisibleRangeM;
using Luminumbra::Rendering::ProjectedBoltPoint;
using Luminumbra::Rendering::ProjectedLiveStrike;
using Luminumbra::Rendering::SelectLiveStrikeGeometry;
using Luminumbra::Systems::StrikeEvent;

TEST(LiveStrikeVisibility, DistantStormAndExactRangeAreHidden) {
    const LiveStrikeCameraWeather weather{};
    for (const float distance : {9000.0f, Luminumbra::Rendering::kLiveStrikeClearRangeM}) {
        const auto view = EvaluateLiveStrike(distance, 1.0f, weather);
        EXPECT_FALSE(view.visible);
        EXPECT_FLOAT_EQ(view.pulse, 0.0f);
        EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
    }
}

TEST(LiveStrikeVisibility, CloseStormLightsTheScene) {
    const LiveStrikeCameraWeather weather{.storm_intensity = 0.8f};
    const auto view = EvaluateLiveStrike(300.0f, 0.9f, weather);
    EXPECT_TRUE(view.visible);
    EXPECT_GT(view.pulse, 0.0f);
    EXPECT_GT(view.ground_flash, 0.0f);
    EXPECT_FLOAT_EQ(view.pulse, 0.22f * 0.9f / (1.0f + 300.0f / 400.0f));
    EXPECT_FLOAT_EQ(view.ground_flash, 0.55f * 0.9f * (1.0f - 300.0f / 1500.0f));
}

TEST(LiveStrikeVisibility, InsideStormFootprintRequiresLocalStormWeather) {
    using Luminumbra::Systems::WeatherCategory;
    for (const auto category : {WeatherCategory::Clear,
                                WeatherCategory::Overcast,
                                WeatherCategory::Rain,
                                WeatherCategory::Snow,
                                WeatherCategory::Fog}) {
        LiveStrikeCameraWeather weather{.category = category};
        const auto hidden = EvaluateLiveStrike(100.0f, 0.9f, weather);
        EXPECT_FALSE(hidden.visible);
        EXPECT_FLOAT_EQ(hidden.pulse, 0.0f);
        EXPECT_FLOAT_EQ(hidden.ground_flash, 0.0f);
        EXPECT_TRUE(
            EvaluateLiveStrike(Luminumbra::Rendering::kLiveStrikeStormFootprintM, 0.9f, weather)
                .visible);
        weather.storm_intensity = 0.5f;
        const auto visible = EvaluateLiveStrike(100.0f, 0.9f, weather);
        EXPECT_TRUE(visible.visible);
        EXPECT_GT(visible.pulse, 0.0f);
        EXPECT_GT(visible.ground_flash, 0.0f);
        EXPECT_TRUE(EvaluateLiveStrike(0.0f, 0.9f, weather).visible);
    }
}

TEST(LiveStrikeVisibility, FogAndPrecipitationReduceVisibilityRange) {
    const LiveStrikeCameraWeather clear{};
    const LiveStrikeCameraWeather fog{.category = Luminumbra::Systems::WeatherCategory::Fog};
    const LiveStrikeCameraWeather rain{.category = Luminumbra::Systems::WeatherCategory::Rain,
                                       .precip_intensity = 1.0f};
    EXPECT_LT(LiveStrikeVisibleRangeM(fog), LiveStrikeVisibleRangeM(clear));
    EXPECT_FLOAT_EQ(LiveStrikeVisibleRangeM(fog), Luminumbra::Rendering::kLiveStrikeFogRangeM);
    EXPECT_LT(LiveStrikeVisibleRangeM(rain), LiveStrikeVisibleRangeM(clear));
    EXPECT_FLOAT_EQ(LiveStrikeVisibleRangeM(rain), 1800.0f);
    EXPECT_TRUE(EvaluateLiveStrike(2500.0f, 1.0f, clear).visible);
    for (const auto& weather : {fog, rain}) {
        const auto view = EvaluateLiveStrike(2500.0f, 1.0f, weather);
        EXPECT_FALSE(view.visible);
        EXPECT_FLOAT_EQ(view.pulse, 0.0f);
        EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
    }
}

TEST(LiveStrikeVisibility, PulseDecreasesWithDistanceAndFadesToZeroAtRange) {
    const LiveStrikeCameraWeather weather{.storm_intensity = 0.8f};
    float previous = EvaluateLiveStrike(0.0f, 1.0f, weather).pulse;
    for (const float distance : {100.0f, 300.0f, 1000.0f, 1800.0f, 2400.0f, 2900.0f, 3000.0f}) {
        const auto view = EvaluateLiveStrike(distance, 1.0f, weather);
        EXPECT_LT(view.pulse, previous);
        EXPECT_GE(view.pulse, 0.0f);
        previous = view.pulse;
    }
    EXPECT_FLOAT_EQ(previous, 0.0f);
    const auto midpoint = EvaluateLiveStrike(2400.0f, 1.0f, weather);
    EXPECT_FLOAT_EQ(midpoint.pulse, 0.22f / (1.0f + 2400.0f / 400.0f) * 0.5f);
}

TEST(LiveStrikeVisibility, GroundFlashStopsAtItsOwnRange) {
    const LiveStrikeCameraWeather weather{};
    const float impact_range = Luminumbra::Rendering::kLiveStrikeGroundFlashRangeM;
    const auto inside = EvaluateLiveStrike(std::nextafter(impact_range, 0.0f), 0.2f, weather);
    EXPECT_TRUE(inside.visible);
    EXPECT_GT(inside.ground_flash, 0.0f);
    for (const float distance : {impact_range, 2000.0f}) {
        const auto view = EvaluateLiveStrike(distance, 0.9f, weather);
        EXPECT_TRUE(view.visible);
        EXPECT_GT(view.pulse, 0.0f);
        EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
    }
}

TEST(LiveStrikeVisibility, InvalidDistancesAndNanMagnitudeAreHiddenWithoutThrowing) {
    const LiveStrikeCameraWeather weather{.storm_intensity = 0.8f};
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    for (const float distance : {nan, infinity, -infinity, -1.0f}) {
        Luminumbra::Rendering::LiveStrikeView view{};
        EXPECT_NO_THROW(view = EvaluateLiveStrike(distance, 0.9f, weather));
        EXPECT_FALSE(view.visible);
        EXPECT_FLOAT_EQ(view.pulse, 0.0f);
        EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
    }
    const auto view = EvaluateLiveStrike(300.0f, nan, weather);
    EXPECT_FALSE(view.visible);
    EXPECT_FLOAT_EQ(view.pulse, 0.0f);
    EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
}

TEST(LiveStrikeVisibility, MagnitudeSaturatesAtBothEndpoints) {
    const LiveStrikeCameraWeather weather{};
    const float infinity = std::numeric_limits<float>::infinity();
    for (const float magnitude : {-infinity, -1.0f, 0.0f, 0.1f, 0.2f, 1.0f, 2.0f, infinity}) {
        const float clamped = magnitude <= 0.2f ? 0.2f : 1.0f;
        const auto view = EvaluateLiveStrike(300.0f, magnitude, weather);
        const auto expected = EvaluateLiveStrike(300.0f, clamped, weather);
        EXPECT_TRUE(view.visible);
        EXPECT_FLOAT_EQ(view.pulse, expected.pulse);
        EXPECT_FLOAT_EQ(view.ground_flash, expected.ground_flash);
    }
}

TEST(LiveStrikeVisibility, DegenerateWeatherKeepsRangeFiniteAndRequiresPositiveStormIntensity) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    for (const float precip : {-infinity, -1.0f, 0.0f, nan, 1.0f, 2.0f, infinity}) {
        const LiveStrikeCameraWeather weather{.precip_intensity = precip};
        const float expected = precip > 0.0f ? 1800.0f : 3000.0f;
        EXPECT_FLOAT_EQ(LiveStrikeVisibleRangeM(weather), expected);
    }
    for (const float storm : {-infinity, -1.0f, 0.0f, nan}) {
        const auto view = EvaluateLiveStrike(100.0f, 0.9f, {.storm_intensity = storm});
        EXPECT_FALSE(view.visible);
        EXPECT_FLOAT_EQ(view.pulse, 0.0f);
        EXPECT_FLOAT_EQ(view.ground_flash, 0.0f);
    }
}

TEST(LiveStrikeTracker, DistinctSameTickIdentitiesAreConsumedOnce) {
    LiveStrikeTracker tracker;
    tracker.AdvanceTo(42);
    const std::array<StrikeEvent, 4> strikes{{
        {.strike_tick = 42, .world_x = 10.0f, .world_z = 20.0f, .magnitude = 0.8f, .storm_salt = 7},
        {.strike_tick = 42, .world_x = 10.0f, .world_z = 20.0f, .magnitude = 0.8f, .storm_salt = 8},
        {.strike_tick = 42, .world_x = 11.0f, .world_z = 20.0f, .magnitude = 0.8f, .storm_salt = 7},
        {.strike_tick = 42, .world_x = 10.0f, .world_z = 21.0f, .magnitude = 0.8f, .storm_salt = 7},
    }};
    for (const auto& strike : strikes) {
        EXPECT_TRUE(tracker.TryConsume(strike));
    }
    tracker.AdvanceTo(42);
    for (const auto& strike : strikes) {
        EXPECT_FALSE(tracker.TryConsume(strike));
    }
    auto changed_magnitude = strikes.front();
    changed_magnitude.magnitude = 0.4f;
    EXPECT_FALSE(tracker.TryConsume(changed_magnitude));
    EXPECT_EQ(tracker.size(), strikes.size());
}

TEST(LiveStrikeTracker, DueWindowAcceptsOutOfOrderTicksAndRefusesOutsideWithoutMutation) {
    LiveStrikeTracker tracker;
    tracker.AdvanceTo(42);
    for (const std::uint64_t tick : {42u, 40u, 41u}) {
        EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = tick}));
    }
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 39}));
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 43}));
    EXPECT_EQ(tracker.size(), 3u);
    tracker.AdvanceTo(43);
    EXPECT_EQ(tracker.size(), 2u);
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 43}));
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 41}));
    tracker.AdvanceTo(46);
    EXPECT_EQ(tracker.size(), 0u);
    tracker.AdvanceTo(47);
    EXPECT_EQ(tracker.size(), 0u);
}

TEST(LiveStrikeTracker, ExpiryReclaimsCapacityWithoutForgettingLiveIdentities) {
    LiveStrikeTracker tracker;
    tracker.AdvanceTo(2);
    for (std::uint64_t tick = 0; tick <= 2; ++tick) {
        std::size_t consumed = 0;
        for (std::uint32_t salt = 0; salt < LiveStrikeTracker::kStrikesPerTick; ++salt) {
            consumed +=
                tracker.TryConsume(StrikeEvent{.strike_tick = tick, .storm_salt = salt}) ? 1u : 0u;
        }
        ASSERT_EQ(consumed, LiveStrikeTracker::kStrikesPerTick);
    }
    EXPECT_EQ(tracker.size(), LiveStrikeTracker::kCapacity);
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 2, .storm_salt = 999999}));
    EXPECT_EQ(tracker.size(), LiveStrikeTracker::kCapacity);
    tracker.AdvanceTo(3);
    EXPECT_EQ(tracker.size(), LiveStrikeTracker::kCapacity - LiveStrikeTracker::kStrikesPerTick);
    for (std::uint32_t salt = 0; salt < LiveStrikeTracker::kStrikesPerTick; ++salt) {
        EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 0, .storm_salt = salt}));
        EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 1, .storm_salt = salt}));
        EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 3, .storm_salt = salt}));
    }
    EXPECT_EQ(tracker.size(), LiveStrikeTracker::kCapacity);
}

TEST(LiveStrikeTracker, EarlierPollDropsFutureHistoryWithoutUnsignedUnderflow) {
    LiveStrikeTracker tracker;
    tracker.AdvanceTo(42);
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 42}));
    tracker.AdvanceTo(41);
    EXPECT_EQ(tracker.size(), 0u);
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 42}));
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 41}));
    tracker.AdvanceTo(42);
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 42}));
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = 41}));
}

TEST(LiveStrikeTracker, ClearAndWorldStateReplacementStartFresh) {
    LiveStrikeTracker tracker;
    tracker.AdvanceTo(100);
    const StrikeEvent strike{.strike_tick = 100};
    ASSERT_TRUE(tracker.TryConsume(strike));
    tracker.Clear();
    EXPECT_EQ(tracker.size(), 0u);
    tracker.AdvanceTo(100);
    EXPECT_TRUE(tracker.TryConsume(strike));
    tracker = {};
    EXPECT_EQ(tracker.size(), 0u);
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = 0}));
    tracker.AdvanceTo(100);
    EXPECT_TRUE(tracker.TryConsume(strike));
}

TEST(LiveStrikeTracker, TickZeroAndMaximumTickDoNotOverflowTheWindow) {
    LiveStrikeTracker tracker;
    const StrikeEvent first{.strike_tick = 0};
    EXPECT_TRUE(tracker.TryConsume(first));
    EXPECT_FALSE(tracker.TryConsume(first));
    const auto last_tick = std::numeric_limits<std::uint64_t>::max();
    tracker.AdvanceTo(last_tick);
    EXPECT_EQ(tracker.size(), 0u);
    EXPECT_FALSE(tracker.TryConsume(StrikeEvent{.strike_tick = last_tick - 3}));
    EXPECT_TRUE(tracker.TryConsume(StrikeEvent{.strike_tick = last_tick - 2}));
    const StrikeEvent last{.strike_tick = last_tick};
    EXPECT_TRUE(tracker.TryConsume(last));
    tracker.AdvanceTo(last_tick);
    EXPECT_FALSE(tracker.TryConsume(last));
    EXPECT_EQ(tracker.size(), 2u);
}

Luminumbra::Systems::WeatherSchedule PresentationWeatherSchedule() {
    using Luminumbra::Systems::WeatherCategory;
    return {.phases = {{0, WeatherCategory::Clear, 0, 0},
                       {5, WeatherCategory::Rain, 65535, 65535},
                       {11, WeatherCategory::Clear, 0, 0}},
            .strike_tick = 7};
}

TEST(LiveStrikeTracker, ScheduledCatchUpRetainsPositionAndConsumesOnceThroughGraceWindow) {
    using namespace Luminumbra;
    for (const bool regional : {false, true}) {
        for (const std::uint64_t polled_tick : {7u, 8u, 9u, 10u}) {
            SCOPED_TRACE(testing::Message() << regional << '/' << polled_tick);
            Systems::WeatherSystem weather(1337);
            Systems::WindFieldSystem wind(1337);
            ASSERT_TRUE(weather.SetSchedule(PresentationWeatherSchedule()));
            if (regional) {
                weather.BindRegionalBackend([](const Vec3&) { return Systems::WeatherSample{}; },
                                            [] { return std::string("regional"); });
            }
            weather.RestoreAtTick(4, Vec3(8.0f), wind);
            for (std::uint64_t tick = 5; tick <= 7; ++tick) {
                weather.UpdateFromClock(tick, Vec3(8.0f), wind);
            }
            ASSERT_EQ(weather.StrikeSchedule().size(), 1u);
            const auto strike = weather.StrikeSchedule().front();
            for (std::uint64_t tick = 8; tick <= polled_tick; ++tick) {
                weather.UpdateFromClock(tick, Vec3(1200.0f), wind);
                EXPECT_TRUE(weather.StrikesThisTick().empty());
            }
            LiveStrikeTracker tracker;
            tracker.AdvanceTo(polled_tick);
            if (polled_tick <= 9) {
                ASSERT_EQ(weather.StrikeSchedule().size(), 1u);
                const auto& retained = weather.StrikeSchedule().front();
                EXPECT_EQ(retained.world_x, strike.world_x);
                EXPECT_EQ(retained.world_z, strike.world_z);
                EXPECT_TRUE(tracker.TryConsume(retained));
                EXPECT_FALSE(tracker.TryConsume(retained));
            } else {
                EXPECT_TRUE(weather.StrikeSchedule().empty());
                EXPECT_FALSE(tracker.TryConsume(strike));
            }
        }
    }
}

TEST(LiveStrikeTracker, RestoredCompletedPresentationStaysHiddenAfterTrackerReset) {
    using namespace Luminumbra;
    for (const bool regional : {false, true}) {
        // Before the event, exactly on it, inside grace, and after expiry.
        for (const std::uint64_t saved_tick : {4u, 7u, 8u, 9u, 10u}) {
            for (const bool adopted : {false, true}) {
                SCOPED_TRACE(testing::Message() << regional << '/' << saved_tick << '/' << adopted);
                Systems::WeatherSystem weather(1337);
                Systems::WindFieldSystem wind(1337);
                ASSERT_TRUE(weather.SetSchedule(PresentationWeatherSchedule()));
                if (regional) {
                    weather.BindRegionalBackend(
                        [](const Vec3&) { return Systems::WeatherSample{}; },
                        [] { return std::string("regional"); });
                }
                weather.UpdateFromClock(7, Vec3(8.0f), wind);
                ASSERT_EQ(weather.StrikeSchedule().size(), 1u);
                LiveStrikeTracker tracker;
                tracker.AdvanceTo(7);
                ASSERT_TRUE(tracker.TryConsume(weather.StrikeSchedule().front()));
                if (adopted) {
                    weather.AdoptRegionalWeather(saved_tick, Vec3(8.0f), {}, {}, regional, true);
                } else {
                    weather.RestoreAtTick(saved_tick, Vec3(8.0f), wind);
                }
                EXPECT_TRUE(weather.StrikeSchedule().empty());
                EXPECT_TRUE(weather.StrikesThisTick().empty());
                // Repeating the same restored tick must not reveal it again.
                weather.UpdateFromClock(saved_tick, Vec3(8.0f), wind);
                EXPECT_TRUE(weather.StrikeSchedule().empty());
                EXPECT_TRUE(weather.StrikesThisTick().empty());
                tracker.Clear();
                std::size_t consumed = 0;
                for (std::uint64_t tick = saved_tick + 1; tick <= 11; ++tick) {
                    weather.UpdateFromClock(tick, Vec3(8.0f), wind);
                    tracker.AdvanceTo(tick);
                    for (const auto& strike : weather.StrikeSchedule()) {
                        consumed += tracker.TryConsume(strike) ? 1u : 0u;
                    }
                }
                EXPECT_EQ(consumed, saved_tick < 7 ? 1u : 0u);
                // A fresh restore before the event resets completed-presentation history.
                weather.RestoreAtTick(4, Vec3(8.0f), wind);
                weather.UpdateFromClock(7, Vec3(8.0f), wind);
                ASSERT_EQ(weather.StrikeSchedule().size(), 1u);
                EXPECT_EQ(weather.StrikesThisTick().size(), 1u);
            }
        }
    }
}

TEST(LiveStrikeTracker, ScheduleWithoutStrikeNeverProducesAPresentation) {
    using namespace Luminumbra;
    auto schedule = PresentationWeatherSchedule();
    schedule.strike_tick.reset();
    Systems::WeatherSystem weather(1337);
    Systems::WindFieldSystem wind(1337);
    ASSERT_TRUE(weather.SetSchedule(schedule));
    weather.RestoreAtTick(7, Vec3(8.0f), wind);
    for (const std::uint64_t tick : {7u, 8u, 9u, 10u}) {
        weather.UpdateFromClock(tick, Vec3(8.0f), wind);
        EXPECT_TRUE(weather.StrikesThisTick().empty());
        EXPECT_TRUE(weather.StrikeSchedule().empty());
    }
}

std::vector<ProjectedBoltPoint> Stroke(glm::vec2 from, glm::vec2 to, std::size_t count) {
    std::vector<ProjectedBoltPoint> points;
    for (std::size_t i = 0; i < count; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(count - 1);
        points.push_back(from + (to - from) * t);
    }
    return points;
}

ProjectedLiveStrike Strike(glm::vec2 origin, std::size_t branches, float pulse) {
    ProjectedLiveStrike strike;
    strike.main_channel = Stroke(origin, origin + glm::vec2(0.0f, -0.5f), 30);
    for (std::size_t i = 0; i < branches; ++i) {
        strike.branches.push_back(Stroke(origin, origin + glm::vec2(0.2f, -0.2f), 20));
    }
    strike.strike_ndc = origin;
    strike.pulse = pulse;
    return strike;
}

std::size_t Strokes(const std::vector<ProjectedBoltPoint>& points) {
    std::size_t strokes = points.empty() ? 0 : 1;
    for (const glm::vec2& point : points) {
        if (IsLiveBoltPenUp(point)) {
            ++strokes;
        }
    }
    return strokes;
}

TEST(LiveStrikeComposer, LaterVisibleChannelSurvivesHeavilyBranchedEarlierStrikes) {
    const std::vector<ProjectedLiveStrike> strikes{Strike({-0.5f, 0.5f}, 4, 0.1f),
                                                   Strike({0.5f, 0.5f}, 4, 0.1f)};
    // Each strike alone needs 30 + 4 * (1 + 20) = 114 points, beyond the cap.
    const auto composed = ComposeLiveStrikes(strikes, 96);
    ASSERT_LE(composed.points.size(), 96u);
    // Both channels (30 + 1 + 30) come first, then one whole branch fits.
    ASSERT_EQ(composed.points.size(), 61u + 21u);
    EXPECT_EQ(Strokes(composed.points), 3u);
    EXPECT_EQ(composed.points.front(), strikes[0].main_channel.front());
    EXPECT_EQ(composed.points[31], strikes[1].main_channel.front());
    EXPECT_EQ(glm::vec2(composed.points[30]), kLiveBoltPenUp);
    EXPECT_EQ(glm::vec2(composed.points[61]), kLiveBoltPenUp);
    EXPECT_EQ(composed.points[62], strikes[0].branches[0].front());
}

TEST(LiveStrikeComposer, StrongestStrikeIsPlacedFirstWhenChannelsExceedTheBudget) {
    const std::vector<ProjectedLiveStrike> strikes{Strike({-0.5f, 0.5f}, 1, 0.1f),
                                                   Strike({0.0f, 0.5f}, 0, 0.1f),
                                                   Strike({0.5f, 0.5f}, 1, 0.4f)};
    // Three channels need 30 + 31 + 31 points; only two fit beside one branch.
    const auto composed = ComposeLiveStrikes(strikes, 82);
    ASSERT_EQ(composed.points.size(), 61u + 21u);
    EXPECT_EQ(Strokes(composed.points), 3u);
    // The strongest strike comes first, then the earlier of the tied weaker strikes.
    EXPECT_EQ(composed.points.front(), strikes[2].main_channel.front());
    EXPECT_EQ(composed.points[31], strikes[0].main_channel.front());
    // Branches follow the same order, so the strongest strike keeps its fork.
    EXPECT_EQ(composed.points[62], strikes[2].branches[0].front());
    EXPECT_FLOAT_EQ(composed.pulse, 0.4f);
    EXPECT_EQ(composed.flashes.entries[0].strike_ndc, strikes[2].strike_ndc);
}

TEST(LiveStrikeComposer, OffscreenStrikesKeepTheFlashButSpendNoPoints) {
    ProjectedLiveStrike offscreen = Strike({2.5f, 0.5f}, 4, 0.2f);
    ProjectedLiveStrike behind;
    behind.main_channel.assign(30, kLiveBoltPenUp);
    behind.pulse = 0.05f;
    const ProjectedLiveStrike visible = Strike({0.0f, 0.5f}, 2, 0.1f);
    const std::vector<ProjectedLiveStrike> strikes{offscreen, behind, visible};
    const auto composed = ComposeLiveStrikes(strikes, 96);
    // Only the visible strike is drawn: 30 + 2 * (1 + 20) points.
    ASSERT_EQ(composed.points.size(), 72u);
    EXPECT_EQ(composed.points.front(), visible.main_channel.front());
    EXPECT_EQ(Strokes(composed.points), 3u);
    // The strongest flash comes from the offscreen strike and still lights the scene.
    EXPECT_FLOAT_EQ(composed.pulse, 0.2f);
    EXPECT_EQ(composed.flashes.entries[0].strike_ndc, offscreen.strike_ndc);
}

TEST(LiveStrikeComposer, FlashCentresAreOrderedByPulseThenInputIndex) {
    const std::array strikes{Strike({-0.5f, 0.5f}, 0, 0.2f),
                             Strike({0.0f, 0.5f}, 0, 0.8f),
                             Strike({0.5f, 0.5f}, 0, 0.8f)};
    const auto composed = ComposeLiveStrikes(strikes, 0);
    ASSERT_EQ(composed.flashes.count, strikes.size());
    const std::array<std::size_t, 3> expected{1, 2, 0};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(composed.flashes.entries[i].strike_ndc, strikes[expected[i]].strike_ndc);
        EXPECT_FLOAT_EQ(composed.flashes.entries[i].pulse, strikes[expected[i]].pulse);
        EXPECT_TRUE(composed.flashes.entries[i].onscreen);
    }
    EXPECT_TRUE(composed.points.empty());
}

TEST(LiveStrikeComposer, FlashCapKeepsTheStrongestAndEarlierTies) {
    constexpr auto cap = Luminumbra::Rendering::kMaxLiveStrikeFlashes;
    std::array<ProjectedLiveStrike, cap + 2> strikes{};
    for (std::size_t i = 0; i < strikes.size(); ++i) {
        strikes[i].strike_ndc = {static_cast<float>(i) * 0.1f, 0.0f};
        strikes[i].pulse = 0.2f;
    }
    // A late stronger strike displaces the last retained tie, not the earliest one.
    strikes.back().pulse = 0.9f;
    const auto composed = ComposeLiveStrikes(strikes, 0);
    ASSERT_EQ(composed.flashes.count, cap);
    EXPECT_EQ(composed.flashes.entries[0].strike_ndc, strikes.back().strike_ndc);
    for (std::size_t i = 1; i < cap; ++i) {
        EXPECT_EQ(composed.flashes.entries[i].strike_ndc, strikes[i - 1].strike_ndc);
        EXPECT_FLOAT_EQ(composed.flashes.entries[i].pulse, 0.2f);
    }
}

TEST(LiveStrikeComposer, FlashCandidateSelectionIsBoundedAndKeepsStableTies) {
    using Luminumbra::Rendering::SelectLiveStrikeFlashCandidates;
    constexpr auto cap = Luminumbra::Rendering::kMaxLiveStrikeFlashes;
    EXPECT_TRUE(SelectLiveStrikeFlashCandidates({}).empty());
    const std::array<float, 1> single{0.42f};
    EXPECT_EQ(SelectLiveStrikeFlashCandidates(single), (std::vector<std::size_t>{0}));
    std::array<float, cap + 2> pulses{};
    pulses.fill(0.2f);
    pulses.back() = 0.9f;
    const auto selected = SelectLiveStrikeFlashCandidates(pulses);
    ASSERT_EQ(selected.size(), cap);
    for (std::size_t i = 0; i + 1 < cap; ++i) {
        EXPECT_EQ(selected[i], i);
    }
    EXPECT_EQ(selected.back(), pulses.size() - 1);
    pulses.front() = 1.0f;
    EXPECT_EQ(SelectLiveStrikeFlashCandidates(pulses), selected);
}

TEST(LiveStrikeComposer, BehindCameraStrongestKeepsSentinelAndWeakerVisibleCentre) {
    ProjectedLiveStrike behind;
    behind.pulse = 0.9f;
    const auto visible = Strike({0.6f, 0.2f}, 0, 0.4f);
    const std::array strikes{behind, visible};
    const auto composed = ComposeLiveStrikes(strikes, 96);
    ASSERT_EQ(composed.flashes.count, 2u);
    EXPECT_EQ(composed.flashes.entries[0].strike_ndc, kLiveBoltPenUp);
    EXPECT_FALSE(composed.flashes.entries[0].onscreen);
    EXPECT_FLOAT_EQ(composed.flashes.entries[0].pulse, behind.pulse);
    EXPECT_EQ(composed.flashes.entries[1].strike_ndc, visible.strike_ndc);
    EXPECT_TRUE(composed.flashes.entries[1].onscreen);
    EXPECT_FLOAT_EQ(composed.flashes.entries[1].pulse, visible.pulse);
    EXPECT_EQ(composed.points, visible.main_channel);
}

TEST(LiveStrikeComposer, SingleOnscreenFlashPreservesCentrePulseAndGeometry) {
    for (const glm::vec2 centre :
         {glm::vec2(0.0f, 0.5f), glm::vec2(-1.0f, 1.0f), glm::vec2(1.0f, 1.0f)}) {
        const auto strike = Strike(centre, 0, 0.42f);
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 96);
        ASSERT_EQ(composed.flashes.count, 1u);
        EXPECT_EQ(composed.flashes.entries[0].strike_ndc, strike.strike_ndc);
        EXPECT_FLOAT_EQ(composed.flashes.entries[0].pulse, strike.pulse);
        EXPECT_TRUE(composed.flashes.entries[0].onscreen);
        EXPECT_FLOAT_EQ(composed.pulse, strike.pulse);
        EXPECT_EQ(composed.points, strike.main_channel);
    }
}

TEST(LiveStrikeComposer, OffscreenCentresAreNotClampedIntoTheView) {
    const std::array<glm::vec2, 5> centres{glm::vec2(-1.01f, 0.0f),
                                           glm::vec2(1.01f, 0.0f),
                                           glm::vec2(0.0f, -1.01f),
                                           glm::vec2(0.0f, 1.01f),
                                           kLiveBoltPenUp};
    for (const auto centre : centres) {
        ProjectedLiveStrike strike;
        strike.strike_ndc = centre;
        strike.pulse = 0.4f;
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 0);
        ASSERT_EQ(composed.flashes.count, 1u);
        EXPECT_EQ(composed.flashes.entries[0].strike_ndc, centre);
        EXPECT_FALSE(composed.flashes.entries[0].onscreen);
    }
}

TEST(LiveStrikeComposer, CrossingStrokeIsVisibleAndTiesKeepTheEarlierFlash) {
    ProjectedLiveStrike crossing;
    crossing.main_channel = Stroke({-2.0f, 0.0f}, {2.0f, 0.0f}, 2);
    crossing.strike_ndc = {-2.0f, 0.0f};
    crossing.pulse = 0.1f;
    const ProjectedLiveStrike later = Strike({0.5f, 0.5f}, 0, 0.1f);
    const std::vector<ProjectedLiveStrike> strikes{crossing, later};
    const auto composed = ComposeLiveStrikes(strikes, 96);
    ASSERT_EQ(composed.points.size(), 2u + 1u + 30u);
    EXPECT_EQ(glm::vec2(composed.points[0]), glm::vec2(-1.0f, 0.0f));
    EXPECT_EQ(glm::vec2(composed.points[1]), glm::vec2(1.0f, 0.0f));
    EXPECT_FALSE(IsLiveBoltPenUp(composed.points[0]));
    EXPECT_FALSE(IsLiveBoltPenUp(composed.points[1]));
    EXPECT_EQ(composed.flashes.entries[0].strike_ndc, crossing.strike_ndc);
}

TEST(LiveStrikeComposer, CrossingSegmentsUploadOnlyClippedRealPoints) {
    const std::array<std::array<glm::vec2, 2>, 8> segments{{
        {{{-2.0f, 0.0f}, {2.0f, 0.0f}}},
        {{{2.0f, 0.0f}, {-2.0f, 0.0f}}},
        {{{-3.0f, 0.0f}, {0.0f, 0.0f}}},
        {{{-1000.0f, 0.0f}, {1000.0f, 0.0f}}},
        {{{0.0f, -3.0f}, {0.0f, 3.0f}}},
        {{{0.0f, 3.0f}, {0.0f, -3.0f}}},
        {{{-2.0f, -2.0f}, {2.0f, 2.0f}}},
        {{{-2.0f, 1.0f}, {2.0f, 1.0f}}},
    }};
    for (const auto& segment : segments) {
        ProjectedLiveStrike strike;
        strike.main_channel.assign(segment.begin(), segment.end());
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 2);
        ASSERT_EQ(composed.points.size(), 2u);
        for (const glm::vec2 point : composed.points) {
            // Both the shader's explicit predicate and its former x <= -2 test
            // must distinguish every uploaded real endpoint from a pen-up.
            EXPECT_FALSE(IsLiveBoltPenUp(point));
            EXPECT_GT(point.x, -2.0f);
            EXPECT_GE(point.x, -1.0f);
            EXPECT_LE(point.x, 1.0f);
            EXPECT_GE(point.y, -1.0f);
            EXPECT_LE(point.y, 1.0f);
        }
    }
}

TEST(LiveStrikeComposer, ClippedExcursionsAndPenUpsKeepDisconnectedPiecesSeparate) {
    ProjectedLiveStrike strike;
    strike.main_channel = {{-2.0f, 0.0f},
                           {0.0f, 0.0f},
                           {2.0f, 0.0f},
                           {2.0f, 0.5f},
                           {0.0f, 0.5f},
                           kLiveBoltPenUp,
                           {-2.0f, -0.5f},
                           {2.0f, -0.5f}};
    const std::vector<ProjectedBoltPoint> expected{{-1.0f, 0.0f},
                                                   {0.0f, 0.0f},
                                                   {1.0f, 0.0f},
                                                   kLiveBoltPenUp,
                                                   {1.0f, 0.5f},
                                                   {0.0f, 0.5f},
                                                   kLiveBoltPenUp,
                                                   {-1.0f, -0.5f},
                                                   {1.0f, -0.5f}};
    EXPECT_EQ(ComposeLiveStrikes(std::span(&strike, 1), expected.size()).points, expected);
    // A stroke that grows beyond the budget through clipping is dropped whole.
    EXPECT_TRUE(ComposeLiveStrikes(std::span(&strike, 1), expected.size() - 1).points.empty());
    // A turn outside the view also needs a break when both segments touch the view.
    strike.main_channel = {{0.0f, 0.0f}, {2.0f, 0.0f}, {0.0f, 1.0f}};
    EXPECT_EQ(ComposeLiveStrikes(std::span(&strike, 1), 5).points,
              (std::vector<ProjectedBoltPoint>{
                  {0.0f, 0.0f}, {1.0f, 0.0f}, kLiveBoltPenUp, {1.0f, 0.5f}, {0.0f, 1.0f}}));
    // Overflow rolls back only this stroke, preserving earlier geometry and its flash.
    const ProjectedLiveStrike earlier = Strike({-0.5f, 0.5f}, 0, 0.2f);
    const std::array<ProjectedLiveStrike, 2> strikes{earlier, strike};
    const auto composed = ComposeLiveStrikes(strikes, earlier.main_channel.size() + 5);
    EXPECT_EQ(composed.points, earlier.main_channel);
    EXPECT_FLOAT_EQ(composed.pulse, earlier.pulse);
}

TEST(LiveStrikeComposer, NonFiniteEndpointsDoNotUploadOrJoinAcrossInvalidSegments) {
    const float infinity = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (const glm::vec2 invalid : {glm::vec2(infinity, 0.0f),
                                    glm::vec2(0.0f, -infinity),
                                    glm::vec2(nan, 0.0f),
                                    glm::vec2(0.0f, nan)}) {
        ProjectedLiveStrike strike;
        strike.main_channel = {{0.0f, 0.0f}, invalid};
        EXPECT_TRUE(ComposeLiveStrikes(std::span(&strike, 1), 96).points.empty());
        EXPECT_FALSE(LiveSegmentTouchesView({0.0f, 0.0f}, invalid));
        EXPECT_FALSE(LiveSegmentTouchesView(invalid, {0.0f, 0.0f}));
        strike.main_channel = {{-0.5f, 0.0f}, {0.0f, 0.0f}, invalid, {0.0f, 0.5f}, {0.5f, 0.5f}};
        EXPECT_EQ(ComposeLiveStrikes(std::span(&strike, 1), 96).points,
                  (std::vector<ProjectedBoltPoint>{
                      {-0.5f, 0.0f}, {0.0f, 0.0f}, kLiveBoltPenUp, {0.0f, 0.5f}, {0.5f, 0.5f}}));
    }
}

TEST(LiveStrikeComposer, VisibleBranchOfAnOffscreenChannelIsDrawn) {
    ProjectedLiveStrike offscreen_channel = Strike({0.0f, 0.5f}, 1, 0.1f);
    offscreen_channel.main_channel = Stroke({3.0f, 0.5f}, {3.0f, 0.0f}, 30);
    const std::vector<ProjectedLiveStrike> strikes{offscreen_channel};
    // The channel is rejected for visibility, not capacity, so its fork still shows.
    const auto composed = ComposeLiveStrikes(strikes, 96);
    ASSERT_EQ(composed.points.size(), 20u);
    EXPECT_EQ(composed.points.front(), offscreen_channel.branches[0].front());
    EXPECT_EQ(Strokes(composed.points), 1u);
}

TEST(LiveStrikeComposer, DiagonalStrokesOutsideTheViewSpendNoPoints) {
    // Each segment's bounding box overlaps the view, but the segment passes the corner.
    std::vector<ProjectedLiveStrike> strikes;
    for (int i = 0; i < 3; ++i) {
        ProjectedLiveStrike diagonal;
        diagonal.main_channel = Stroke({0.5f, 1.6f}, {1.6f, 0.5f}, 30);
        diagonal.strike_ndc = {1.6f, 0.5f};
        diagonal.pulse = 0.05f;
        strikes.push_back(diagonal);
    }
    const ProjectedLiveStrike visible = Strike({0.0f, 0.5f}, 0, 0.1f);
    strikes.push_back(visible);
    const auto composed = ComposeLiveStrikes(strikes, 96);
    ASSERT_EQ(composed.points.size(), 30u);
    EXPECT_EQ(composed.points.front(), visible.main_channel.front());
    EXPECT_FALSE(LiveSegmentTouchesView({0.5f, 1.6f}, {1.6f, 0.5f}));
    EXPECT_TRUE(LiveSegmentTouchesView({0.5f, 1.4f}, {1.4f, 0.5f}));
    EXPECT_TRUE(LiveSegmentTouchesView({0.0f, 0.0f}, {0.0f, 0.0f}));
    EXPECT_FALSE(LiveSegmentTouchesView({2.0f, 2.0f}, {2.0f, 2.0f}));
}

TEST(LiveStrikeComposer, GeometrySelectionKeepsTheStrongestStrikesInOrder) {
    const std::vector<float> pulses{0.1f, 0.5f, 0.3f, 0.5f, 0.2f};
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 3), (std::vector<std::size_t>{1, 2, 3}));
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 1), (std::vector<std::size_t>{1}));
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 9), (std::vector<std::size_t>{0, 1, 2, 3, 4}));
    EXPECT_TRUE(SelectLiveStrikeGeometry(pulses, 0).empty());
    EXPECT_TRUE(SelectLiveStrikeGeometry({}, 4).empty());
}

TEST(LiveStrikeComposer, OffscreenCandidatesCannotExhaustTheGeometryCap) {
    std::vector<ProjectedLiveStrike> strikes(48, Strike({2.5f, 0.5f}, 3, 0.8f));
    strikes.push_back(Strike({-0.5f, 0.5f}, 0, 0.4f));
    strikes.push_back(Strike({0.5f, 0.5f}, 0, 0.4f));
    std::vector<float> pulses;
    for (const auto& strike : strikes) {
        pulses.push_back(strike.pulse);
    }
    std::size_t visits = 0;
    const auto visible = [&](std::size_t index) {
        ++visits;
        return Luminumbra::Rendering::LiveStrikeMayBeVisible(strikes[index], {});
    };
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 48, visible), (std::vector<std::size_t>{48, 49}));
    EXPECT_EQ(visits, pulses.size());
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 1, visible), (std::vector<std::size_t>{48}));
    // A visible branch qualifies even when its stronger main channel is offscreen.
    strikes[0].branches[0] = Stroke({0.0f, 0.5f}, {0.2f, 0.0f}, 4);
    EXPECT_EQ(SelectLiveStrikeGeometry(pulses, 2, visible), (std::vector<std::size_t>{0, 48}));
    visits = 0;
    EXPECT_TRUE(SelectLiveStrikeGeometry(pulses, 0, visible).empty());
    EXPECT_TRUE(SelectLiveStrikeGeometry({}, 48, visible).empty());
    EXPECT_EQ(visits, 0u);
    strikes.resize(48);
    strikes[0].branches.clear();
    pulses.resize(48);
    EXPECT_TRUE(SelectLiveStrikeGeometry(pulses, 48, visible).empty());
}

TEST(LiveStrikeComposer, GlowOutsideEveryEdgeSurvivesSelectionAndClipping) {
    for (const float aspect : {0.5f, 1.0f, 2.0f}) {
        const auto margin = Luminumbra::Rendering::LiveBoltViewMargin(0.010f, 0.034f, aspect);
        EXPECT_NEAR(margin.y, 0.0318f, 0.000001f);
        EXPECT_NEAR(margin.x, margin.y / aspect, 0.000001f);
        for (const float sign : {-1.0f, 1.0f}) {
            for (const bool horizontal : {false, true}) {
                const float edge = sign * (1.0f + (horizontal ? margin.y : margin.x) * 0.5f);
                ProjectedLiveStrike strike;
                strike.main_channel = horizontal ? Stroke({-2.0f, edge}, {2.0f, edge}, 2)
                                                 : Stroke({edge, -2.0f}, {edge, 2.0f}, 2);
                const auto span = std::span(&strike, 1);
                EXPECT_TRUE(ComposeLiveStrikes(span, 2).points.empty());
                EXPECT_TRUE(Luminumbra::Rendering::LiveStrikeMayBeVisible(strike, margin));
                const auto composed = ComposeLiveStrikes(span, 2, margin);
                ASSERT_EQ(composed.points.size(), 2u);
                for (const auto point : composed.points) {
                    EXPECT_LE(std::abs(point.x), 1.0f + margin.x);
                    EXPECT_LE(std::abs(point.y), 1.0f + margin.y);
                    EXPECT_FALSE(IsLiveBoltPenUp(point));
                }
                EXPECT_TRUE(ComposeLiveStrikes(span, 1, margin).points.empty());
                const float outside = sign * (1.0f + (horizontal ? margin.y : margin.x) * 2.0f);
                strike.main_channel = horizontal ? Stroke({-0.5f, outside}, {0.5f, outside}, 2)
                                                 : Stroke({outside, -0.5f}, {outside, 0.5f}, 2);
                EXPECT_FALSE(Luminumbra::Rendering::LiveStrikeMayBeVisible(strike, margin));
                EXPECT_TRUE(ComposeLiveStrikes(span, 2, margin).points.empty());
            }
        }
    }
}

TEST(LiveStrikeComposer, ExpandedBoundsNeverReachThePenUpMarker) {
    const float infinity = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (const auto margin : {glm::vec2(1.0f),
                              glm::vec2(infinity),
                              glm::vec2(-1.0f),
                              glm::vec2(nan),
                              glm::vec2(1000.0f, 0.0f)}) {
        ProjectedLiveStrike strike;
        strike.main_channel = {{-4.0f, -4.0f}, {4.0f, 4.0f}};
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 2, margin);
        ASSERT_EQ(composed.points.size(), 2u);
        for (const auto point : composed.points) {
            EXPECT_GT(point.x, kLiveBoltPenUp.x);
            EXPECT_GT(point.y, kLiveBoltPenUp.y);
            EXPECT_LE(std::abs(point.x), 2.0f);
            EXPECT_LE(std::abs(point.y), 2.0f);
        }
        strike.main_channel = {kLiveBoltPenUp, {0.0f, 0.0f}};
        EXPECT_TRUE(ComposeLiveStrikes(std::span(&strike, 1), 2, margin).points.empty());
    }
    for (const float aspect : {0.0f, -1.0f, std::numeric_limits<float>::min(), infinity, nan}) {
        const auto margin = Luminumbra::Rendering::LiveBoltViewMargin(infinity, infinity, aspect);
        EXPECT_GE(margin.x, 0.0f);
        EXPECT_LE(margin.x, 1.0f);
        EXPECT_GE(margin.y, 0.0f);
        EXPECT_LE(margin.y, 1.0f);
    }
    EXPECT_GT(Luminumbra::Rendering::LiveBoltViewMargin(0.0f, 0.0f, 1.0f).y, 0.0f);
    glm::vec2 a{0.0f, 0.0f};
    glm::vec2 b{infinity, 0.0f};
    EXPECT_FALSE(Luminumbra::Rendering::ClipLiveSegmentToView(a, b, {1.0f, 1.0f}));
    EXPECT_EQ(a, glm::vec2(0.0f));
    EXPECT_EQ(b.x, infinity);
}

TEST(LiveStrikeThunder, CueGainIsBoundedDeterministicAndMonotonic) {
    using Luminumbra::Client::ThunderCueGain;
    EXPECT_FLOAT_EQ(ThunderCueGain(1.0f, 0.0f), 1.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(0.5f, 600.0f), 0.25f);
    EXPECT_LT(ThunderCueGain(0.5f, 600.0f), ThunderCueGain(1.0f, 0.0f));
    for (const float magnitude : {-1.0f, 0.0f, 0.2f, 0.5f, 1.0f, 2.0f}) {
        float previous = 1.0f;
        for (const float distance :
             {-1.0f, 0.0f, 100.0f, 600.0f, 10000.0f, std::numeric_limits<float>::max()}) {
            const float gain = ThunderCueGain(magnitude, distance);
            EXPECT_GE(gain, 0.0f);
            EXPECT_LE(gain, 1.0f);
            EXPECT_LE(gain, previous);
            EXPECT_EQ(gain, ThunderCueGain(magnitude, distance));
            EXPECT_LE(gain, ThunderCueGain(magnitude + 0.1f, distance));
            previous = gain;
        }
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    EXPECT_FLOAT_EQ(ThunderCueGain(nan, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(1.0f, nan), 0.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(1.0f, infinity), 0.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(infinity, 0.0f), 1.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(-infinity, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(ThunderCueGain(1.0f, -infinity), 1.0f);
}

TEST(LiveStrikeComposer, EmptyInputAndTinyCapacityDrawNothing) {
    const auto empty = ComposeLiveStrikes({}, 96);
    EXPECT_TRUE(empty.points.empty());
    EXPECT_FLOAT_EQ(empty.pulse, 0.0f);
    EXPECT_EQ(empty.flashes.count, 0u);
    const std::vector<ProjectedLiveStrike> strikes{Strike({0.0f, 0.5f}, 1, 0.3f)};
    // The 20-point branch would fit, but its 30-point channel does not.
    const auto tiny = ComposeLiveStrikes(strikes, 25);
    EXPECT_TRUE(tiny.points.empty());
    EXPECT_FLOAT_EQ(tiny.pulse, 0.3f);
    const auto none = ComposeLiveStrikes(strikes, 0);
    EXPECT_TRUE(none.points.empty());
}

} // namespace

TEST(LightningBoltDepth, ProjectionAndClippingPreserveReciprocalViewDepth) {
    using namespace Luminumbra::Rendering;
    LightningBoltGeometry bolt;
    bolt.main_channel = {{6.0f, 5.0f, 18.0f}, {26.0f, 5.0f, 12.0f}};
    bolt.branches = {{{10.0f, 5.0f, 16.0f}, {10.0f, 7.0f, 16.0f}}};
    const auto view = glm::translate(glm::mat4(1), glm::vec3(-10, -5, -20));
    bolt.ground_point = bolt.main_channel.back();
    for (float far_plane : {3200.0f, 17408.0f}) {
        const auto projection = ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, far_plane);
        const auto strike = ProjectLightningBolt(bolt, projection * view, 0.7f);
        ASSERT_EQ(strike.main_channel.size(), 2u);
        EXPECT_FLOAT_EQ(strike.main_channel[0].inverse_depth, 0.5f);
        EXPECT_FLOAT_EQ(strike.main_channel[1].inverse_depth, 0.125f);
        EXPECT_NEAR(strike.main_channel[0].x, -2.0f, 0.00001f);
        EXPECT_NEAR(strike.main_channel[1].x, 2.0f, 0.00001f);
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 96);
        ASSERT_EQ(composed.points.size(), 5u);
        EXPECT_NEAR(composed.points[0].inverse_depth, 0.40625f, 0.000001f);
        EXPECT_NEAR(composed.points[1].inverse_depth, 0.21875f, 0.000001f);
        EXPECT_TRUE(IsLiveBoltPenUp(composed.points[2]));
        EXPECT_FLOAT_EQ(composed.points[2].inverse_depth, 0.0f);
        EXPECT_FLOAT_EQ(composed.points[3].inverse_depth, 0.25f);
        EXPECT_FLOAT_EQ(composed.points[4].inverse_depth, 0.25f);
        EXPECT_FLOAT_EQ(composed.pulse, 0.7f);
        EXPECT_EQ(composed.flashes.entries[0].strike_ndc, strike.strike_ndc);
        EXPECT_TRUE(ComposeLiveStrikes(std::span(&strike, 1), 1).points.empty());
    }
}

TEST(LightningBoltDepth, InvalidProjectionAndUnavailableDepthDoNotBridgeStrokes) {
    using namespace Luminumbra::Rendering;
    const auto projection = ReversedZPerspective(glm::radians(90.0f), 1.0f, 0.1f, 3200.0f);
    for (float z : {0.0f,
                    1.0f,
                    -std::numeric_limits<float>::denorm_min(),
                    std::numeric_limits<float>::infinity(),
                    std::numeric_limits<float>::quiet_NaN()}) {
        LightningBoltGeometry bolt;
        bolt.main_channel = {{-1, 0, -2}, {0, 0, z}, {1, 0, -2}};
        const auto strike = ProjectLightningBolt(bolt, projection, 1.0f);
        EXPECT_TRUE(ComposeLiveStrikes(std::span(&strike, 1), 96).points.empty());
        EXPECT_FLOAT_EQ(strike.main_channel[1].inverse_depth, 0.0f);
    }
    for (float depth : {0.0f,
                        -1.0f,
                        std::numeric_limits<float>::infinity(),
                        std::numeric_limits<float>::quiet_NaN()}) {
        ProjectedLiveStrike strike;
        strike.main_channel = {ProjectedBoltPoint({-2, 0}, depth),
                               ProjectedBoltPoint({2, 0}, 0.5f)};
        const auto composed = ComposeLiveStrikes(std::span(&strike, 1), 2);
        ASSERT_EQ(composed.points.size(), 2u);
        EXPECT_FLOAT_EQ(composed.points[0].inverse_depth, 0.0f);
        EXPECT_FLOAT_EQ(composed.points[1].inverse_depth, 0.0f);
        strike.main_channel = {ProjectedBoltPoint({-0.8f, 0}, 0.5f),
                               ProjectedBoltPoint({-0.4f, 0}, depth),
                               ProjectedBoltPoint({0.4f, 0}, 0.5f),
                               ProjectedBoltPoint({0.8f, 0}, 0.5f)};
        const auto recovered = ComposeLiveStrikes(std::span(&strike, 1), 96);
        ASSERT_EQ(recovered.points.size(), 6u);
        EXPECT_TRUE(IsLiveBoltPenUp(recovered.points[3]));
        EXPECT_FLOAT_EQ(recovered.points[4].inverse_depth, 0.5f);
        EXPECT_FLOAT_EQ(recovered.points[5].inverse_depth, 0.5f);
    }
    ProjectedLiveStrike degenerate;
    degenerate.main_channel = {ProjectedBoltPoint({0, 0}, 0.5f), ProjectedBoltPoint({0, 0}, 0.25f)};
    const auto composed = ComposeLiveStrikes(std::span(&degenerate, 1), 2);
    ASSERT_EQ(composed.points.size(), 2u);
    EXPECT_FLOAT_EQ(composed.points[0].inverse_depth, 0.5f);
    EXPECT_FLOAT_EQ(composed.points[1].inverse_depth, 0.25f);
}
