// What a hit does to an animal: health, flight from the place of the hit, healing and a death
// that the rest of the living world takes like any other.
#include "ai/CreatureWounds.h"

#include "ai/CreatureBrainSystem.h"
#include "ai/CreatureReproductionSystem.h"
#include "ai/CreatureSpeciesRegistry.h"
#include "ai/DecompositionSystem.h"
#include "ai/EcologyHash.h"
#include "ai/SteeringConsumer.h"
#include "components/AlarmComponents.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "components/DecayComponents.h"
#include "components/MortalComponents.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <entt/entt.hpp>
#include <limits>
#include <string>

namespace {
namespace A = luminumbra::ai;
namespace C = Luminumbra::Components;
constexpr float kDt = 1.0f / 30.0f;
constexpr A::CreatureWoundRules kRules;
constexpr std::array<float, 2> kFromWest{-5.0f, 0.0f};

entt::entity Animal(entt::registry& r, float x = 0.0f, bool predator = false) {
    const auto e = r.create();
    r.emplace<C::SimulationIdentityComponent>(e).id =
        static_cast<std::uint64_t>(r.storage<C::CreatureComponent>().size()) + 1u;
    r.emplace<C::TransformComponent>(e).position = Luminumbra::Vec3(x, 0.0f, 0.0f);
    auto& creature = r.emplace<C::CreatureComponent>(e);
    creature.is_predator = predator;
    creature.move_speed = 2.0f;
    creature.stamina = 1.0f;
    creature.hunger = 0.05f;
    return e;
}

std::uint32_t Health(const entt::registry& r, entt::entity e, std::uint64_t tick) {
    const auto* wound = r.try_get<C::CreatureWoundComponent>(e);
    return wound ? A::CreatureHealthAt(*wound, tick) : A::kFullCreatureHealth;
}

TEST(CreatureWounds, LossFollowsDamageToughnessAndSize) {
    EXPECT_EQ(A::CreatureHealthLoss(35, 100, 1.0f), 350'000u);
    EXPECT_EQ(A::CreatureHealthLoss(35, 200, 1.0f), 175'000u);
    EXPECT_EQ(A::CreatureHealthLoss(35, 100, 2.0f), 175'000u);
    EXPECT_EQ(A::CreatureHealthLoss(0, 100, 1.0f), 0u);
    EXPECT_EQ(A::CreatureHealthLoss(100, 100, 1.0f), A::kFullCreatureHealth);
    EXPECT_EQ(A::CreatureHealthLoss(std::numeric_limits<std::uint32_t>::max(), 1, 0.0f),
              A::kFullCreatureHealth);
    EXPECT_EQ(A::CreatureHealthLoss(50, 100, std::numeric_limits<float>::quiet_NaN()), 500'000u);
}

TEST(CreatureWounds, HealingStartsAfterRestAndEndsAtFull) {
    C::CreatureWoundComponent wound;
    wound.health = 400'000;
    wound.hit_tick = 100;
    EXPECT_EQ(A::CreatureHealthAt(wound, 100), 400'000u);
    EXPECT_EQ(A::CreatureHealthAt(wound, 100 + kRules.rest_ticks), 400'000u);
    EXPECT_EQ(A::CreatureHealthAt(wound, 101 + kRules.rest_ticks), 400'000u + kRules.heal_per_tick);
    EXPECT_EQ(A::CreatureHealthAt(wound, std::numeric_limits<std::uint64_t>::max()),
              A::kFullCreatureHealth);
    EXPECT_EQ(A::CreatureHealthAt(wound, 5), 400'000u) << "a clock that ran back heals nothing";
}

TEST(CreatureWounds, HitsAddUpAndTheLastOneKills) {
    entt::registry r;
    const auto e = Animal(r);
    r.emplace<C::MortalComponent>(e);
    r.emplace<C::AlarmComponent>(e);
    EXPECT_EQ(A::HurtCreature(r, e, 0, kFromWest, 10, nullptr), A::CreatureHurt::Nothing);
    EXPECT_FALSE(r.all_of<C::CreatureWoundComponent>(e));
    EXPECT_EQ(A::HurtCreature(r, e, 60, kFromWest, 10, nullptr), A::CreatureHurt::Wounded);
    EXPECT_EQ(Health(r, e, 10), 400'000u);
    EXPECT_FLOAT_EQ(r.get<C::AlarmComponent>(e).level, 1.0f);
    EXPECT_FALSE(r.get<C::CreatureComponent>(e).eaten);
    EXPECT_EQ(A::HurtCreature(r, e, 60, kFromWest, 11, nullptr), A::CreatureHurt::Killed);
    EXPECT_TRUE(r.get<C::CreatureComponent>(e).eaten);
    EXPECT_EQ(r.get<C::MortalComponent>(e).dead, 1);
    EXPECT_TRUE(A::DecompIsDead(r, e));
    EXPECT_FALSE(r.all_of<C::CreatureWoundComponent>(e));
    EXPECT_EQ(A::HurtCreature(r, e, 60, kFromWest, 12, nullptr), A::CreatureHurt::Nothing)
        << "a carcass cannot be hurt";
}

TEST(CreatureWounds, SpeciesDataDecidesHowMuchAnAnimalTakes) {
    A::CreatureSpeciesRegistry species;
    std::string error;
    ASSERT_TRUE(species.AddFromJsonText(R"({"id":"tough","health":200})", error)) << error;
    entt::registry r;
    const auto tough = Animal(r);
    r.get<C::CreatureComponent>(tough).species_id = C::CreatureSpeciesId16("tough");
    const auto other = Animal(r);
    r.get<C::CreatureComponent>(other).species_id = C::CreatureSpeciesId16("other");
    (void)A::HurtCreature(r, tough, 50, kFromWest, 1, &species);
    (void)A::HurtCreature(r, other, 50, kFromWest, 1, &species);
    EXPECT_EQ(Health(r, tough, 1), 750'000u);
    EXPECT_EQ(Health(r, other, 1), 500'000u);
}

TEST(CreatureWounds, AHurtAnimalRunsFromThePlaceOfTheHitAndThenStops) {
    for (const bool predator : {false, true}) {
        SCOPED_TRACE(predator);
        entt::registry r;
        const auto e = Animal(r, 0.0f, predator);
        ASSERT_EQ(A::HurtCreature(r, e, 10, kFromWest, 1, nullptr), A::CreatureHurt::Wounded);
        for (std::uint64_t tick = 2; tick < 32; ++tick) {
            A::AdvanceCreatureWounds(r, tick);
            A::RunCreatureBrainSystemOnTick(r, kDt);
        }
        const auto& at = r.get<C::TransformComponent>(e).position;
        EXPECT_GT(at.x, 0.5f);
        EXPECT_NEAR(at.z, 0.0f, 0.01f);
        A::AdvanceCreatureWounds(r, kRules.flee_ticks);
        EXPECT_TRUE(r.get<C::CreatureWoundComponent>(e).flees);
        A::AdvanceCreatureWounds(r, 1 + kRules.flee_ticks);
        EXPECT_FALSE(r.get<C::CreatureWoundComponent>(e).flees);
    }
}

TEST(CreatureWounds, AHealedWoundLeavesNoTrace) {
    entt::registry r;
    const auto e = Animal(r);
    const auto before = A::ComputeEcologySubHash(r);
    (void)A::HurtCreature(r, e, 10, kFromWest, 50, nullptr);
    EXPECT_NE(A::ComputeEcologySubHash(r), before);
    const auto healed = 50 + kRules.rest_ticks + 100'000 / kRules.heal_per_tick + 1;
    A::AdvanceCreatureWounds(r, healed - 1);
    EXPECT_TRUE(r.all_of<C::CreatureWoundComponent>(e));
    A::AdvanceCreatureWounds(r, healed);
    EXPECT_FALSE(r.all_of<C::CreatureWoundComponent>(e));
    EXPECT_EQ(A::ComputeEcologySubHash(r), before);
}

TEST(CreatureWounds, AHuntersHealedWoundStaysThroughItsCalmPeriod) {
    A::CreatureSpeciesRegistry species;
    std::string error;
    ASSERT_TRUE(species.AddFromJsonText(
        R"({"id":"hunter","predator":true,"health":140,"attack":{"calm_ticks":2700}})", error))
        << error;
    entt::registry r;
    const auto e = Animal(r, 0.0f, true);
    r.get<C::CreatureComponent>(e).species_id = C::CreatureSpeciesId16("hunter");
    const auto before = A::ComputeEcologySubHash(r);
    ASSERT_EQ(A::HurtCreature(r, e, 1, kFromWest, 50, &species), A::CreatureHurt::Wounded);
    const auto loss = A::CreatureHealthLoss(1, 140, 1.0f);
    const auto healed =
        50 + kRules.rest_ticks + (loss + kRules.heal_per_tick - 1) / kRules.heal_per_tick;
    const auto calm_until = 50 + kRules.flee_ticks + 2700;
    ASSERT_LT(healed, calm_until);

    A::AdvanceCreatureWounds(r, healed, &species);
    ASSERT_TRUE(r.all_of<C::CreatureWoundComponent>(e));
    EXPECT_EQ(Health(r, e, healed), A::kFullCreatureHealth);
    EXPECT_FALSE(r.get<C::CreatureWoundComponent>(e).flees);
    EXPECT_EQ(A::CreatureCalmUntil(r.get<C::CreatureWoundComponent>(e), healed, 2700), calm_until);

    A::AdvanceCreatureWounds(r, calm_until - 1, &species);
    ASSERT_TRUE(r.all_of<C::CreatureWoundComponent>(e));

    A::AdvanceCreatureWounds(r, calm_until, &species);
    EXPECT_FALSE(r.all_of<C::CreatureWoundComponent>(e));
    EXPECT_EQ(A::ComputeEcologySubHash(r), before);
}

TEST(CreatureWounds, ANewClockDoesNotKeepAnAnimalFleeing) {
    entt::registry r;
    const auto e = Animal(r);
    (void)A::HurtCreature(r, e, 10, kFromWest, 1'000'000, nullptr);
    A::AdvanceCreatureWounds(r, 5);
    A::AdvanceCreatureWounds(r, 5 + kRules.flee_ticks);
    EXPECT_FALSE(r.get<C::CreatureWoundComponent>(e).flees);
}

// The carcass of a killed animal goes the way of one that died of age, and its place in the
// population is free for a birth from the moment of death.
TEST(CreatureWounds, AKilledAnimalIsCountedAndReplacedLikeAnyOtherDeath) {
    entt::registry r;
    const auto mate = [&](bool female) {
        const auto e = Animal(r);
        auto& genome = r.emplace<C::CreatureGenomeComponent>(e);
        genome.female = female;
        genome.age_ticks = 1'000'000;
        return e;
    };
    mate(true);
    mate(false);
    const auto third = Animal(r, 200.0f);
    A::ReproductionTuning tuning;
    tuning.courtship_ticks = 1;
    tuning.species_capacity = 3;
    ASSERT_EQ(A::RunMatingResolveOnTick(r, 1, 0, tuning).born, 0) << "the population is full";
    ASSERT_EQ(A::HurtCreature(r, third, 100, kFromWest, 1, nullptr), A::CreatureHurt::Killed);
    EXPECT_EQ(A::RunMatingResolveOnTick(r, 2, 0, tuning).born, 1);
    EXPECT_EQ(A::RunMatingResolveOnTick(r, 3, 0, tuning).born, 0) << "only one place was free";

    entt::registry fields;
    const auto killed = Animal(fields);
    const auto aged = Animal(fields, 50.0f);
    for (const auto e : {killed, aged}) {
        fields.emplace<C::MortalComponent>(e);
        fields.emplace<C::DecayComponent>(e);
    }
    (void)A::HurtCreature(fields, killed, 100, kFromWest, 1, nullptr);
    fields.get<C::CreatureComponent>(aged).eaten = true; // the marks of the lifespan step
    fields.get<C::MortalComponent>(aged).dead = 1;
    // Both carcasses finish decaying in the same step.
    int finished = 0;
    for (std::uint64_t tick = 0; tick < 100'000 && finished == 0; ++tick)
        finished = A::RunDecompositionOnTick(fields, tick).finished;
    EXPECT_EQ(finished, 2);
}
} // namespace
