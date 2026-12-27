// What the world asks the sound engine for, with generated signals only.
//
// Red: a contact names the wrong surface, plays twice, an unknown surface passes
// unnoticed, or a sound outlives the state it came from.

#include "audio/SoundClips.h"
#include "audio/WildSounds.h"
#include "audio/WorldSounds.h"
#include "luminumbra_common/animation/ActionPose.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/body/TraversalAdmission.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <numbers>
#include <set>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
using Luminumbra::MaterialType;
namespace body = luminumbra::body;

namespace {

const Luminumbra::Materials::PhysicalMaterialRegistry& Materials() {
    static const auto registry = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        LUMINUMBRA_TEST_SOURCE_DIR "/data/common/physical_materials.json");
    return registry;
}

// Noise under each name: loops for sustained sounds, clicks for the rest.
SoundLibrary Library(const std::set<std::string>& loops, const std::set<std::string>& clicks) {
    std::string json = R"({"schema": "luminumbra.sound_events.v1", "events": {)";
    const auto add = [&](const std::string& name, const char* synth) {
        json += (json.back() == '{' ? "\"" : ",\"") + name +
                R"(": {"role": "impact", "max_instances": 16, "layers": [{"synth": )" + synth +
                "}]}";
    };
    for (const auto& name : loops)
        add(name, R"({"kind": "noise", "low_hz": 100, "high_hz": 2000})");
    for (const auto& name : clicks)
        add(name,
            R"({"kind": "impact", "modes": [{"hz": 400, "decay_s": 0.3, "gain": 1}], "noise": 0.1})");
    return SoundLibrary::Parse(json + "}}");
}

SoundMixer Mixer(const std::set<std::string>& loops, const std::set<std::string>& clicks) {
    SoundMixerConfig config;
    config.library = Library(loops, clicks);
    config.telemetry = true;
    return SoundMixer(std::move(config));
}

// Names of the events that reached the output in the next `blocks` blocks.
std::set<std::string> Heard(SoundMixer& mixer, int blocks = 4) {
    std::set<std::string> names;
    std::vector<float> out(960);
    for (int i = 0; i < blocks; ++i) {
        mixer.Update(0.01f);
        std::fill(out.begin(), out.end(), 0.0f);
        mixer.MixInto(out);
        for (const auto& voice : mixer.Rendered())
            if (voice.handle)
                names.insert(mixer.Library().Events()[voice.event].name);
    }
    return names;
}

body::BodySoundEvent Event(body::BodySoundKind kind, std::uint32_t speed = 3'600) {
    body::BodySoundEvent event;
    event.id.key = {body::BodyKind::Avatar, 7, 1};
    event.id.tick = 40;
    event.id.kind = kind;
    event.gait = 1;
    event.speed_mm_s = speed;
    return event;
}

body::BodyState Standing() {
    body::BodyState state;
    state.key = {body::BodyKind::Avatar, 7, 1};
    state.support.kind = body::SupportKind::Terrain;
    state.stamina = 10'000;
    return state;
}

const WorldSound* Find(const std::vector<WorldSound>& sounds, std::string_view event) {
    const auto it = std::find_if(
        sounds.begin(), sounds.end(), [&](const auto& sound) { return sound.event == event; });
    return it == sounds.end() ? nullptr : &*it;
}

float Intensity(const WorldSound& sound) {
    return sound.state.parameters[static_cast<std::size_t>(SoundParameter::Intensity)];
}
float Wetness(const WorldSound& sound) {
    return sound.state.parameters[static_cast<std::size_t>(SoundParameter::Wetness)];
}

constexpr glm::vec3 kAt{3.0f, 2.0f, -5.0f};

std::set<std::string> BodyCueNames() {
    std::set<std::string> names;
    for (int kind = 0; kind < static_cast<int>(body::BodySoundKind::Count); ++kind)
        for (std::uint8_t gait = 0; gait < body::kBodySoundGaits; ++gait)
            for (std::uint8_t medium = 0; medium < body::kBodySoundMediums; ++medium)
                for (int action = 1; action < static_cast<int>(body::BodySoundAction::Unknown);
                     ++action)
                    for (std::uint8_t detail = 0; detail < body::kBodySoundPostures; ++detail)
                        for (const std::uint32_t speed : {1'000u, 9'000u}) {
                            auto event = Event(static_cast<body::BodySoundKind>(kind), speed);
                            event.gait = gait;
                            event.medium = medium;
                            event.action = static_cast<body::BodySoundAction>(action);
                            event.id.detail =
                                event.id.kind == body::BodySoundKind::Medium ? medium : detail;
                            const auto sounds = BodyEventSounds(event, {"stone"}, kAt);
                            EXPECT_FALSE(sounds.empty()) << kind << ' ' << action;
                            for (const auto& sound : sounds)
                                if (sound.contact == SurfaceContact::None)
                                    names.insert(sound.event);
                        }
    return names;
}

} // namespace

TEST(WorldSounds, AStepAsksForItsMaterialPlaceStrengthAndGait) {
    const auto walk = BodyEventSounds(Event(body::BodySoundKind::Footstep), {"stone", 0.25f}, kAt);
    ASSERT_EQ(walk.size(), 2u);
    EXPECT_EQ(walk[0].material, "stone");
    EXPECT_EQ(walk[0].contact, SurfaceContact::Footstep);
    EXPECT_EQ(walk[0].state.position, kAt);
    EXPECT_FLOAT_EQ(Intensity(walk[0]), 0.6f);
    EXPECT_FLOAT_EQ(Wetness(walk[0]), 0.25f);
    EXPECT_EQ(walk[1].event, "step_walk");
    EXPECT_NE(walk[0].event_id, walk[1].event_id);

    auto sprint = Event(body::BodySoundKind::Footstep, 6'000);
    sprint.gait = 2;
    const auto fast = BodyEventSounds(sprint, {"stone", 0.0f}, kAt);
    EXPECT_FLOAT_EQ(Intensity(fast[0]), 1.0f);
    EXPECT_EQ(fast[1].event, "step_sprint");

    const auto soft = BodyEventSounds(Event(body::BodySoundKind::Land, 1'000), {"soil"}, kAt);
    const auto hard = BodyEventSounds(Event(body::BodySoundKind::Land, 9'000), {"soil"}, kAt);
    EXPECT_LT(Intensity(soft[0]), Intensity(hard[0]));
    EXPECT_EQ(soft[1].event, "land_soft");
    EXPECT_EQ(hard[1].event, "land_hard");

    // In water the splash replaces the ground under it.
    auto wade = Event(body::BodySoundKind::Footstep);
    wade.medium = static_cast<std::uint8_t>(body::SurfaceMode::Wade);
    const auto splash = BodyEventSounds(wade, {"sand", 1.0f}, kAt);
    ASSERT_EQ(splash.size(), 1u);
    EXPECT_EQ(splash[0].event, "step_wade");
    EXPECT_FLOAT_EQ(Wetness(splash[0]), 1.0f);
}

TEST(WorldSounds, EveryBodyEventAsksForAValidEventName) {
    const auto names = BodyCueNames();
    EXPECT_EQ(names.size(), 40u);            // The 39 cues of BodySoundEvents_test and land.hard.
    const auto library = Library({}, names); // Refuses an invalid name.
    for (const auto& name : names)
        EXPECT_TRUE(library.Find(name)) << name;
}

TEST(WorldSounds, GroundMaterialsPlayDryAndWetAndAnUnknownOneIsReported) {
    std::set<std::string> steps;
    for (const auto& material : Materials().Materials())
        steps.insert(material.footstep.event);
    auto mixer = Mixer({}, steps);
    SoundGaps gaps;
    std::uint64_t tick = 1;
    std::set<std::string> silent;
    for (auto type = static_cast<std::uint32_t>(MaterialType::Stone);
         type < static_cast<std::uint32_t>(MaterialType::Water);
         ++type)
        for (const float wetness : {0.0f, 1.0f}) {
            const auto id = GroundMaterialId(static_cast<MaterialType>(type));
            ASSERT_FALSE(id.empty()) << type;
            auto event = Event(body::BodySoundKind::Footstep);
            event.id.tick = tick++;
            const auto request = BodyEventSounds(event, {id, wetness}, kAt)[0];
            const auto started = mixer.Counters().started;
            if (!SendWorldSound(&mixer, &Materials(), request, gaps)) {
                silent.emplace(id);
                EXPECT_EQ(mixer.Counters().started, started) << "a replacement played for " << id;
                continue;
            }
            EXPECT_EQ(mixer.Counters().started, started + 1) << id;
            EXPECT_TRUE(Heard(mixer, 60).contains(Materials().Find(id)->footstep.event)) << id;
        }
    EXPECT_EQ(silent, std::set<std::string>{});
    // A surface without an entry is silent and named once, not replaced.
    for (int step = 0; step < 2; ++step)
        EXPECT_FALSE(SendWorldSound(&mixer,
                                    &Materials(),
                                    BodyEventSounds(Event(body::BodySoundKind::Footstep),
                                                    {"no_such_surface", 0.0f},
                                                    kAt)[0],
                                    gaps));
    EXPECT_EQ(gaps.UnknownMaterials(), std::set<std::string>{"no_such_surface"});
    EXPECT_EQ(gaps.TakeNew().size(), 1u);
    EXPECT_TRUE(gaps.TakeNew().empty());
    EXPECT_TRUE(GroundMaterialId(MaterialType::Air).empty());
}

TEST(WorldSounds, AnEmptyLibraryPlaysNothingAndRemembersWhatWasAsked) {
    SoundMixer mixer{SoundMixerConfig{}};
    SoundGaps gaps;
    for (const auto& sound :
         BodyEventSounds(Event(body::BodySoundKind::Footstep), {"stone"}, kAt)) {
        EXPECT_FALSE(SendWorldSound(&mixer, &Materials(), sound, gaps));
        EXPECT_FALSE(SendWorldSound(nullptr, &Materials(), sound, gaps));
    }
    EXPECT_EQ(mixer.Counters().started, 0u);
    EXPECT_EQ(gaps.MissingEvents(), (std::set<std::string>{"step_walk", "stone.footstep"}));
    EXPECT_TRUE(gaps.TakeNew().empty());
}

TEST(WorldSounds, AnEventWithoutARecordingIsSilentAndReportedOnce) {
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(R"({"schema": "luminumbra.sound_events.v1", "events": {
        "footstep_stone": {"role": "footstep", "no_recording": true},
        "rain_open": {"role": "rain", "no_recording": true}}})");
    SoundMixer mixer(std::move(config));
    SoundGaps gaps;
    const auto ask = [&](const WorldSound& sound) {
        // True: the older recording of it must not play in its place.
        EXPECT_TRUE(SendWorldSound(&mixer, &Materials(), sound, gaps));
    };
    for (int i = 0; i < 3; ++i) {
        ask({.event = {}, .material = "stone", .contact = SurfaceContact::Footstep});
        ask({.event = "rain_open", .material = {}, .sustain = 9});
    }
    EXPECT_EQ(mixer.PlayingCount(), 0u);
    EXPECT_EQ(mixer.Counters().started, 0u);
    EXPECT_EQ(gaps.AwaitedRecordings(), (std::set<std::string>{"footstep_stone", "rain_open"}));
    EXPECT_EQ(gaps.TakeNew().size(), 2u);
    EXPECT_TRUE(gaps.TakeNew().empty());
}

TEST(WorldSounds, AContactPlaysOnceAndARejectedOneFades) {
    auto mixer = Mixer({}, {"slide_start", "footstep_stone"});
    SoundGaps gaps;
    auto event = Event(body::BodySoundKind::ActionStart);
    event.action = body::BodySoundAction::Slide;
    for (int i = 0; i < 2; ++i)
        for (const auto& sound : BodyEventSounds(event, {"stone"}, kAt))
            SendWorldSound(&mixer, &Materials(), sound, gaps);
    EXPECT_EQ(mixer.Counters().started, 1u);
    EXPECT_EQ(mixer.Counters().duplicate, 1u);
    EXPECT_TRUE(Heard(mixer).contains("slide_start"));
    RejectBodyEvent(mixer, event.id);
    (void)Heard(mixer, 30);
    EXPECT_TRUE(Heard(mixer).empty());
}

TEST(WorldSounds, TheEngineDecliningAKnownEventIsReportedToTheCaller) {
    auto mixer = Mixer({}, {"slide_start", "footstep_stone"});
    SoundGaps gaps;
    auto event = Event(body::BodySoundKind::ActionStart);
    event.action = body::BodySoundAction::Slide;
    SoundHandle first;
    SoundHandle again;
    const WorldSound* sent = nullptr;
    const auto sounds = BodyEventSounds(event, {"stone"}, kAt);
    for (const auto& sound : sounds) {
        if (!first && sound.event_id != 0 &&
            SendWorldSound(&mixer, &Materials(), sound, gaps, &first))
            sent = &sound;
    }
    ASSERT_TRUE(sent);
    ASSERT_TRUE(first);
    // The same event id again is known and answered true, and nothing starts.
    ASSERT_TRUE(SendWorldSound(&mixer, &Materials(), *sent, gaps, &again));
    EXPECT_FALSE(again);
    EXPECT_EQ(mixer.Counters().duplicate, 1u);
    // An unknown event leaves the handle empty even when it held one.
    again = first;
    EXPECT_FALSE(SendWorldSound(
        &mixer, &Materials(), {.event = "no_such_event", .material = {}}, gaps, &again));
    EXPECT_FALSE(again);
}

TEST(WorldSounds, MotionLastsOnlyWhileTheBodyDoesIt) {
    BodyMotionSounds motion;
    auto state = Standing();
    state.velocity_mm_s = {3'000, 0, 0};
    EXPECT_TRUE(motion.Frame(state, {"soil"}, kAt).empty());

    state.action_id = static_cast<std::uint32_t>(body::GroundAction::Slide);
    auto sounds = motion.Frame(state, {"soil", 0.5f}, kAt);
    ASSERT_EQ(sounds.size(), 1u);
    EXPECT_EQ(sounds[0].material, "soil");
    EXPECT_EQ(sounds[0].contact, SurfaceContact::Scrape);
    EXPECT_FLOAT_EQ(Intensity(sounds[0]), 0.5f);
    EXPECT_NE(sounds[0].sustain, 0u);

    auto mixer = Mixer({Materials().Find("soil")->scrape.event}, {});
    SoundGaps gaps;
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(SendWorldSound(&mixer, &Materials(), sounds[0], gaps));
        // A placed sound is announced one update before it is heard.
        EXPECT_EQ(Heard(mixer, 1).empty(), i == 0);
    }
    EXPECT_EQ(mixer.Counters().started, 1u);
    (void)Heard(mixer, 100);
    EXPECT_TRUE(Heard(mixer).empty());

    state.support.kind = body::SupportKind::None; // Over an edge: nothing to scrape on.
    EXPECT_TRUE(motion.Frame(state, {"soil"}, kAt).empty());

    state = Standing();
    state.modules.push_back(
        {9, body::kTraversalSchema, std::vector<std::uint8_t>(body::kTraversalBytes)});
    state.modules[0].bytes[0] = static_cast<std::uint8_t>(body::Traversal::Climb);
    EXPECT_TRUE(motion.Frame(state, {}, kAt).empty()); // Hanging still.
    state.velocity_mm_s = {0, 1'000, 0};
    EXPECT_NE(Find(motion.Frame(state, {}, kAt), "climb_move"), nullptr);
    state.modules[0].bytes[0] = static_cast<std::uint8_t>(body::Traversal::Ladder);
    EXPECT_NE(Find(motion.Frame(state, {}, kAt), "ladder_move"), nullptr);
}

TEST(WorldSounds, AirRushesPastAFallingBody) {
    BodyMotionSounds motion;
    auto state = Standing();
    state.support.kind = body::SupportKind::None;
    state.velocity_mm_s = {0, -4'000, 0};
    EXPECT_EQ(Find(motion.Frame(state, {}, kAt), "body_air_rush"), nullptr) << "a jump is quiet";
    state.velocity_mm_s = {0, -20'000, 0};
    const auto falling = motion.Frame(state, {}, kAt);
    ASSERT_NE(Find(falling, "body_air_rush"), nullptr);
    state.velocity_mm_s = {0, -40'000, 0};
    const auto faster = motion.Frame(state, {}, kAt);
    EXPECT_GT(Intensity(*Find(faster, "body_air_rush")),
              Intensity(*Find(falling, "body_air_rush")));
    state.support.kind = body::SupportKind::Terrain;
    EXPECT_EQ(Find(motion.Frame(state, {}, kAt), "body_air_rush"), nullptr);
}

TEST(WorldSounds, BreathFollowsStaminaAndNeedsIt) {
    BodyMotionSounds motion;
    auto state = Standing();
    state.stamina = 0; // This body has never had any.
    EXPECT_TRUE(motion.Frame(state, {}, kAt).empty());
    state.stamina = 6'000;
    EXPECT_TRUE(motion.Frame(state, {}, kAt).empty());
    state.stamina = 2'500;
    const auto tired = motion.Frame(state, {}, kAt);
    ASSERT_NE(Find(tired, "body_breath"), nullptr);
    EXPECT_FLOAT_EQ(Intensity(tired[0]), 0.5f);
    state.stamina = 0;
    EXPECT_FLOAT_EQ(Intensity(motion.Frame(state, {}, kAt)[0]), 1.0f);
}

TEST(WorldSounds, AnimalsStepOnTheGroundOrSplash) {
    const auto dry = AnimalStep({"sand", 0.2f}, false, kAt);
    EXPECT_EQ(dry.material, "sand");
    EXPECT_EQ(dry.state.position, kAt);
    EXPECT_FLOAT_EQ(Wetness(dry), 0.2f);
    EXPECT_EQ(AnimalStep({"sand", 1.0f}, true, kAt).event, "step_wade");
}

namespace {
// Walks one animal past the listener at `speed`, moved at 30 Hz and heard at `fps`.
AnimalFrame Walk(AnimalHeard animal, float speed, float seconds, int fps = 60) {
    AnimalSounds sounds;
    AnimalFrame all;
    const float dt = 1.0f / static_cast<float>(fps);
    for (int i = 0; i < static_cast<int>(seconds * static_cast<float>(fps)); ++i) {
        const float ticks = std::floor(static_cast<float>(i) * dt * 30.0f + 0.01f);
        animal.position.x = speed * ticks / 30.0f - speed * seconds / 2.0f;
        const auto frame = sounds.Frame(std::array{animal}, glm::vec3(0.0f), dt);
        EXPECT_LE(frame.steps.size(), 1u);
        all.steps.insert(all.steps.end(), frame.steps.begin(), frame.steps.end());
        all.sounds.insert(all.sounds.end(), frame.sounds.begin(), frame.sounds.end());
    }
    return all;
}
} // namespace

TEST(WorldSounds, AnAnimalWithoutFeetStepsBySpeedAndSize) {
    constexpr float kSeconds = 10.0f;
    for (const float hip : {0.2f, 0.5f, 1.2f})
        for (const float speed : {1.0f, 3.0f}) {
            const float expected = speed * kSeconds / AnimalStepLength(hip, speed);
            for (const int fps : {30, 60, 144})
                EXPECT_NEAR(
                    static_cast<float>(
                        Walk({.key = 1, .hip_height_m = hip}, speed, kSeconds, fps).steps.size()),
                    expected,
                    0.05f * expected + 2.0f)
                    << hip << " m at " << speed << " m/s and " << fps << " fps";
        }
    EXPECT_GT(AnimalStepLength(1.2f, 2.0f), AnimalStepLength(0.2f, 2.0f));
    EXPECT_GT(AnimalStepLength(0.5f, 3.0f), AnimalStepLength(0.5f, 1.0f));

    EXPECT_TRUE(Walk({.key = 1}, 0.0f, kSeconds).steps.empty()) << "standing";
    AnimalSounds sounds;
    AnimalHeard animal{.key = 1};
    (void)sounds.Frame(std::array{animal}, glm::vec3(0.0f), 0.1f);
    animal.position.x = 20.0f;
    EXPECT_TRUE(sounds.Frame(std::array{animal}, glm::vec3(0.0f), 0.1f).steps.empty())
        << "a correction is not a walk";
}

TEST(WorldSounds, AnAnimalHasOneSourceOfMovement) {
    const auto feet = Walk({.key = 1, .movement = AnimalMovement::DrawnFeet}, 2.0f, 10.0f);
    EXPECT_TRUE(feet.steps.empty()) << "its contacts are reported by the walk clip";
    EXPECT_TRUE(feet.sounds.empty());
    const auto wings = Walk({.key = 1, .movement = AnimalMovement::Wings}, 3.0f, 10.0f);
    EXPECT_TRUE(wings.steps.empty());
    EXPECT_NEAR(static_cast<float>(wings.sounds.size()), 10.0f, 1.0f);
    for (const auto& sound : wings.sounds)
        EXPECT_EQ(sound.event, "creature_wingbeat");
}

TEST(WorldSounds, ApproachingHunterCallsOnceAndItsStepsCarryIntoTheLane) {
    AnimalSounds sounds;
    const glm::vec3 listener(0.0f);
    AnimalHeard hunter{.key = 9, .species = "mire_lurker", .position = {49, 0, 0}};
    EXPECT_TRUE(sounds.Frame(std::array{hunter}, listener, 0.1f).sounds.empty());
    hunter.doing = AnimalDoing::Hunting;
    hunter.voice = 0.75f;
    std::size_t calls = 0, steps = 0;
    for (int i = 0; i < 80; ++i) {
        hunter.position.x -= 0.5f;
        const auto heard = sounds.Frame(std::array{hunter}, listener, 0.1f);
        for (const auto& voice : heard.sounds) {
            EXPECT_EQ(voice.event, "creature_mire_lurker_call");
            EXPECT_FLOAT_EQ(Intensity(voice), 0.7f * hunter.voice);
            EXPECT_GT(hunter.position.x, AnimalSounds::kStepRangeM);
            ++calls;
        }
        if (!heard.steps.empty()) {
            EXPECT_LE(hunter.position.x, AnimalSounds::kStepRangeM);
        }
        steps += heard.steps.size();
    }
    EXPECT_EQ(calls, 1u);
    EXPECT_GT(steps, 0u);
}

TEST(WorldSounds, AnimalsAreHeardWhenTheyStartToDoSomething) {
    AnimalSounds sounds;
    AnimalHeard animal{.key = 1, .species = "mire_lurker", .position = {5.0f, 0.0f, 0.0f}};
    const auto run = [&](AnimalDoing doing, float seconds) {
        animal.doing = doing;
        std::vector<std::string> events;
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i)
            for (const auto& sound :
                 sounds.Frame(std::array{animal}, glm::vec3(0.0f), 1.0f / 60.0f).sounds)
                events.push_back(sound.event);
        return events;
    };
    using Events = std::vector<std::string>;
    EXPECT_EQ(run(AnimalDoing::Sleeping, 60.0f), Events{}) << "first sight is not a change";
    EXPECT_EQ(run(AnimalDoing::Quiet, 60.0f), Events{}) << "nothing plays on a clock";
    EXPECT_EQ(run(AnimalDoing::Fleeing, 60.0f), Events{"creature_mire_lurker_call"});
    EXPECT_EQ(run(AnimalDoing::Drinking, 10.0f), Events{"creature_drink"});
    EXPECT_EQ(run(AnimalDoing::Eating, 1.0f), Events{"creature_feed"});
    EXPECT_EQ(run(AnimalDoing::Hunting, 1.0f), Events{}) << "it wavers";
    EXPECT_EQ(run(AnimalDoing::Threatening, 1.0f), Events{"creature_mire_lurker_call"})
        << "a warning never waits";
    EXPECT_EQ(run(AnimalDoing::Quiet, 5.0f), Events{});
    animal.species = {};
    EXPECT_EQ(run(AnimalDoing::Hunting, 1.0f), Events{"creature_unknown_call"});
    EXPECT_EQ(run(AnimalDoing::Quiet, 5.0f), Events{});
    animal.position.x = AnimalSounds::kSleepRangeM + 1.0f;
    EXPECT_EQ(run(AnimalDoing::Sleeping, 5.0f), Events{});
}

TEST(WorldSounds, AWarningSilencesThisFramesAmbientChoiceAndPlaysAgainAfterExit) {
    AnimalSounds voices;
    std::vector<std::string> silenced{"previous_call"};
    const std::array heard{
        AnimalHeard{.key = 7, .species = "mire_lurker", .doing = AnimalDoing::Threatening}};
    const std::string call = "creature_mire_lurker_call";
    int selections = 0;
    const auto play = [&] {
        AnimalSoundFrame frame(voices, silenced, true);
        EXPECT_TRUE(silenced.empty());
        return frame.Update(heard, glm::vec3(0), 0.016f, [&] {
            ++selections;
            EXPECT_EQ(silenced, std::vector<std::string>{call});
        });
    };
    const auto first = play();
    ASSERT_EQ(first.sounds.size(), 1u);
    EXPECT_EQ(first.sounds.front().event, call);
    EXPECT_TRUE(play().sounds.empty());
    AnimalSoundFrame exit(voices, silenced, false);
    EXPECT_TRUE(silenced.empty());
    const auto again = play();
    ASSERT_EQ(again.sounds.size(), 1u);
    EXPECT_EQ(again.sounds.front().event, call);
    EXPECT_EQ(selections, 3);
}

TEST(WorldSounds, EveryNewWarningGrowlsOnceAcrossRepeatWarnings) {
    AnimalSounds sounds;
    AnimalHeard animal{.key = 9, .species = "gloomstalker", .position = {5.0f, 0.0f, 0.0f}};
    const std::string call = "creature_gloomstalker_call";
    const auto step = [&](AnimalDoing doing, std::optional<std::uint64_t> warning_tick) {
        animal.doing = doing;
        animal.warning_tick = warning_tick;
        return sounds.Frame(std::array{animal}, glm::vec3(0.0f), 1.0f / 60.0f);
    };

    // Start calm, then go through warn -> close/wind-up/recover -> second warn -> leave.
    EXPECT_TRUE(step(AnimalDoing::Quiet, std::nullopt).sounds.empty());

    const auto first_warn = step(AnimalDoing::Threatening, std::uint64_t{100});
    ASSERT_EQ(first_warn.sounds.size(), 1u);
    EXPECT_EQ(first_warn.sounds.front().event, call);
    EXPECT_FLOAT_EQ(Intensity(first_warn.sounds.front()), 1.0f);
    EXPECT_EQ(first_warn.silenced, std::vector<std::string>{call});

    const auto same_warn = step(AnimalDoing::Threatening, std::uint64_t{100});
    EXPECT_TRUE(same_warn.sounds.empty());
    EXPECT_EQ(same_warn.silenced, std::vector<std::string>{call});

    // Close in, wind up and recover stay Threatening with ambient calls silenced and no extra
    // growl.
    for (int stage = 0; stage < 3; ++stage) {
        const auto ongoing = step(AnimalDoing::Threatening, std::nullopt);
        EXPECT_TRUE(ongoing.sounds.empty()) << stage;
        EXPECT_EQ(ongoing.silenced, std::vector<std::string>{call}) << stage;
    }

    // Recovery transitions directly into a new warning with a fresh start tick.
    const auto second_warn = step(AnimalDoing::Threatening, std::uint64_t{240});
    ASSERT_EQ(second_warn.sounds.size(), 1u);
    EXPECT_EQ(second_warn.sounds.front().event, call);
    EXPECT_FLOAT_EQ(Intensity(second_warn.sounds.front()), 1.0f);
    EXPECT_EQ(second_warn.silenced, std::vector<std::string>{call});

    const auto same_second_warn = step(AnimalDoing::Threatening, std::uint64_t{240});
    EXPECT_TRUE(same_second_warn.sounds.empty());
    EXPECT_EQ(same_second_warn.silenced, std::vector<std::string>{call});

    const auto leaving = step(AnimalDoing::Quiet, std::nullopt);
    EXPECT_TRUE(leaving.sounds.empty());
    EXPECT_TRUE(leaving.silenced.empty());
}

TEST(WorldSounds, ASpeciesWithoutAVoiceOfItsOwnUsesTheUnknownCall) {
    std::ifstream file(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    const auto library = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(file), {}));
    std::array<AnimalHeard, 2> animals{AnimalHeard{.key = 1, .species = "mire_lurker"},
                                       AnimalHeard{.key = 2, .species = "modded_newt"}};
    UseKnownVoices(nullptr, animals);
    EXPECT_EQ(animals[1].species, "modded_newt");
    UseKnownVoices(&library, animals);
    EXPECT_EQ(animals[0].species, "mire_lurker");
    AnimalSounds sounds;
    (void)sounds.Frame(animals, glm::vec3(0.0f), 0.1f);
    animals[1].doing = AnimalDoing::Fleeing;
    std::set<std::string> events;
    for (int i = 0; i < 60; ++i)
        for (const auto& sound : sounds.Frame(animals, glm::vec3(0.0f), 0.1f).sounds)
            events.insert(sound.event);
    EXPECT_EQ(events, std::set<std::string>{"creature_unknown_call"});
    EXPECT_TRUE(library.Find("creature_unknown_call"));
}

TEST(WorldSounds, AFirstSightWarningPrecedesEvenAFullChorusOfNearerCalls) {
    AnimalSounds sounds;
    std::vector<AnimalHeard> herd;
    for (std::uint64_t key = 1; key <= AnimalSounds::kMaxVoices; ++key)
        herd.push_back({.key = key, .species = "tide_grazer", .position = {1.0f, 0.0f, 0.0f}});
    const glm::vec3 listener(0.0f);
    (void)sounds.Frame(herd, listener, 0.1f);
    for (auto& animal : herd)
        animal.doing = AnimalDoing::Fleeing;
    herd.push_back({.key = 100,
                    .species = "mire_lurker",
                    .position = {12.0f, 0.0f, 0.0f},
                    .doing = AnimalDoing::Threatening});
    const auto frame = sounds.Frame(herd, listener, 0.1f);
    ASSERT_EQ(frame.sounds.size(), AnimalSounds::kMaxVoices);
    EXPECT_EQ(frame.sounds.front().event, "creature_mire_lurker_call");
    EXPECT_FLOAT_EQ(Intensity(frame.sounds.front()), 1.0f);
    EXPECT_EQ(frame.silenced, std::vector<std::string>{"creature_mire_lurker_call"});
    const auto continuing = sounds.Frame(herd, listener, 0.1f);
    EXPECT_TRUE(continuing.sounds.empty());
    EXPECT_EQ(continuing.silenced, frame.silenced);
    herd.pop_back();
    EXPECT_TRUE(sounds.Frame(herd, listener, 0.1f).silenced.empty());
}

TEST(WorldSounds, AStartledHerdIsHeardThroughItsNearest) {
    AnimalSounds sounds;
    std::vector<AnimalHeard> herd;
    for (std::uint64_t i = 0; i < 12; ++i)
        herd.push_back({.key = i + 1,
                        .species = "tide_grazer",
                        .position = {40.0f - 3.0f * static_cast<float>(i), 0.0f, 0.0f}});
    (void)sounds.Frame(herd, glm::vec3(0.0f), 0.1f);
    for (auto& animal : herd)
        animal.doing = AnimalDoing::Fleeing;
    const auto frame = sounds.Frame(herd, glm::vec3(0.0f), 0.1f);
    ASSERT_EQ(frame.sounds.size(), AnimalSounds::kMaxVoices);
    EXPECT_FLOAT_EQ(frame.sounds.front().state.position.x, 7.0f);
}

TEST(WorldSounds, ANestIsHeardWhenFoodArrives) {
    ColonySounds sounds;
    NestHeard nest{.key = 4, .position = kAt, .deliveries = 10, .foragers = 6};
    const auto frame = [&] {
        return sounds.Frame(std::array{nest}, 0.6f);
    };
    EXPECT_TRUE(frame().empty());
    EXPECT_TRUE(frame().empty());
    ++nest.deliveries;
    const auto heard = frame();
    ASSERT_EQ(heard.size(), 1u);
    EXPECT_EQ(heard[0].event, "creature_colony");
    EXPECT_EQ(heard[0].state.position, kAt);
    ++nest.deliveries;
    EXPECT_TRUE(frame().empty()) << "deliveries close together are one sound";
    nest.deliveries += 20;
    ++nest.foragers;
    EXPECT_TRUE(frame().empty()) << "a forager joined with its own count";
    ++nest.deliveries;
    EXPECT_EQ(frame().size(), 1u);
}

// Several sources may carry one event: their power together, in dB.
float TogetherDb(const std::vector<WorldSound>& sounds, std::string_view event) {
    float power = 0.0f;
    for (const auto& sound : sounds)
        if (sound.event == event)
            power += std::pow(10.0f, sound.state.gain_db / 10.0f);
    return 10.0f * std::log10(power);
}

float Cover(const WorldSound& sound) {
    return sound.state.parameters[static_cast<std::size_t>(SoundParameter::Cover)];
}

std::size_t Count(const std::vector<WorldSound>& sounds, std::string_view event) {
    return static_cast<std::size_t>(std::ranges::count(sounds, event, &WorldSound::event));
}

TEST(WorldSounds, CoverChangesTheWeatherAndSwapsNothing) {
    const WeatherHeard storm{.wind_mps = {10.0f, 0.0f}, .precipitation = 0.8f};
    std::set<std::uint64_t> outside;
    // 0.825 is what the acoustic probe measures on an open plain: nothing of a cave in it.
    for (const float openness : {1.0f, 0.825f, 0.4f, 0.0f}) {
        const auto heard =
            SurroundingSounds({.position = kAt, .openness = openness}, storm, {}, {});
        std::set<std::uint64_t> keys;
        for (const auto& sound : heard)
            if (sound.event != "air_enclosed")
                keys.insert(sound.sustain);
        if (outside.empty())
            outside = keys;
        EXPECT_EQ(keys, outside) << "the same loops play on at " << openness;
        EXPECT_EQ(keys.size(), 10u);
        for (const char* event : {"wind_open", "rain_open"}) {
            EXPECT_NEAR(TogetherDb(heard, event), 0.0f, 0.01f) << event;
            const float cover = openness > 0.8f ? 0.0f : 1.0f - openness / 0.8f;
            EXPECT_NEAR(Cover(*Find(heard, event)), cover, 1e-4f) << event;
        }
        EXPECT_FLOAT_EQ(Intensity(*Find(heard, "wind_open")), 0.5f);
        EXPECT_FLOAT_EQ(Intensity(*Find(heard, "rain_open")), 0.8f);
        EXPECT_EQ(Count(heard, "air_enclosed"), openness == 0.0f ? 3u : 0u);
    }
    // Snow falls without the sound of rain, and calm air has no wind.
    const auto snow =
        SurroundingSounds({.position = kAt}, {.precipitation = 1.0f, .snow = true}, {}, {});
    EXPECT_TRUE(snow.empty());
}

TEST(WorldSounds, ShelteredWeatherComesFromTheOpening) {
    const WeatherHeard storm{.wind_mps = {10.0f, 0.0f}, .precipitation = 0.8f};
    const auto towards = [&](float openness, const char* event) {
        glm::vec3 middle(0.0f);
        for (const auto& sound : SurroundingSounds(
                 {.position = kAt, .openness = openness, .opening = {0.0f, 0.0f, 0.8f}},
                 storm,
                 {},
                 {}))
            if (sound.event == event)
                middle += 0.2f * (sound.state.position - kAt);
        return middle.z;
    };
    for (const char* event : {"wind_open", "rain_open"}) {
        EXPECT_NEAR(towards(1.0f, event), 0.0f, 1.5f) << event;
        EXPECT_GT(towards(0.0f, event), towards(0.4f, event)) << event;
        EXPECT_GT(towards(0.4f, event), towards(1.0f, event)) << event;
        EXPECT_GT(towards(0.0f, event), 2.0f) << event;
    }
}

TEST(WorldSounds, ShelterIsHeardByTheMetreAndNotAtOnce) {
    ShelterGlide glide;
    glm::vec3 at = kAt;
    EXPECT_FLOAT_EQ(glide.Follow({.position = at, .openness = 0.8f}, 0.01f).openness, 0.8f);
    // The probe drops in one step, the listener walks on at 1.2 m/s.
    float last = 0.8f, walked = 0.0f;
    while (last > 0.0f && walked < 20.0f) {
        at.x += 0.012f;
        walked += 0.012f;
        const float now = glide.Follow({.position = at, .openness = 0.0f}, 0.01f).openness;
        EXPECT_LE(last - now, 0.0017f);
        last = now;
    }
    EXPECT_EQ(last, 0.0f);
    EXPECT_GT(walked, 4.0f);
    EXPECT_LT(walked, 8.0f);
    // A teleport does not glide.
    at.x += 100.0f;
    EXPECT_FLOAT_EQ(glide.Follow({.position = at, .openness = 1.0f}, 0.01f).openness, 1.0f);
}

TEST(WorldSounds, OpenWeatherSurroundsTheListener) {
    const auto open = SurroundingSounds(
        {.position = kAt}, {.wind_mps = {10.0f, 0.0f}, .precipitation = 0.8f}, {}, {});
    for (const char* event : {"wind_open", "rain_open"}) {
        std::vector<float> turns;
        for (const auto& sound : open)
            if (sound.event == event)
                turns.push_back(
                    std::atan2(sound.state.position.z - kAt.z, sound.state.position.x - kAt.x));
        ASSERT_EQ(turns.size(), 5u);
        std::ranges::sort(turns);
        for (std::size_t i = 0; i < turns.size(); ++i) {
            const float next =
                i + 1 < turns.size() ? turns[i + 1] : turns[0] + 2.0f * std::numbers::pi_v<float>;
            EXPECT_LT(next - turns[i], 2.0f) << event << " leaves a side of the head empty";
        }
    }
    // The wind's strongest place is where it blows from.
    EXPECT_LT(Find(open, "wind_open")->state.position.x, kAt.x - 5.0f);
}

TEST(WorldSounds, LeavesAndShoreSoundFromWhereTheyAre) {
    const glm::vec3 tree(8.0f, 6.0f, 1.0f), shore(-4.0f, 0.0f, 9.0f);
    const WeatherHeard breeze{.wind_mps = {0.0f, 5.0f}};
    const auto sounds = SurroundingSounds(
        {.position = kAt}, breeze, TreeHeard{.position = tree, .precipitation = 0.3f}, shore);
    // Two halves, left and right of where it is.
    const auto middle = [&](std::string_view event) {
        glm::vec3 sum(0.0f);
        for (const auto& sound : sounds)
            if (sound.event == event)
                sum += 0.5f * sound.state.position;
        return sum;
    };
    EXPECT_EQ(Count(sounds, "leaves_wind"), 2u);
    EXPECT_LT(glm::distance(middle("leaves_wind"), tree), 1e-3f);
    EXPECT_NEAR(TogetherDb(sounds, "leaves_wind"), 0.0f, 0.02f);
    EXPECT_FLOAT_EQ(Intensity(*Find(sounds, "leaves_wind")), 0.25f);
    EXPECT_FLOAT_EQ(Wetness(*Find(sounds, "leaves_wind")), 0.3f);
    EXPECT_LT(glm::distance(middle("shore_water"), shore), 1e-3f);
    // Still leaves are silent.
    EXPECT_EQ(Find(SurroundingSounds({}, {}, TreeHeard{.position = tree}, {}), "leaves_wind"),
              nullptr);

    const auto under =
        SurroundingSounds({.position = kAt, .underwater = true}, breeze, TreeHeard{}, shore);
    ASSERT_EQ(under.size(), 1u);
    EXPECT_EQ(under[0].event, "air_underwater");
}

TEST(WorldSounds, DivingCrossfadesTheAirAndSurfacingBringsItBack) {
    auto mixer = Mixer({"air_enclosed", "air_underwater"}, {});
    SoundGaps gaps;
    const auto run = [&](bool underwater, int frames) {
        std::set<std::string> last;
        for (int i = 0; i < frames; ++i) {
            for (const auto& sound :
                 SurroundingSounds({.openness = 0.0f, .underwater = underwater}, {}, {}, {}))
                SendWorldSound(&mixer, &Materials(), sound, gaps);
            last = Heard(mixer, 1);
        }
        return last;
    };
    EXPECT_EQ(run(false, 100), std::set<std::string>{"air_enclosed"});
    EXPECT_EQ(run(true, 100), std::set<std::string>{"air_underwater"});
    EXPECT_EQ(run(false, 100), std::set<std::string>{"air_enclosed"});
}

TEST(WorldSounds, ThunderComesFromTheStrike) {
    const glm::vec3 at(600.0f, 20.0f, 800.0f);
    const auto near =
        ThunderSound({.tick = 90, .position = at, .magnitude = 0.7f, .distance_m = 1'000.0f});
    EXPECT_EQ(near.event, "thunder_near");
    EXPECT_EQ(near.state.position, at);
    EXPECT_FLOAT_EQ(Intensity(near), 0.7f);
    auto next = ThunderSound({.tick = 91, .position = at, .distance_m = 4'000.0f});
    EXPECT_EQ(next.event, "thunder_far");
    EXPECT_NE(near.event_id, 0u);
    EXPECT_NE(near.event_id, next.event_id);
}

// Fault: a reflection shares the clap's event id and is dropped as a repeat of it, or carries
// the clap's level and muffling instead of its own.
TEST(WorldSounds, EachThunderArrivalIsItsOwnSoundWithItsOwnLevelAndMuffling) {
    const StrikeHeard strike{
        .tick = 90, .position = {600.0f, 20.0f, 800.0f}, .magnitude = 0.7f, .distance_m = 1'000.0f};
    ThunderArrivals arrivals;
    arrivals.items[0] = {.delay_seconds = 2.9f,
                         .volume_multiplier = 0.3f,
                         .level = 1.0f,
                         .low_pass_hz = 9'000.0f,
                         .reflection = false};
    arrivals.items[1] = {.delay_seconds = 3.4f,
                         .volume_multiplier = 0.15f,
                         .level = 0.5f,
                         .low_pass_hz = 3'000.0f,
                         .reflection = true};
    arrivals.items[2] = {.delay_seconds = 3.9f,
                         .volume_multiplier = 0.075f,
                         .level = 0.25f,
                         .low_pass_hz = 2'000.0f,
                         .reflection = true};
    arrivals.count = 3;
    const auto sounds = ThunderSounds(strike, arrivals);
    ASSERT_EQ(sounds.size(), 3u);
    const auto plain = ThunderSound(strike);
    for (std::size_t i = 0; i < sounds.size(); ++i) {
        EXPECT_EQ(sounds[i].event, plain.event);
        EXPECT_EQ(sounds[i].state.position, plain.state.position);
        EXPECT_FLOAT_EQ(Intensity(sounds[i]), Intensity(plain));
        EXPECT_FLOAT_EQ(sounds[i].delay_s, arrivals.items[i].delay_seconds);
        EXPECT_EQ(sounds[i].echo, arrivals.items[i].reflection);
        EXPECT_FLOAT_EQ(sounds[i].state.lowpass_hz, arrivals.items[i].low_pass_hz);
        EXPECT_NE(sounds[i].event_id, 0u);
    }
    EXPECT_EQ(sounds[0].event_id, plain.event_id); // the clap stays the happening it was
    EXPECT_NE(sounds[1].event_id, sounds[0].event_id);
    EXPECT_NE(sounds[2].event_id, sounds[1].event_id);
    EXPECT_NEAR(sounds[0].state.gain_db, 0.0f, 1e-4f);
    EXPECT_NEAR(sounds[1].state.gain_db, -6.0206f, 1e-3f);
    EXPECT_NEAR(sounds[2].state.gain_db, -12.0412f, 1e-3f);
}

TEST(WorldSounds, FireFollowsTheBurningObject) {
    FireSounds fire;
    FireSource log{.key = 5, .position = kAt, .phase = FirePhase::Unburnt, .fuel = 1.0f};
    const auto frame = [&](float rain = 0.0f) {
        return fire.Frame({&log, 1}, glm::vec3(0.0f), rain);
    };
    EXPECT_TRUE(frame().empty());
    log.phase = FirePhase::Burning;
    auto sounds = frame();
    // Two halves, left and right of the fire.
    const auto middle = [](const WorldSound& left, const WorldSound& right) {
        return 0.5f * (left.state.position + right.state.position);
    };
    ASSERT_EQ(sounds.size(), 3u);
    EXPECT_EQ(sounds[0].event, "fire_catch");
    EXPECT_EQ(sounds[1].event, "fire_burn");
    EXPECT_EQ(sounds[2].event, "fire_burn");
    EXPECT_NE(sounds[1].sustain, sounds[2].sustain);
    EXPECT_LT(glm::distance(middle(sounds[1], sounds[2]), kAt), 1e-3f);
    EXPECT_GT(glm::distance(sounds[1].state.position, sounds[2].state.position), 0.5f);
    const auto key = sounds[1].sustain;
    log.fuel = 0.4f;
    log.position.x += 1.0f; // Carried.
    sounds = frame(0.9f);
    ASSERT_EQ(sounds.size(), 2u); // It catches once.
    EXPECT_FLOAT_EQ(Intensity(sounds[0]), 0.4f);
    EXPECT_FLOAT_EQ(Wetness(sounds[0]), 0.9f);
    EXPECT_LT(glm::distance(middle(sounds[0], sounds[1]), log.position), 1e-3f);

    log.phase = FirePhase::Burnt;
    log.embers = 0.5f;
    sounds = frame();
    ASSERT_EQ(sounds.size(), 3u);
    EXPECT_EQ(sounds[0].event, "fire_collapse");
    EXPECT_EQ(sounds[1].event, "fire_embers");
    EXPECT_EQ(sounds[1].sustain, key); // So the engine crossfades.
    log.embers = 0.0f;
    EXPECT_TRUE(frame().empty());

    // Put out, and first seen while already burning.
    log.phase = FirePhase::Burning;
    (void)frame();
    log.phase = FirePhase::Unburnt;
    EXPECT_NE(Find(frame(), "fire_douse"), nullptr);
    FireSounds later;
    log.phase = FirePhase::Burning;
    EXPECT_EQ(Find(later.Frame({&log, 1}, glm::vec3(0.0f), 0.0f), "fire_catch"), nullptr);
}

// The owner heard the first campfire as a steady noise. A fire is a low body with separate
// snaps over it, and between them there are gaps.
TEST(WorldSounds, AFireCracklesUnevenlyWithRealGaps) {
    FireSounds fire;
    const FireSource log{
        .key = 5, .position = kAt, .phase = FirePhase::Burning, .fuel = 0.5f, .heat = 0.7f};
    std::vector<double> snaps;
    int pops = 0;
    for (int i = 0; i < 12'000; ++i) {
        for (const auto& sound : fire.Frame({&log, 1}, kAt, 0.0f, 0.01f)) {
            if (sound.sustain != 0)
                continue;
            ASSERT_TRUE(sound.event == "fire_crackle" || sound.event == "fire_pop") << sound.event;
            EXPECT_LT(glm::distance(sound.state.position, kAt), 1.0f);
            snaps.push_back(0.01 * i);
            pops += sound.event == "fire_pop" ? 1 : 0;
        }
    }
    EXPECT_GT(snaps.size(), 60u); // In two minutes.
    EXPECT_LT(snaps.size(), 300u);
    EXPECT_GT(pops, 3);
    double sum = 0.0, squares = 0.0;
    int gaps = 0;
    for (std::size_t i = 1; i < snaps.size(); ++i) {
        const double pause = snaps[i] - snaps[i - 1];
        sum += pause;
        squares += pause * pause;
        gaps += pause > 1.0 ? 1 : 0;
    }
    const double count = static_cast<double>(snaps.size() - 1);
    const double mean = sum / count;
    EXPECT_GT(std::sqrt(squares / count - mean * mean), 0.7 * mean) << "not a rhythm";
    EXPECT_GT(gaps, 15) << "pauses longer than a second";
}

TEST(WorldSounds, HeatShapesAFireAndSmouldersBeforeItCatches) {
    FireSounds fire;
    FireSource log{.key = 5, .position = kAt, .fuel = 1.0f, .heat = 0.3f};
    const auto frame = [&] {
        return fire.Frame({&log, 1}, glm::vec3(0.0f), 0.0f);
    };
    auto sounds = frame();
    ASSERT_EQ(sounds.size(), 2u);
    EXPECT_EQ(sounds[0].event, "fire_smoulder");
    EXPECT_FLOAT_EQ(Intensity(sounds[0]), 0.3f);
    log.phase = FirePhase::Burning;
    log.heat = 0.8f;
    sounds = frame();
    ASSERT_NE(Find(sounds, "fire_burn"), nullptr);
    EXPECT_FLOAT_EQ(Intensity(*Find(sounds, "fire_burn")), 0.8f);
    log.phase = FirePhase::Unburnt;
    log.heat = 0.0f;
    (void)frame();
    EXPECT_TRUE(frame().empty()) << "cold wood is silent";
}

TEST(WorldSounds, OnlyTheNearestFiresSound) {
    std::vector<FireSource> fires;
    for (std::uint64_t i = 0; i < 40; ++i)
        fires.push_back({.key = i + 1,
                         .position = {2.0f * static_cast<float>(i), 0.0f, 0.0f},
                         .phase = FirePhase::Burning,
                         .fuel = 1.0f});
    std::reverse(fires.begin(), fires.end());
    FireSounds fire;
    const auto sounds = fire.Frame(fires, glm::vec3(0.0f), 0.0f);
    ASSERT_EQ(sounds.size(), 2 * FireSounds::kMaxFires);
    for (const auto& sound : sounds)
        EXPECT_LT(sound.state.position.x, 2.0f * static_cast<float>(FireSounds::kMaxFires));
}

TEST(WorldSounds, ListeningLeavesTheBodyUnchanged) {
    auto state = Standing();
    state.action_id = static_cast<std::uint32_t>(body::GroundAction::Slide);
    state.stamina = 100;
    const auto before = state;
    BodyMotionSounds motion;
    for (int i = 0; i < 10; ++i)
        EXPECT_FALSE(motion.Frame(state, {"soil"}, kAt).empty());
    EXPECT_EQ(state, before);
}

// Every name the game can ask for is in the shipped file, and the file names nothing else.
// Red: a new event without an entry, or an entry nobody asks for.
TEST(WorldSounds, TheShippedFileNamesExactlyWhatTheGameAsksFor) {
    std::set<std::string> asked = BodyCueNames();
    const auto add = [&](const std::vector<WorldSound>& sounds) {
        for (const auto& sound : sounds)
            if (sound.contact == SurfaceContact::None)
                asked.insert(sound.event);
    };
    for (const auto& material : Materials().Materials())
        for (const auto* binding : {&material.footstep, &material.impact, &material.scrape})
            asked.insert(binding->event);

    BodyMotionSounds motion;
    auto state = Standing();
    add(motion.Frame(state, {"stone"}, kAt)); // A body that has stamina to lose.
    state.stamina = 0;
    add(motion.Frame(state, {"stone"}, kAt));
    state.velocity_mm_s = {0, 1'000, 0};
    state.modules.push_back(
        {9, body::kTraversalSchema, std::vector<std::uint8_t>(body::kTraversalBytes)});
    for (const auto move : {body::Traversal::Climb, body::Traversal::Ladder}) {
        state.modules[0].bytes[0] = static_cast<std::uint8_t>(move);
        add(motion.Frame(state, {"stone"}, kAt));
    }
    state.modules.clear();
    state.support.kind = body::SupportKind::None;
    state.velocity_mm_s = {0, -30'000, 0};
    add(motion.Frame(state, {"stone"}, kAt));

    const WeatherHeard storm{.wind_mps = {10.0f, 0.0f}, .precipitation = 1.0f};
    add(SurroundingSounds({.openness = 0.1f}, storm, TreeHeard{}, glm::vec3(1.0f)));
    add(SurroundingSounds({.underwater = true}, storm, {}, {}));
    add({ThunderSound({.distance_m = 100.0f}), ThunderSound({.distance_m = 9'000.0f})});
    for (const float sun : {-0.5f, 0.05f})
        add(WildlifeSounds({.sun_height = sun, .tree = kAt, .shore = kAt}));
    CaveDrips drips;
    for (int i = 0; i < 100; ++i)
        add(drips.Frame({.openness = 0.0f, .underground = true}, 0.5f));

    FireSounds fire;
    FireSource log{.key = 1, .position = kAt, .fuel = 1.0f, .heat = 0.5f};
    for (const auto phase : {FirePhase::Unburnt,
                             FirePhase::Burning,
                             FirePhase::Unburnt,
                             FirePhase::Burning,
                             FirePhase::Burnt}) {
        log.phase = phase;
        log.embers = phase == FirePhase::Burnt ? 0.5f : 0.0f;
        add(fire.Frame({&log, 1}, kAt, 0.0f));
        for (int i = 0; i < 100; ++i) // Crackles and pops.
            add(fire.Frame({&log, 1}, kAt, 0.0f, 0.5f));
    }

    std::vector<std::string> species{""}; // One the world does not know.
    for (const auto& entry : std::filesystem::directory_iterator(LUMINUMBRA_TEST_SOURCE_DIR
                                                                 "/data/common/creatures/species"))
        if (entry.path().extension() == ".json")
            species.push_back(entry.path().stem().string());
    for (const auto& name : species) {
        for (const auto doing : {AnimalDoing::Fleeing,
                                 AnimalDoing::Eating,
                                 AnimalDoing::Drinking,
                                 AnimalDoing::Sleeping}) {
            AnimalSounds animals; // Its own, so no rest is due.
            AnimalHeard animal{.key = 1, .species = name, .position = kAt};
            add(animals.Frame(std::array{animal}, kAt, 0.1f).sounds);
            animal.doing = doing;
            add(animals.Frame(std::array{animal}, kAt, 0.1f).sounds);
        }
    }
    AnimalSounds fliers;
    AnimalHeard flier{.key = 1, .species = "x", .position = kAt, .movement = AnimalMovement::Wings};
    for (int i = 0; i < 120; ++i) {
        flier.position.x += 0.1f;
        add(fliers.Frame(std::array{flier}, kAt, 1.0f / 60.0f).sounds);
    }
    ColonySounds colonies;
    NestHeard nest{.key = 1, .position = kAt, .foragers = 1};
    for (; nest.deliveries < 5; ++nest.deliveries)
        add(colonies.Frame(std::array{nest}, 2.0f));

    for (const char* verb : VerbEvent::kAll)
        asked.insert(verb);
    for (const char* event : {"item_pick_up", // body_action_sounds_test covers how these arise.
                              "item_put_down",
                              "item_throw",
                              "item_equip",
                              "item_unequip",
                              "melee_swing_light",
                              "melee_swing_heavy",
                              "melee_hit",
                              "melee_block",
                              "melee_parry",
                              "melee_parry_perfect",
                              "melee_guard_break"})
        asked.insert(event);

    std::ifstream file(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    const auto shipped = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(file), {}));
    std::set<std::string> named;
    for (const auto& event : shipped.Events())
        named.insert(event.name);
    EXPECT_EQ(asked, named);
}
// Every recording the game plays is listed with its author, licence and hash.
TEST(ShippedSounds, EveryRecordingNamesItsSource) {
    std::ifstream file(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    const auto shipped = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(file), {}));
    std::ifstream listed(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_sources.json");
    const auto json = nlohmann::json::parse(listed);
    EXPECT_FALSE(shipped.ClipPaths().empty());
    EXPECT_EQ(json.at("clips").size(), shipped.ClipPaths().size());
    for (const std::string& path : shipped.ClipPaths()) {
        const auto clip = json.at("clips").find(path);
        ASSERT_NE(clip, json.at("clips").end()) << path;
        EXPECT_EQ(clip->at("sha256").get<std::string>().size(), 64u) << path;
        EXPECT_FALSE(clip->at("sources").empty()) << path;
        for (const auto& id : clip->at("sources")) {
            const auto& source = json.at("sources").at(id.get<std::string>());
            const auto licence = source.at("licence").get<std::string>();
            EXPECT_TRUE(licence == "CC0-1.0" || licence.starts_with("Public domain")) << path;
            EXPECT_FALSE(source.at("author").get<std::string>().empty()) << path;
        }
    }
}

// How loud the highs (2.5 to 16 kHz) stay between the snaps, against the whole sound. The
// owner heard a loop at -10 dB as tinny noise; a flame without hiss is under -30 dB.
TEST(ShippedSounds, NoFireLoopHisses) {
    std::ifstream file(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    const auto shipped = nlohmann::json::parse(file);
    std::ifstream listed(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_sources.json");
    const auto clips = nlohmann::json::parse(listed).at("clips");
    int loops = 0;
    for (const auto& [name, event] : shipped.at("events").items()) {
        if (event.at("role") != "fire" || !event.contains("layers"))
            continue;
        for (const auto& layer : event.at("layers")) {
            if (!layer.value("loop", false))
                continue;
            for (const std::string path : layer.at("clips")) {
                ++loops;
                ASSERT_TRUE(clips.at(path).contains("steady_highs_db")) << path;
                EXPECT_LT(clips.at(path).at("steady_highs_db").get<float>(), -20.0f)
                    << name << ": " << path;
            }
        }
    }
    EXPECT_GT(loops, 0);
}

// One bad field makes the loader refuse the whole file, and the world goes silent.
TEST(SoundLibrary, TheShippedFileIsNotRefused) {
    std::ifstream file(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    const std::string text(std::istreambuf_iterator<char>(file), {});
    SoundLibrary shipped;
    try {
        shipped = SoundLibrary::Parse(text);
    } catch (const std::exception& error) {
        FAIL() << error.what();
    }
    EXPECT_FALSE(shipped.Events().empty());
    for (const SoundEvent& event : shipped.Events())
        EXPECT_EQ(event.layers.empty(), event.awaits_recording) << event.name;
}

TEST(SoundClip, PackingKeepsTheSound) {
    SoundClip clip;
    clip.channels = 2;
    for (int i = 0; i < 2'000; ++i)
        clip.samples.push_back(0.02f * std::sin(static_cast<float>(i) * 0.05f));
    const std::vector<float> before = clip.samples;
    clip.Pack();
    EXPECT_TRUE(clip.samples.empty());
    ASSERT_EQ(clip.Frames(), 1'000u);
    for (std::size_t i = 0; i < before.size(); ++i)
        ASSERT_NEAR(clip.Sample(i), before[i], 0.02f / 32'000.0f) << i;
}

TEST(SoundClip, PackingSilenceStaysSilent) {
    SoundClip clip;
    clip.samples.assign(480, 0.0f);
    clip.Pack();
    ASSERT_EQ(clip.Frames(), 480u);
    EXPECT_EQ(clip.Sample(100), 0.0f);
}
