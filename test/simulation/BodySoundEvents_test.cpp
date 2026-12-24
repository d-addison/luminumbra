// Body sound events and their event-ID matching, without an audio device.
//
// Red: a correction or replay repeats a step, an airborne tick steps, or a
// gait, stance, medium or action has no cue. Green: one sound per contact.

#include "luminumbra_client/player/BodySounds.h"
#include "luminumbra_common/animation/ActionPose.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/body/TraversalAdmission.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace {
using namespace luminumbra::body;
using Luminumbra::Client::BodySoundTimeline;
using Luminumbra::Client::BodySoundUpdate;
using Luminumbra::Client::StrikesSurface;

BodyState Ground(std::uint64_t tick = 1) {
    BodyState state;
    state.key = {BodyKind::Avatar, 7, 1};
    state.session_epoch = 3;
    state.tick = tick;
    state.gait = 1;
    state.support.kind = SupportKind::Terrain;
    state.velocity_mm_s = {0, 0, 3600};
    return state;
}

BodyState Next(const BodyState& previous, std::uint16_t phase = 3276) {
    auto state = previous;
    ++state.tick;
    state.gait_phase = static_cast<std::uint16_t>(state.gait_phase + phase);
    state.position_mm[2] += 120;
    return state;
}

std::vector<BodySoundEvent> Between(const BodyState& a, const BodyState& b) {
    std::vector<BodySoundEvent> out;
    CollectBodySounds(a, b, out);
    return out;
}

std::vector<BodyState> Walk(std::size_t count) {
    std::vector<BodyState> states{Ground()};
    while (states.size() < count)
        states.push_back(Next(states.back()));
    return states;
}

void Set(BodyState& state, GroundAction action, std::uint64_t start) {
    state.action_id = static_cast<std::uint32_t>(action);
    state.action_start_tick = start;
}

TEST(BodySoundEvents, OneContactPerHalfStrideAndNoneInTheAir) {
    auto before = Ground();
    before.gait_phase = 32000;
    auto after = Next(before);
    const auto step = Between(before, after);
    ASSERT_EQ(step.size(), 1u);
    EXPECT_EQ(step[0].id.kind, BodySoundKind::Footstep);
    EXPECT_EQ(step[0].id.detail, 1);
    EXPECT_EQ(step[0].id.tick, 2u);
    EXPECT_EQ(step[0].speed_mm_s, 3600u);

    after.support = {};
    EXPECT_TRUE(Between(before, after).empty());
    before.support = {};
    EXPECT_TRUE(Between(before, after).empty());

    auto idle = Ground();
    EXPECT_TRUE(Between(idle, Next(idle, 0)).empty());
}

TEST(BodySoundEvents, LandingReplacesTheStepAndAStairGapDoesNot) {
    auto before = Ground();
    before.support = {};
    before.gait_phase = 32000;
    before.velocity_mm_s[1] = -4000;
    auto after = Next(before);
    after.support.kind = SupportKind::Terrain;
    after.velocity_mm_s[1] = 0;
    const auto landing = Between(before, after);
    ASSERT_EQ(landing.size(), 1u);
    EXPECT_EQ(landing[0].id.kind, BodySoundKind::Land);
    EXPECT_EQ(landing[0].speed_mm_s, 4000u);

    before.velocity_mm_s[1] = -327;
    EXPECT_TRUE(Between(before, after).empty());
}

TEST(BodySoundEvents, JumpImpactStanceMediumStrokeAndAction) {
    const auto only = [](const BodyState& a, const BodyState& b) {
        const auto events = Between(a, b);
        EXPECT_EQ(events.size(), 1u);
        return events.empty() ? BodySoundEvent{} : events.front();
    };
    const auto base = Ground(29);
    auto next = Next(base, 0);
    next.support = {};
    next.velocity_mm_s[1] = 5000;
    EXPECT_EQ(only(base, next).id.kind, BodySoundKind::Jump);

    next = Next(base, 0);
    next.velocity_mm_s[2] = 0;
    EXPECT_EQ(only(base, next).id.kind, BodySoundKind::Impact);

    next = Next(base, 0);
    next.posture = 1;
    EXPECT_EQ(only(base, next).id.kind, BodySoundKind::Stance);

    next = Next(base, 0);
    next.medium = static_cast<std::uint8_t>(SurfaceMode::Wade);
    EXPECT_EQ(only(base, next).id.kind, BodySoundKind::Medium);

    auto swim = base;
    swim.medium = static_cast<std::uint8_t>(SurfaceMode::Swim);
    EXPECT_EQ(only(swim, Next(swim, 0)).id.kind, BodySoundKind::Stroke);

    next = Next(base, 0);
    Set(next, GroundAction::Slide, next.tick);
    const auto start = only(base, next);
    EXPECT_EQ(start.id.kind, BodySoundKind::ActionStart);
    EXPECT_EQ(start.action, BodySoundAction::Slide);
    auto again = Next(next, 0);
    Set(again, GroundAction::Slide, again.tick);
    EXPECT_EQ(Between(next, again).size(), 2u) << "a restarted action ends and starts";
}

TEST(BodySoundEvents, OnlyNeighbourTicksOfOneBodyCount) {
    auto before = Ground();
    before.gait_phase = 32000;
    auto after = Next(before);
    ++after.tick;
    EXPECT_TRUE(Between(before, after).empty());
    after = Next(before);
    ++after.session_epoch;
    EXPECT_TRUE(Between(before, after).empty());
    after = Next(before);
    ++after.key.generation;
    EXPECT_TRUE(Between(before, after).empty());
}

TEST(BodySoundEvents, EveryGaitStanceMediumAndActionHasACue) {
    std::set<std::string> cues;
    for (int kind = 0; kind < static_cast<int>(BodySoundKind::Count); ++kind)
        for (std::uint8_t gait = 0; gait < kBodySoundGaits; ++gait)
            for (std::uint8_t posture = 0; posture < kBodySoundPostures; ++posture)
                for (std::uint8_t medium = 0; medium < kBodySoundMediums; ++medium)
                    for (int action = 1; action < static_cast<int>(BodySoundAction::Unknown);
                         ++action) {
                        BodySoundEvent event;
                        event.id.kind = static_cast<BodySoundKind>(kind);
                        event.gait = gait;
                        event.posture = posture;
                        event.medium = medium;
                        event.action = static_cast<BodySoundAction>(action);
                        if (event.id.kind == BodySoundKind::Stance)
                            event.id.detail = posture;
                        else if (event.id.kind == BodySoundKind::Medium)
                            event.id.detail = medium;
                        const auto cue = BodySoundCue(event);
                        ASSERT_FALSE(cue.empty()) << kind << ' ' << int(gait) << ' ' << int(posture)
                                                  << ' ' << int(medium) << ' ' << action;
                        cues.emplace(cue);
                    }
    EXPECT_EQ(cues.size(), 39u);

    BodySoundEvent unmapped;
    unmapped.gait = kBodySoundGaits;
    EXPECT_TRUE(BodySoundCue(unmapped).empty());
    unmapped.id.kind = BodySoundKind::ActionStart;
    unmapped.action = BodySoundAction::Unknown;
    EXPECT_TRUE(BodySoundCue(unmapped).empty());

    // Every value the simulation can store resolves to a mapped action.
    BodyState state;
    for (std::uint32_t id = 1; id <= static_cast<std::uint32_t>(GroundAction::Downed); ++id) {
        state.action_id = id;
        EXPECT_NE(SoundAction(state), BodySoundAction::Unknown) << id;
    }
    ++state.action_id;
    EXPECT_EQ(SoundAction(state), BodySoundAction::Unknown);
    state.modules.push_back({9, kTraversalSchema, std::vector<std::uint8_t>(kTraversalBytes)});
    for (const auto action :
         {Traversal::Vault, Traversal::Mantle, Traversal::Ladder, Traversal::Climb}) {
        state.modules[0].bytes[0] = static_cast<std::uint8_t>(action);
        EXPECT_NE(SoundAction(state), BodySoundAction::Unknown) << int(action);
    }
}

TEST(BodySoundTimeline, OnlyFeetAndLandingsStrikeTheSurface) {
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(BodySoundKind::Count); ++i) {
        BodySoundEvent event;
        event.id.kind = static_cast<BodySoundKind>(i);
        EXPECT_EQ(StrikesSurface(event), i == 0 || event.id.kind == BodySoundKind::Land) << +i;
    }
    // Steps follow the gait phase: 61 ticks at 3276 of 65536 pass six half strides.
    BodySoundTimeline timeline;
    std::ptrdiff_t steps = 0;
    for (const auto& state : Walk(62)) {
        const auto heard = timeline.Observe({&state, 1});
        steps += std::count_if(heard.play.begin(), heard.play.end(), StrikesSurface);
    }
    EXPECT_EQ(steps, 6);
}

TEST(BodySoundTimeline, ReplayAndRedeliveryPlayNothingTwice) {
    const auto states = Walk(100);
    BodySoundTimeline live;
    std::vector<BodySoundEvent> heard;
    for (const auto& state : states) {
        auto update = live.Observe({&state, 1});
        heard.insert(heard.end(), update.play.begin(), update.play.end());
        EXPECT_TRUE(live.Observe({&state, 1}).play.empty());
    }
    std::vector<BodySoundEvent> all;
    for (std::size_t i = 1; i < states.size(); ++i)
        CollectBodySounds(states[i - 1], states[i], all);
    EXPECT_FALSE(all.empty());
    EXPECT_EQ(heard, all);
    EXPECT_TRUE(live.Observe(states).play.empty());
}

TEST(BodySoundTimeline, ACorrectionThatMovesAContactIsNotASecondStep) {
    // The contact falls on tick 12. The corrected walk is one tick slower.
    auto predicted = Walk(14);
    BodySoundTimeline sounds;
    (void)sounds.Observe({predicted.data(), 1});
    std::size_t steps = 0;
    for (const auto& state : predicted)
        steps += sounds.Observe({&state, 1}).play.size();
    ASSERT_EQ(steps, 1u);

    for (const bool whole : {true, false}) {
        auto corrected = std::vector<BodyState>(predicted.begin(), predicted.begin() + 5);
        corrected.push_back(Next(corrected.back(), whole ? 0 : 1));
        while (corrected.size() < 22)
            corrected.push_back(Next(corrected.back()));
        if (whole) {
            const auto update = sounds.Observe(std::span(corrected).first(14));
            EXPECT_TRUE(update.play.empty());
            EXPECT_TRUE(update.fade.empty());
        } else {
            // Back to the prediction, then the replay arrives one tick at a time.
            EXPECT_TRUE(sounds.Observe(predicted).play.empty());
            for (std::size_t i = 5; i < 14; ++i)
                EXPECT_TRUE(sounds.Observe({&corrected[i], 1}).play.empty()) << i;
        }
    }
}

TEST(BodySoundTimeline, ANewContactInACorrectionPlaysOnceUnlessItIsStale) {
    auto still = std::vector<BodyState>{Ground()};
    while (still.size() < 20)
        still.push_back(Next(still.back(), 0));
    for (const std::size_t at : {std::size_t{17}, std::size_t{5}}) {
        BodySoundTimeline sounds;
        (void)sounds.Observe(still);
        auto corrected = still;
        for (std::size_t i = at; i < corrected.size(); ++i)
            corrected[i].gait_phase = 40000;
        corrected[at - 1].gait_phase = 32000;
        const auto update = sounds.Observe(corrected);
        EXPECT_EQ(update.play.size(), at == 17 ? 1u : 0u);
        EXPECT_TRUE(sounds.Observe(corrected).play.empty());
    }
}

TEST(BodySoundTimeline, ARejectedActionFadesOnceAndDoesNotReturn) {
    auto states = std::vector<BodyState>{Ground()};
    while (states.size() < 6)
        states.push_back(Next(states.back(), 0));
    auto sliding = states;
    for (std::size_t i = 3; i < sliding.size(); ++i)
        Set(sliding[i], GroundAction::Slide, sliding[3].tick);

    BodySoundTimeline sounds;
    (void)sounds.Observe({states.data(), 1});
    auto update = sounds.Observe(sliding);
    ASSERT_EQ(update.play.size(), 1u);
    const auto id = update.play[0].id;
    update = sounds.Observe(states);
    EXPECT_TRUE(update.play.empty());
    ASSERT_EQ(update.fade.size(), 1u);
    EXPECT_EQ(update.fade[0], id);
    EXPECT_TRUE(sounds.Observe(states).fade.empty());
    update = sounds.Observe(sliding);
    EXPECT_TRUE(update.play.empty());
    EXPECT_TRUE(update.fade.empty());
}

TEST(BodySoundTimeline, AMovedActionFadesUnderTheIdItStartedWith) {
    auto states = std::vector<BodyState>{Ground()};
    while (states.size() < 8)
        states.push_back(Next(states.back(), 0));
    const auto slide_from = [&](std::size_t first) {
        auto sliding = states;
        for (std::size_t i = first; i < sliding.size(); ++i)
            Set(sliding[i], GroundAction::Slide, sliding[first].tick);
        return sliding;
    };
    BodySoundTimeline sounds;
    (void)sounds.Observe({states.data(), 1});
    const auto played = sounds.Observe(slide_from(3)).play;
    ASSERT_EQ(played.size(), 1u);
    EXPECT_TRUE(sounds.Observe(slide_from(5)).play.empty()); // The same slide, two ticks later.
    const auto update = sounds.Observe(states);
    ASSERT_EQ(update.fade.size(), 1u);
    EXPECT_EQ(update.fade[0], played[0].id); // The mixer knows no other id.
}

TEST(BodySoundTimeline, ANewSessionOrGapStartsSilent) {
    const auto states = Walk(12);
    BodySoundTimeline sounds;
    (void)sounds.Observe({states.data(), 1});
    EXPECT_TRUE(sounds.Observe({&states[11], 1}).play.empty()) << "gap";
    auto other = Next(states[11]);
    ++other.session_epoch;
    EXPECT_TRUE(sounds.Observe({&other, 1}).play.empty());
}
} // namespace
