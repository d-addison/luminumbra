// Warmth, wetness and food: the rules, shelter, the record and the slowed body.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/body/BodyResources.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/Hearths.h"

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace body = luminumbra::body;
using Luminumbra::ComponentCodec;
using Luminumbra::ComponentRecord;
using Luminumbra::Systems::PhysicsSystem;
using Luminumbra::world::BodyNeeds;
using Luminumbra::world::BodyNeedsModule;
using Luminumbra::world::BodyNeedsRules;
using Luminumbra::world::BodySurroundings;
using Luminumbra::world::GameSession;
using Luminumbra::world::Hearths;
using Luminumbra::world::kFullNeed;
using Person = BodyNeedsModule::Person;
using Probe = BodyNeedsModule::Probe;

constexpr int kSecond = 30;
constexpr int kMinute = 60 * kSecond;
constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 1, 1};
constexpr BodySurroundings kStorm{.rain_milli = 1000, .sky_open_milli = 1000};

BodyNeeds After(BodyNeeds needs, const BodySurroundings& around, int ticks) {
    for (int i = 0; i < ticks; ++i)
        BodyNeedsRules::Advance(needs, around);
    return needs;
}

// --- Rules ---

TEST(BodyNeedsRulesTest, RainWetsOnlyThroughTheOpenSky) {
    EXPECT_EQ(After({}, kStorm, 2 * kMinute).wetness, kFullNeed);
    EXPECT_LT(After({}, kStorm, kMinute).wetness, 600'000u);
    const BodySurroundings roof{.rain_milli = 1000, .sky_open_milli = 0};
    EXPECT_EQ(After({}, roof, 10 * kMinute).wetness, 0u);
    // Under a roof wet clothes dry although it rains outside.
    EXPECT_LT(After({.wetness = kFullNeed}, roof, kMinute).wetness, kFullNeed);
    const BodySurroundings half{.rain_milli = 1000, .sky_open_milli = 500};
    EXPECT_EQ(After({}, half, kMinute).wetness, After({}, kStorm, kMinute).wetness / 2);
}

TEST(BodyNeedsRulesTest, WaterWetsUpToItsDepth) {
    const BodySurroundings wade{.water_mm = 300};
    EXPECT_EQ(After({}, wade, 10 * kSecond).wetness, 300'000u);
    EXPECT_EQ(After({}, {.water_mm = 5'000}, 10 * kSecond).wetness, kFullNeed);
    // Above shallow water a soaked body dries.
    const auto wetter = After({.wetness = kFullNeed}, wade, kMinute);
    EXPECT_LT(wetter.wetness, kFullNeed);
    EXPECT_GT(wetter.wetness, 300'000u);
}

TEST(BodyNeedsRulesTest, FireDriesAndWarmsFasterWhenBiggerAndCloser) {
    const BodyNeeds cold{.warmth = 200'000, .wetness = kFullNeed};
    const auto none = After(cold, {}, kMinute);
    const auto weak = After(cold, {.fire_milli = 300}, kMinute);
    const auto full = After(cold, {.fire_milli = 1000}, kMinute);
    EXPECT_LT(weak.wetness, none.wetness);
    EXPECT_LT(full.wetness, weak.wetness);
    EXPECT_GT(weak.warmth, none.warmth);
    EXPECT_GT(full.warmth, weak.warmth);
    const auto done = After(cold, {.fire_milli = 1000}, 2 * kMinute);
    EXPECT_EQ(done.wetness, 0u);
    EXPECT_EQ(done.warmth, kFullNeed);

    EXPECT_EQ(BodyNeedsRules::FireWarmth(1000, 0), 1000u);
    EXPECT_EQ(BodyNeedsRules::FireWarmth(1000, 1'000 * 1'000), 1000u);
    EXPECT_EQ(BodyNeedsRules::FireWarmth(1000, 3'000 * 3'000), 0u);
    EXPECT_EQ(BodyNeedsRules::FireWarmth(1000, 100'000LL * 100'000LL), 0u);
    const auto between = BodyNeedsRules::FireWarmth(1000, 2'000 * 2'000);
    EXPECT_GT(between, 0u);
    EXPECT_LT(between, 1000u);
    EXPECT_EQ(BodyNeedsRules::FireWarmth(500, 1'000 * 1'000), 500u);
}

TEST(BodyNeedsRulesTest, WetnessCoolsAndDryAirWarmsAgain) {
    const auto soaked = After({}, kStorm, 60 * kMinute);
    EXPECT_EQ(soaked.warmth, BodyNeedsRules::kTuning.soaked_warmth);
    EXPECT_EQ(After(soaked, {}, 60 * kMinute).warmth, kFullNeed);
}

TEST(BodyNeedsRulesTest, FoodLastsHours) {
    EXPECT_GT(After({}, {}, 120 * kMinute).food, 0u);
    EXPECT_EQ(After({}, {}, 240 * kMinute).food, 0u);
}

TEST(BodyNeedsRulesTest, LowValuesSlowRecoveryFirstThenSpeedAndStopAtTheFloor) {
    const auto& t = BodyNeedsRules::kTuning;
    EXPECT_EQ(BodyNeedsRules::Condition({}), body::BodyCondition{});
    for (auto value : {&BodyNeeds::warmth, &BodyNeeds::food}) {
        BodyNeeds needs;
        needs.*value = t.tired;
        EXPECT_EQ(BodyNeedsRules::Condition(needs), body::BodyCondition{});
        needs.*value = t.slow;
        const auto tired = BodyNeedsRules::Condition(needs);
        EXPECT_LT(tired.recovery_ppm, body::kRigUnit);
        EXPECT_EQ(tired.speed_ppm, body::kRigUnit);
        needs.*value = 0;
        const auto worst = BodyNeedsRules::Condition(needs);
        EXPECT_EQ(worst.recovery_ppm, t.recovery_floor_ppm);
        EXPECT_EQ(worst.speed_ppm, t.speed_floor_ppm);
    }
    // Wet alone slows only the recovery.
    const auto wet = BodyNeedsRules::Condition({.wetness = kFullNeed});
    EXPECT_LT(wet.recovery_ppm, body::kRigUnit);
    EXPECT_EQ(wet.speed_ppm, body::kRigUnit);
    // Everything at once is no worse than the worst alone, for as long as you like.
    const auto all = After({.warmth = 0, .wetness = kFullNeed, .food = 0}, kStorm, 60 * kMinute);
    EXPECT_GE(BodyNeedsRules::Condition(all).speed_ppm, t.speed_floor_ppm);
    EXPECT_GE(BodyNeedsRules::Condition(all).recovery_ppm, t.recovery_floor_ppm);
    EXPECT_GT(t.speed_floor_ppm, 0);
    EXPECT_GT(t.recovery_floor_ppm, 0);
}

TEST(BodyNeedsRulesTest, SurvivalComesSoonerSlowsMoreAndNeverStopsAnyone) {
    const auto& gentle = BodyNeedsRules::kTuning;
    const auto& hard = BodyNeedsRules::Tuning(true);
    EXPECT_EQ(&BodyNeedsRules::Tuning(false), &gentle);
    const auto after = [&](const BodySurroundings& around, int ticks) {
        BodyNeeds needs;
        for (int i = 0; i < ticks; ++i)
            BodyNeedsRules::Advance(needs, around, hard);
        return needs;
    };
    EXPECT_LT(after(kStorm, 20 * kSecond).warmth, After({}, kStorm, 20 * kSecond).warmth);
    EXPECT_GT(after(kStorm, 20 * kSecond).wetness, After({}, kStorm, 20 * kSecond).wetness);
    EXPECT_LT(after({}, 30 * kMinute).food, After({}, {}, 30 * kMinute).food);
    EXPECT_GT(after({}, 60 * kMinute).food, 0u) << "one meal lasts an hour";
    EXPECT_EQ(after({}, 90 * kMinute).food, 0u);

    const BodyNeeds worst{.warmth = 0, .wetness = kFullNeed, .food = 0};
    EXPECT_LT(BodyNeedsRules::Condition(worst, hard).speed_ppm,
              BodyNeedsRules::Condition(worst).speed_ppm);
    EXPECT_LT(BodyNeedsRules::Condition(worst, hard).recovery_ppm,
              BodyNeedsRules::Condition(worst).recovery_ppm);
    EXPECT_GE(BodyNeedsRules::Condition(worst, hard).speed_ppm, body::kRigUnit / 2);
    EXPECT_GT(BodyNeedsRules::Condition(worst, hard).recovery_ppm, 0);
    EXPECT_EQ(BodyNeedsRules::Condition({}, hard), body::BodyCondition{});
}

// --- The body that is slowed ---

TEST(BodyConditionTest, ScalesSpeedAndRecoveryAndIsNeutralByDefault) {
    std::string error;
    const auto policy = luminumbra::game::CompileBalancedBiped(error);
    ASSERT_NE(policy, nullptr) << error;
    body::BodyState state;
    state.key = kPlayer;
    state.stamina = 5000;
    body::BodyModifiers neutral;
    ASSERT_TRUE(body::ResolveResources(*policy->profile, {}, state, neutral));
    EXPECT_EQ(neutral.speed_ppm, body::kRigUnit);
    EXPECT_EQ(neutral.recovery_gain, 30);
    ASSERT_TRUE(neutral.stamina_enabled);

    body::BodyModifiers slowed;
    ASSERT_TRUE(
        body::ResolveResources(*policy->profile,
                               {.condition = {.speed_ppm = 800'000, .recovery_ppm = 400'000}},
                               state,
                               slowed));
    EXPECT_EQ(slowed.speed_ppm, 800'000);
    EXPECT_EQ(slowed.recovery_gain, 12);

    const auto rested = [&](std::uint16_t gain) {
        body::BodyState proposed = state;
        body::BodyResources clocks;
        for (int i = 0; i < 25; ++i)
            (void)body::AdvanceResources(true, false, true, gain, clocks, proposed);
        return proposed.stamina;
    };
    EXPECT_EQ(rested(neutral.recovery_gain), 5000 + 10 * 30);
    EXPECT_EQ(rested(slowed.recovery_gain), 5000 + 10 * 12);
}

// --- Shelter against real collision ---

// A flat slab over 16 x 16 m at `height`.
std::unique_ptr<Luminumbra::Chunk> Slab(float height) {
    auto chunk = std::make_unique<Luminumbra::Chunk>(Luminumbra::IVec3(0));
    constexpr std::size_t kSide = Luminumbra::CHUNK_SIZE_X + 1;
    chunk->heightmap_data.assign(kSide * kSide, height);
    return chunk;
}

TEST(ShelterTest, ARoofClosesTheSkyAndAnAvatarDoesNot) {
    PhysicsSystem physics;
    physics.startup();
    const glm::vec3 below(8.0f, 4.0f, 8.0f);
    EXPECT_EQ(physics.sky_open_milli(below), 1000u);
    EXPECT_FALSE(physics.world_blocks(below, below + glm::vec3(0.0f, 10.0f, 0.0f)));

    // Someone frozen right above is a static capsule, but no roof.
    const auto slot = physics.create_avatar_character(below + glm::vec3(0.0f, 1.0f, 0.0f));
    physics.set_avatar_frozen(slot, true, below + glm::vec3(0.0f, 1.0f, 0.0f));
    ASSERT_TRUE(physics.audio_raycast(below, below + glm::vec3(0.0f, 10.0f, 0.0f)).hit);
    EXPECT_EQ(physics.sky_open_milli(below), 1000u);

    auto roof = Slab(8.0f);
    ASSERT_TRUE(physics.add_chunk_collision(*roof));
    EXPECT_TRUE(physics.world_blocks(below, below + glm::vec3(0.0f, 10.0f, 0.0f)));
    EXPECT_EQ(physics.sky_open_milli(below), 0u);
    EXPECT_EQ(physics.sky_open_milli({8.0f, 9.0f, 8.0f}), 1000u);
    // At the edge of the roof the ray that leans out is free.
    const auto edge = physics.sky_open_milli({0.5f, 4.0f, 8.0f});
    EXPECT_GT(edge, 0u);
    EXPECT_LT(edge, 1000u);
}

// --- The module ---

struct World {
    Hearths hearths;
    BodyNeedsModule needs{hearths};
    std::uint64_t tick = 0;
    std::uint32_t rain = 0;
    std::uint32_t sky = 1000;
    bool wall = false;
    int sky_probes = 0;
    int walls_probed = 0;

    void Pass(const std::vector<Person>& people, int ticks = 1) {
        const Probe probe{.rain_milli = [&](const glm::vec3&) { return rain; },
                          .sky_open_milli =
                              [&](const glm::vec3&) {
                                  ++sky_probes;
                                  return sky;
                              },
                          .blocked =
                              [&](const glm::vec3&, const glm::vec3&) {
                                  ++walls_probed;
                                  return wall;
                              }};
        for (int i = 0; i < ticks; ++i)
            needs.Advance(++tick, people, probe);
    }
    void Fire(const glm::vec3& at) {
        const auto id = hearths.Place(at, 0, 8).id;
        for (int i = 0; i < 4; ++i)
            ASSERT_TRUE(hearths.Add(id).ok());
        ASSERT_TRUE(hearths.Light(id).ok());
        ASSERT_GT(Hearths::Rules().Read(hearths.Find(id)->bed).heat_milli, 900u);
    }
    std::vector<ComponentRecord> Records() {
        std::vector<ComponentRecord> out;
        const auto module = needs.Module();
        EXPECT_TRUE(module.components.at(0).encode(&needs, entt::registry{}, out));
        return out;
    }
};

Person At(std::uint64_t id, float x) {
    return {{body::BodyKind::Avatar, id, 1}, glm::vec3(x, 0.0f, 0.0f), 0};
}

TEST(BodyNeedsTest, EveryoneNearTheFireWarmsUpUnlessAWallIsBetween) {
    World world;
    world.Fire(glm::vec3(0.0f));
    const std::vector people{At(1, 1.0f), At(2, -2.0f), At(3, 5.0f)};
    world.Pass(people);
    const BodyNeeds cold{.warmth = 100'000, .wetness = kFullNeed};
    for (std::uint64_t id : {1u, 2u, 3u})
        ASSERT_TRUE(world.needs.Set(id, cold));
    world.walls_probed = 0;
    world.Pass(people, 30 * kSecond);
    // The third is out of reach and costs no ray.
    EXPECT_EQ(world.walls_probed, 2 * 30 * kSecond);
    EXPECT_GT(world.needs.Find(1)->needs.warmth, world.needs.Find(2)->needs.warmth);
    EXPECT_GT(world.needs.Find(2)->needs.warmth, world.needs.Find(3)->needs.warmth);
    EXPECT_LT(world.needs.Find(1)->needs.wetness, world.needs.Find(3)->needs.wetness);

    for (std::uint64_t id : {1u, 3u})
        ASSERT_TRUE(world.needs.Set(id, cold));
    world.wall = true;
    world.Pass(people, 30 * kSecond);
    EXPECT_EQ(world.needs.Find(1)->needs, world.needs.Find(3)->needs);
}

TEST(BodyNeedsTest, TheSkyIsMeasuredTwiceASecondAndSaved) {
    World world;
    world.sky = 0;
    world.rain = 1000;
    world.Pass({At(1, 0.0f)});
    EXPECT_EQ(world.sky_probes, 1);
    EXPECT_EQ(world.needs.Find(1)->sky_open_milli, 0u);
    EXPECT_EQ(world.needs.Find(1)->needs.wetness, 0u);
    world.sky_probes = 0;
    world.Pass({At(1, 0.0f)}, kSecond);
    EXPECT_EQ(world.sky_probes, 2);
}

TEST(BodyNeedsTest, EatingFillsUpAndRefusesNothingOrAFullBody) {
    World world;
    world.Pass({At(1, 0.0f)});
    ASSERT_TRUE(world.needs.Set(1, {.food = 100'000}));
    EXPECT_FALSE(world.needs.Eat(1, 0));
    EXPECT_FALSE(world.needs.Eat(2, 500'000));
    EXPECT_TRUE(world.needs.Eat(1, 500'000));
    EXPECT_EQ(world.needs.Find(1)->needs.food, 600'000u);
    EXPECT_TRUE(world.needs.Eat(1, 500'000));
    EXPECT_EQ(world.needs.Find(1)->needs.food, kFullNeed);
    EXPECT_FALSE(world.needs.Eat(1, 500'000));
    EXPECT_FALSE(world.needs.Set(1, {.warmth = kFullNeed + 1}));
}

TEST(BodyNeedsTest, ARecordOutlivesItsBodyUntilANewGeneration) {
    World world;
    world.Pass({At(2, 0.0f), At(1, 0.0f)});
    ASSERT_TRUE(world.needs.Set(1, {.food = 5'000}));
    world.Pass({At(2, 0.0f)}, kSecond);
    EXPECT_EQ(world.needs.Find(1)->needs.food, 5'000u);
    EXPECT_EQ(world.needs.All().front().key.id, 1u); // ascending, whatever the order was
    auto again = At(1, 0.0f);
    again.key.generation = 2;
    world.Pass({again});
    EXPECT_GT(world.needs.Find(1)->needs.food, 900'000u);
    EXPECT_EQ(world.needs.All().size(), 2u);
}

TEST(BodyNeedsTest, AFullListForgetsOnlySomeoneWhoLeft) {
    World world;
    std::vector<Person> people;
    for (std::uint64_t id = 1; id <= BodyNeedsModule::kMaxPeople; ++id)
        people.push_back(At(id, 0.0f));
    world.Pass(people);
    people.push_back(At(1'000, 0.0f));
    world.Pass(people);
    EXPECT_EQ(world.needs.Find(1'000), nullptr);
    people.erase(people.begin() + 4);
    world.Pass(people);
    EXPECT_NE(world.needs.Find(1'000), nullptr);
    EXPECT_EQ(world.needs.Find(5), nullptr);
    EXPECT_EQ(world.needs.All().size(), BodyNeedsModule::kMaxPeople);
}

TEST(BodyNeedsTest, SuspendedBodiesKeepTheirNeedsAndRecordsWhenFull) {
    World world;
    world.rain = 1'000;
    world.sky = 1'000;
    std::vector<Person> people;
    for (std::uint64_t id = 1; id <= BodyNeedsModule::kMaxPeople; ++id)
        people.push_back(At(id, 0.0f));
    world.Pass(people, 10);
    ASSERT_NE(world.needs.Find(5), nullptr);
    const auto paused = world.needs.Find(5)->needs;
    people[4].suspended = true;
    // A newcomer cannot evict a suspended player's retained record, and the
    // suspended player's needs do not drift in the rain.
    auto with_newcomer = people;
    with_newcomer.push_back(At(1'000, 0.0f));
    world.Pass(with_newcomer, 120);
    ASSERT_NE(world.needs.Find(5), nullptr);
    EXPECT_EQ(world.needs.Find(5)->needs, paused);
    EXPECT_EQ(world.needs.Find(1'000), nullptr);
    // Resuming restarts needs advancement from the preserved values.
    people[4].suspended = false;
    world.Pass(people, 60);
    EXPECT_NE(world.needs.Find(5)->needs, paused);
    EXPECT_LT(world.needs.Find(5)->needs.food, paused.food);
}

TEST(BodyNeedsTest, ARestoredWorldContinuesExactlyAndDamagedRecordsAreRefused) {
    World live;
    live.rain = 700;
    live.sky = 400;
    live.Fire(glm::vec3(0.0f));
    const std::vector people{At(1, 1.5f), At(7, 9.0f)};
    live.Pass(people, 5 * kSecond + 7);
    const auto saved = live.Records();
    ASSERT_EQ(saved.size(), 2u);

    World copy;
    copy.rain = live.rain;
    copy.sky = live.sky;
    copy.Fire(glm::vec3(0.0f));
    copy.tick = live.tick;
    const auto codec = copy.needs.Module().components.at(0);
    std::string reason;
    ASSERT_TRUE(codec.validate(saved, reason)) << reason;
    entt::registry registry;
    codec.decode(&copy.needs, registry, saved);
    EXPECT_EQ(copy.Records(), saved);
    live.Pass(people, 10 * kSecond);
    copy.Pass(people, 10 * kSecond);
    EXPECT_EQ(copy.Records(), live.Records());

    auto broken = saved;
    broken[0].bytes.pop_back();
    EXPECT_FALSE(codec.validate(broken, reason));
    for (std::size_t at = 4; at < saved[0].bytes.size(); at += 4) {
        broken = saved;
        broken[0].bytes[at + 3] = '\x7f';
        EXPECT_FALSE(codec.validate(broken, reason)) << at;
    }
    broken = saved;
    broken[0].entity = 0;
    EXPECT_FALSE(codec.validate(broken, reason));
}

TEST(BodyNeedsTest, TheSurvivalRuleIsSavedAndAGentleWorldSavesNothingNew) {
    World gentle;
    World hard;
    hard.needs.SetSurvival(true);
    EXPECT_TRUE(gentle.Records().empty());
    ASSERT_EQ(hard.Records().size(), 1u) << "also before anybody arrives";
    gentle.Pass({At(1, 0.0f)}, 10 * kSecond);
    hard.Pass({At(1, 0.0f)}, 10 * kSecond);
    EXPECT_LT(hard.needs.Find(1)->needs.food, gentle.needs.Find(1)->needs.food);
    const auto saved = hard.Records();
    ASSERT_EQ(saved.size(), 2u);

    World copy;
    copy.tick = hard.tick;
    const auto codec = copy.needs.Module().components.at(0);
    std::string reason;
    entt::registry registry;
    ASSERT_TRUE(codec.validate(saved, reason)) << reason;
    codec.decode(&copy.needs, registry, saved);
    EXPECT_TRUE(copy.needs.survival());
    EXPECT_EQ(copy.Records(), saved);
    copy.Pass({At(1, 0.0f)}, 10 * kSecond);
    hard.Pass({At(1, 0.0f)}, 10 * kSecond);
    EXPECT_EQ(copy.Records(), hard.Records());

    codec.decode(&copy.needs, registry, gentle.Records());
    EXPECT_FALSE(copy.needs.survival()) << "the save decides, not the world before it";

    for (const auto* bytes : {"", "\2", "\1\1"}) {
        auto broken = saved;
        broken.back().bytes = bytes;
        EXPECT_FALSE(codec.validate(broken, reason)) << broken.back().bytes.size();
    }
}

TEST(BodyNeedsSessionTest, JoinsAfterTheHearthsAndNotWithoutThem) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Hearths hearths;
    BodyNeedsModule needs(hearths);
    std::string error;
    GameSession alone;
    EXPECT_FALSE(needs.Register(alone, error));
    EXPECT_FALSE(error.empty());

    GameSession session(Luminumbra::world::OwnerContinuationOptions{.owner_continuation = true});
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(hearths.Register(session, error)) << error;
    ASSERT_TRUE(needs.Register(session, error)) << error;
    ASSERT_TRUE(session.CreateTransientWorld("Needs", "4242", "default"))
        << session.GetWorldOpenError();
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    // Nobody is here, so there is nothing to save.
    EXPECT_TRUE(needs.All().empty());
    EXPECT_FALSE(session.SetBodyCondition(kPlayer, {}));
    EXPECT_EQ(session.BodyWaterDepth(kPlayer), 0.0f);
}

// Someone who visits a world has their own one open too. Each shows its own fires.
TEST(BodyNeedsSessionTest, EachSessionOwnsItsFires) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    std::string error;
    const auto open = [&](GameSession& session) {
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
        EXPECT_TRUE(session.PlacedHearths().empty());
        ASSERT_TRUE(session.RegisterPlayModules(error)) << error;
        EXPECT_FALSE(session.RegisterPlayModules(error));
        ASSERT_TRUE(session.CreateTransientWorld("Fires", "4242", "default"))
            << session.GetWorldOpenError();
    };
    GameSession own;
    GameSession visited;
    ASSERT_NO_FATAL_FAILURE(open(own));
    ASSERT_NO_FATAL_FAILURE(open(visited));
    using namespace Luminumbra::Commands;
    ASSERT_EQ(
        visited
            .SubmitCommand("hearth.place 0 0 0 1",
                           {EntryPoint::Shortcut, Authority::Authoritative, Permission::Modify})
            .status,
        Status::Queued);
    for (auto* session : {&own, &visited})
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(visited.PlacedHearths().size(), 1u);
    EXPECT_TRUE(own.PlacedHearths().empty());
}

} // namespace
