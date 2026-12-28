// Sounds of other players' bodies from the states the network delivers.
//
// Red: a late, repeated or missing state repeats a step, or a far or gone player is heard.

#include "luminumbra_client/player/RemoteBodySounds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

namespace {
using namespace luminumbra::body;
using Luminumbra::Client::RemoteBodySounds;

constexpr float kTick = 1.0f / 30.0f;

std::vector<BodyState> Walk(std::uint64_t id, std::size_t count, std::int64_t x_mm = 0) {
    BodyState state;
    state.key = {BodyKind::Avatar, id, 1};
    state.session_epoch = 3;
    state.tick = 1;
    state.gait = 1;
    state.support.kind = SupportKind::Terrain;
    state.velocity_mm_s = {0, 0, 3600};
    state.position_mm[0] = x_mm;
    std::vector<BodyState> states{state};
    while (states.size() < count) {
        ++state.tick;
        state.gait_phase = static_cast<std::uint16_t>(state.gait_phase + 3276);
        state.position_mm[2] += 120;
        states.push_back(state);
    }
    return states;
}

std::size_t Steps(const std::vector<BodySoundEvent>& events) {
    return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [](const auto& e) {
        return e.id.kind == BodySoundKind::Footstep;
    }));
}

std::size_t StepsOneByOne(RemoteBodySounds& sounds, const std::vector<BodyState>& states) {
    std::size_t steps = 0;
    for (const auto& state : states)
        steps += Steps(sounds.Observe({&state, 1}, {}, kTick).events.play);
    return steps;
}
} // namespace

TEST(RemoteBodySounds, EveryPlayerStepsOnceHoweverTheStatesArrive) {
    const auto states = Walk(1, 61);
    RemoteBodySounds one_by_one;
    const std::size_t steps = StepsOneByOne(one_by_one, states);
    EXPECT_GE(steps, 4u);

    // In bursts, out of order and repeated.
    RemoteBodySounds bursts;
    std::size_t heard = 0;
    for (std::size_t first = 0; first < states.size(); first += 5) {
        std::vector<BodyState> burst(
            states.begin() + static_cast<std::ptrdiff_t>(first),
            states.begin() + static_cast<std::ptrdiff_t>(std::min(first + 5, states.size())));
        std::reverse(burst.begin(), burst.end());
        burst.push_back(burst.front());
        heard += Steps(bursts.Observe(burst, {}, 5 * kTick).events.play);
    }
    EXPECT_EQ(heard, steps);

    // Two players at once.
    RemoteBodySounds both;
    const auto other = Walk(2, 61, 4'000);
    heard = 0;
    for (std::size_t i = 0; i < states.size(); ++i) {
        const std::vector<BodyState> tick{states[i], other[i]};
        const auto update = both.Observe(tick, {}, kTick);
        EXPECT_EQ(update.present.size(), 2u);
        heard += Steps(update.events.play);
    }
    EXPECT_EQ(heard, 2 * steps);
}

TEST(RemoteBodySounds, NothingIsInventedAcrossAGap) {
    const auto states = Walk(1, 61);
    RemoteBodySounds sounds;
    (void)sounds.Observe({&states[0], 1}, {}, kTick);
    // Forty states were lost. Nobody knows which steps they held.
    EXPECT_TRUE(sounds.Observe({&states[41], 1}, {}, kTick).events.play.empty());
    const std::vector<BodyState> rest(states.begin() + 42, states.end());
    EXPECT_GE(StepsOneByOne(sounds, rest), 1u) << "it continues after the gap";
}

TEST(RemoteBodySounds, OnlyNearBodiesAreHeardAndOnlyTheNearestEight) {
    RemoteBodySounds far;
    EXPECT_EQ(StepsOneByOne(far, Walk(1, 61, 60'000)), 0u);

    RemoteBodySounds crowd;
    std::vector<BodyState> states;
    for (std::uint64_t id = 1; id <= 12; ++id)
        states.push_back(Walk(id, 1, static_cast<std::int64_t>(id) * 1'000).front());
    const auto update = crowd.Observe(states, {}, kTick);
    ASSERT_EQ(update.present.size(), RemoteBodySounds::kMaxBodies);
    EXPECT_EQ(update.present.front().key.id, 1u);
    EXPECT_EQ(update.present.back().key.id, 8u);
}

TEST(RemoteBodySounds, ABodyWithoutNewStatesGoesQuiet) {
    RemoteBodySounds sounds;
    const auto states = Walk(1, 1);
    EXPECT_EQ(sounds.Observe(states, {}, kTick).present.size(), 1u);
    EXPECT_EQ(sounds.Observe({}, {}, 0.3f).present.size(), 1u) << "one late packet is no silence";
    EXPECT_TRUE(sounds.Observe({}, {}, 0.3f).present.empty());
    EXPECT_TRUE(sounds.Observe({}, {}, 0.3f).events.play.empty());
}

TEST(RemoteBodySounds, EveryTickOfEveryOtherPlayerIsCollected) {
    BodyRegistry roster;
    for (std::uint64_t id = 1; id <= 3; ++id)
        ASSERT_TRUE(roster.Add(BodyEntry(Walk(id, 1).front(), {})));
    const BodyKey own{BodyKind::Avatar, 2, 1};
    std::vector<BodyState> states;
    Luminumbra::Client::HearOtherPlayers(roster, own, states);
    Luminumbra::Client::HearOtherPlayers(roster, own, states);
    ASSERT_EQ(states.size(), 4u) << "two ticks in one frame";
    for (const auto& state : states)
        EXPECT_NE(state.key, own);

    for (int tick = 0; tick < 5'000; ++tick)
        Luminumbra::Client::HearOtherPlayers(roster, own, states);
    EXPECT_LE(states.size(), 1'100u) << "a long catch-up does not pile up";
}
