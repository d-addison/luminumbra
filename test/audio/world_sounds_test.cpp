// What the world asks the sound engine for, with generated signals only.
//
// Red: a contact names the wrong surface, plays twice, an unknown surface passes
// unnoticed, or a sound outlives the state it came from.

#include "audio/WorldSounds.h"
#include "luminumbra_common/animation/ActionPose.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/body/TraversalAdmission.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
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
                            ASSERT_FALSE(sounds.empty()) << kind << ' ' << action;
                            for (const auto& sound : sounds)
                                if (sound.contact == SurfaceContact::None)
                                    names.insert(sound.event);
                        }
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
    EXPECT_EQ(run(AnimalDoing::Quiet, 5.0f), Events{});
    animal.species = {};
    EXPECT_EQ(run(AnimalDoing::Hunting, 1.0f), Events{"creature_unknown_call"});
    EXPECT_EQ(run(AnimalDoing::Quiet, 5.0f), Events{});
    animal.position.x = AnimalSounds::kSleepRangeM + 1.0f;
    EXPECT_EQ(run(AnimalDoing::Sleeping, 5.0f), Events{});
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

TEST(WorldSounds, CoverMovesWeatherFromOpenToSheltered) {
    const WeatherHeard storm{.wind_mps = {10.0f, 0.0f}, .precipitation = 0.8f};
    const auto open = SurroundingSounds({.position = kAt}, storm, {}, {});
    ASSERT_NE(Find(open, "wind_open"), nullptr);
    EXPECT_FLOAT_EQ(Intensity(*Find(open, "wind_open")), 0.5f);
    EXPECT_EQ(Find(open, "wind_open")->state.position, kAt - glm::vec3(10.0f, 0.0f, 0.0f));
    EXPECT_FLOAT_EQ(Intensity(*Find(open, "rain_open")), 0.8f);
    EXPECT_EQ(Find(open, "rain_sheltered"), nullptr);
    EXPECT_EQ(Find(open, "air_enclosed"), nullptr);

    const auto half = SurroundingSounds({.position = kAt, .openness = 0.5f}, storm, {}, {});
    EXPECT_NEAR(Find(half, "rain_open")->state.gain_db, -3.01f, 0.01f);
    EXPECT_NEAR(Find(half, "rain_sheltered")->state.gain_db, -3.01f, 0.01f);
    const auto cave = SurroundingSounds({.position = kAt, .openness = 0.0f}, storm, {}, {});
    EXPECT_EQ(Find(cave, "wind_open"), nullptr);
    EXPECT_NE(Find(cave, "wind_sheltered"), nullptr);
    EXPECT_FLOAT_EQ(Intensity(*Find(cave, "air_enclosed")), 1.0f);

    // Snow falls without the sound of rain, and calm air has no wind.
    const auto snow =
        SurroundingSounds({.position = kAt}, {.precipitation = 1.0f, .snow = true}, {}, {});
    EXPECT_TRUE(snow.empty());
}

TEST(WorldSounds, LeavesAndShoreSoundFromWhereTheyAre) {
    const glm::vec3 tree(8.0f, 6.0f, 1.0f), shore(-4.0f, 0.0f, 9.0f);
    const WeatherHeard breeze{.wind_mps = {0.0f, 5.0f}};
    const auto sounds = SurroundingSounds(
        {.position = kAt}, breeze, TreeHeard{.position = tree, .precipitation = 0.3f}, shore);
    EXPECT_EQ(Find(sounds, "leaves_wind")->state.position, tree);
    EXPECT_FLOAT_EQ(Intensity(*Find(sounds, "leaves_wind")), 0.25f);
    EXPECT_FLOAT_EQ(Wetness(*Find(sounds, "leaves_wind")), 0.3f);
    EXPECT_EQ(Find(sounds, "shore_water")->state.position, shore);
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

TEST(WorldSounds, FireFollowsTheBurningObject) {
    FireSounds fire;
    FireSource log{.key = 5, .position = kAt, .phase = FirePhase::Unburnt, .fuel = 1.0f};
    const auto frame = [&](float rain = 0.0f) {
        return fire.Frame({&log, 1}, glm::vec3(0.0f), rain);
    };
    EXPECT_TRUE(frame().empty());
    log.phase = FirePhase::Burning;
    auto sounds = frame();
    ASSERT_EQ(sounds.size(), 2u);
    EXPECT_EQ(sounds[0].event, "fire_catch");
    EXPECT_EQ(sounds[1].event, "fire_burn");
    EXPECT_EQ(sounds[1].state.position, kAt);
    const auto key = sounds[1].sustain;
    log.fuel = 0.4f;
    log.position.x += 1.0f; // Carried.
    sounds = frame(0.9f);
    ASSERT_EQ(sounds.size(), 1u); // It catches once.
    EXPECT_FLOAT_EQ(Intensity(sounds[0]), 0.4f);
    EXPECT_FLOAT_EQ(Wetness(sounds[0]), 0.9f);
    EXPECT_EQ(sounds[0].state.position, log.position);

    log.phase = FirePhase::Burnt;
    log.embers = 0.5f;
    sounds = frame();
    ASSERT_EQ(sounds.size(), 2u);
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
    ASSERT_EQ(sounds.size(), FireSounds::kMaxFires);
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
