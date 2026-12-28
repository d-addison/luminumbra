// Check the ecology slot and its contribution to the world hash when the same
// participants get different runtime handles.

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>

#include <entt/entt.hpp>

#include "ai/EcologyHash.h"
#include "components/AlarmComponents.h"
#include "components/CircadianComponents.h" //  v2 coverage
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "components/FieldEmitterComponents.h"
#include "components/ForagingComponents.h"
#include "components/InstinctComponents.h"
#include "components/PackHunterComponents.h"
#include "components/PlantComponents.h"
#include "components/SimulationIdentityComponent.h"
#include "components/ThirstComponents.h" //  v2 coverage
#include "persistence/WorldPersistenceRoundtrip.h"
#include "simulation/SimulationIdentity.h"

namespace {

namespace Comp = ::Luminumbra::Components;
using luminumbra::ai::ComputeEcologySubHash;

entt::entity Participant(entt::registry& registry, std::uint64_t id) {
    const auto entity = registry.create();
    registry.emplace<Comp::SimulationIdentityComponent>(entity, id);
    return entity;
}

// A small mixed roster: one predator (pack) + two prey (genome + alarm), with
// distinct state so the projection is non-trivial.
entt::entity PopulateRoster(entt::registry& r) {
    const auto predator = Participant(r, 1);
    {
        const auto e = predator;
        r.emplace<Comp::TransformComponent>(e).position = Luminumbra::Vec3(-6.0f, 0.0f, 9.0f);
        auto& cr = r.emplace<Comp::CreatureComponent>(e);
        cr.is_predator = true;
        cr.hunger = 0.9f;
        cr.move_speed = 4.2f;
        auto& pk = r.emplace<Comp::PackHunterComponent>(e);
        pk.coord_x = 0.3f;
        pk.coord_z = -0.4f;
        pk.in_pack = 1;
    }
    for (int i = 0; i < 2; ++i) {
        const auto e = Participant(r, 2u + static_cast<std::uint64_t>(i));
        r.emplace<Comp::TransformComponent>(e).position =
            Luminumbra::Vec3(-7.0f + i * 2.4f, 0.0f, -2.0f);
        auto& cr = r.emplace<Comp::CreatureComponent>(e);
        cr.is_predator = false;
        cr.hunger = 0.05f;
        cr.stamina = 1.0f;
        cr.move_speed = 3.0f;
        cr.wish_x = 0.5f * i;
        cr.wish_z = -0.25f * i;
        auto& gn = r.emplace<Comp::CreatureGenomeComponent>(e);
        gn.female = (i % 2 == 0);
        gn.age_ticks = 100u;
        gn.generation = 0u;
        r.emplace<Comp::AlarmComponent>(e).level = 0.2f * i;
    }
    return predator;
}

//  the hash is byte-exact across two identically-built rosters.
TEST(EcologyHash, DeterministicAcrossIdenticalRosters) {
    entt::registry a, b;
    PopulateRoster(a);
    PopulateRoster(b);
    const std::string ha = luminumbra::ai::ComputeEcologySubHash(a);
    const std::string hb = luminumbra::ai::ComputeEcologySubHash(b);
    EXPECT_FALSE(ha.empty());
    EXPECT_EQ(ha, hb);
}

TEST(EcologyHash, LastHunterDecisionChangesTheHash) {
    entt::registry registry;
    PopulateRoster(registry);
    const auto hunter = *registry.view<Comp::PackHunterComponent>().begin();
    auto& threat = registry.emplace<Comp::CreatureThreatComponent>(hunter);
    threat.target = 1;
    threat.seen_tick = 10;
    const auto before = luminumbra::ai::ComputeEcologySubHash(registry);
    ++threat.seen_tick;
    EXPECT_NE(before, luminumbra::ai::ComputeEcologySubHash(registry));
}

// Mutation coverage for the original creature fields.
TEST(EcologyHash, V2CoversEnergySpeciesSensoryThirstCircadian) {
    const auto base_hash = [] {
        entt::registry r;
        PopulateRoster(r);
        return luminumbra::ai::ComputeEcologySubHash(r);
    }();
    // Helper: rebuild the SAME roster, apply one mutation to the FIRST creature
    // (id-ordered), and expect the hash to move.
    auto mutated = [&](auto&& mutate) {
        entt::registry r;
        const auto predator = PopulateRoster(r);
        mutate(r, predator);
        return luminumbra::ai::ComputeEcologySubHash(r);
    };
    EXPECT_NE(base_hash, mutated([](entt::registry& r, entt::entity e) {
                  r.get<Comp::CreatureComponent>(e).energy = 0.123f;
              }))
        << "energy must move the ecology hash";
    EXPECT_NE(base_hash, mutated([](entt::registry& r, entt::entity e) {
                  r.get<Comp::CreatureComponent>(e).species_id = 777;
              }))
        << "species_id must move the ecology hash";
    EXPECT_NE(base_hash, mutated([](entt::registry& r, entt::entity e) {
                  auto* gn = r.try_get<Comp::CreatureGenomeComponent>(e);
                  if (gn == nullptr)
                      gn = &r.emplace<Comp::CreatureGenomeComponent>(e);
                  gn->vision_range = 55.5f;
              }))
        << "sensory genes must move the ecology hash";
    EXPECT_NE(base_hash, mutated([](entt::registry& r, entt::entity e) {
                  r.emplace<Comp::ThirstComponent>(e).thirst = 0.42f;
              }))
        << "thirst must move the ecology hash";
    EXPECT_NE(base_hash, mutated([](entt::registry& r, entt::entity e) {
                  r.emplace<Comp::CircadianComponent>(e).activity = 0.17f;
              }))
        << "circadian activity must move the ecology hash";
}

//  / additivity: an empty roster hashes to the EMPTY string (neutral value).
TEST(EcologyHash, EmptyRosterIsNeutral) {
    entt::registry r;
    EXPECT_EQ(luminumbra::ai::ComputeEcologySubHash(r), std::string());
    // A transform alone carries no ecology state.
    auto e = r.create();
    r.emplace<Comp::TransformComponent>(e);
    EXPECT_EQ(luminumbra::ai::ComputeEcologySubHash(r), std::string());
}

TEST(EcologyHash, OrderIndependentOverIdSortedState) {
    const auto build = [](entt::registry& registry, bool predator_first) {
        const auto spawn = [&](bool predator) {
            const auto entity = Participant(registry, predator ? 11 : 23);
            registry.emplace<Comp::TransformComponent>(entity).position.x = predator ? -6.0f : 4.0f;
            auto& creature = registry.emplace<Comp::CreatureComponent>(entity);
            creature.is_predator = predator;
            creature.hunger = predator ? 0.9f : 0.1f;
            return entity;
        };
        const auto first = spawn(predator_first);
        const auto second = spawn(!predator_first);
        return predator_first ? first : second;
    };
    entt::registry a, b;
    const auto predator_a = build(a, true);
    const auto predator_b = build(b, false);
    ASSERT_NE(predator_a, predator_b);
    const auto hash = ComputeEcologySubHash(a);
    ASSERT_FALSE(hash.empty());
    EXPECT_EQ(hash, ComputeEcologySubHash(b));
    const auto world = [](const entt::registry& registry) {
        return Luminumbra::Persistence::ComposeWorldHash(
            "chunks", "wind", "weather", "aether", "scent", ComputeEcologySubHash(registry), "");
    };
    EXPECT_EQ(world(a), world(b));
    b.get<Comp::CreatureComponent>(predator_b).last_action = 2;
    EXPECT_NE(hash, ComputeEcologySubHash(b));
    EXPECT_NE(world(a), world(b));
}

TEST(CompleteEcologyProjection, PermutingParticipantsPreservesReferencesAndFullWidthIds) {
    constexpr auto high = (std::uint64_t{1} << 48) + 7;
    const auto build = [=](entt::registry& registry, bool reverse) {
        const auto first = Participant(registry, reverse ? high : 7);
        const auto second = Participant(registry, reverse ? 7 : high);
        const auto actor = reverse ? second : first;
        const auto food = reverse ? first : second;
        registry.emplace<Comp::FoodSourceComponent>(food).amount = 9;
        registry.emplace<Comp::ForagerComponent>(actor).deliveries = 2;
        registry.emplace<Comp::SensesComponent>(actor).nearest_food_source = food;
        registry.emplace<Comp::ActionPlanComponent>(actor).plan.push_back(
            Comp::Action{.name = "fetch", .target = food});
        registry.emplace<Comp::CreatureComponent>(actor);
        registry.emplace<Comp::TransformComponent>(actor);
        return actor;
    };
    entt::registry a, b;
    const auto actor_a = build(a, false);
    const auto actor_b = build(b, true);
    ASSERT_NE(actor_a, actor_b);
    const auto hash = ComputeEcologySubHash(a);
    ASSERT_FALSE(hash.empty());
    EXPECT_EQ(hash, ComputeEcologySubHash(b));

    auto& plan = b.get<Comp::ActionPlanComponent>(actor_b).plan;
    const auto food = plan.front().target;
    plan.front().target = actor_b;
    EXPECT_NE(hash, ComputeEcologySubHash(b));
    plan.front().target = food;
    auto& identity = b.get<Comp::SimulationIdentityComponent>(food);
    identity.id += std::uint64_t{1} << 48;
    EXPECT_NE(hash, ComputeEcologySubHash(b));
    identity.id = high;
    EXPECT_EQ(hash, ComputeEcologySubHash(b));
    b.destroy(food);
    const auto dangling = ComputeEcologySubHash(b);
    EXPECT_NE(hash, dangling);
    b.get<Comp::SensesComponent>(actor_b).nearest_food_source = entt::null;
    EXPECT_NE(dangling, ComputeEcologySubHash(b));
}

TEST(CompleteEcologyProjection, IndependentRolesAndTheirStateEnterTheHashWithoutCreatures) {
    const auto check = []<class T>(void (*mutate)(T&)) {
        entt::registry registry;
        const auto entity = Participant(registry, 42);
        EXPECT_TRUE(ComputeEcologySubHash(registry).empty());
        auto& role = registry.emplace<T>(entity);
        const auto initial = ComputeEcologySubHash(registry);
        EXPECT_FALSE(initial.empty());
        mutate(role);
        EXPECT_NE(initial, ComputeEcologySubHash(registry));
        registry.remove<T>(entity);
        EXPECT_TRUE(ComputeEcologySubHash(registry).empty());
    };
    check(+[](Comp::ForagerComponent& role) { ++role.deliveries; });
    check(+[](Comp::FoodSourceComponent& role) { --role.amount; });
    check(+[](Comp::FieldEmitterComponent& role) { ++role.rate_raw_per_tick; });
    check(+[](Comp::WaterHoleComponent& role) { role.radius += 1.0f; });
    check(+[](Comp::OpportunityComponent& role) { role.action = "drink"; });
    check(+[](Comp::InstinctAgentComponent& role) { role.actor_id = "deer"; });
    check(+[](Comp::PerceptionComponent& role) { role.ear.gain += 0.5f; });
    check(+[](Comp::ScentSenseComponent& role) { role.strength += 0.5f; });
    check(+[](Comp::StimulusSubscriptionComponent& role) { role.subscriptions.emplace_back(); });
}

TEST(CompleteEcologyProjection, PhysicsParticipationExcludesRuntimeAvatarSlots) {
    entt::registry registry;
    const auto creature = Participant(registry, 9);
    registry.emplace<Comp::CreatureComponent>(creature);
    const auto walking = ComputeEcologySubHash(registry);
    auto& physics = registry.emplace<Comp::CreaturePhysicsComponent>(creature);
    const auto controlled = ComputeEcologySubHash(registry);
    EXPECT_NE(walking, controlled);
    physics.avatar_index = 123;
    EXPECT_EQ(ComputeEcologySubHash(registry), controlled);
}

TEST(CompleteEcologyProjection, PlantSourcesStayInTheirOwnSlotButShareTheIdSpace) {
    entt::registry registry;
    const auto plant = Participant(registry, 1);
    registry.emplace<Comp::PlantTag>(plant);
    registry.emplace<Comp::FieldEmitterComponent>(plant).rate_raw_per_tick = 100;
    EXPECT_TRUE(ComputeEcologySubHash(registry).empty());
    const auto actor = Participant(registry, 2);
    registry.emplace<Comp::SensesComponent>(actor).nearest_food_source = plant;
    const auto hash = ComputeEcologySubHash(registry);
    EXPECT_FALSE(hash.empty());
    registry.get<Comp::FieldEmitterComponent>(plant).rate_raw_per_tick = 200;
    EXPECT_EQ(hash, ComputeEcologySubHash(registry));
    registry.get<Comp::SimulationIdentityComponent>(plant).id = 3;
    EXPECT_NE(hash, ComputeEcologySubHash(registry));
    registry.get<Comp::SimulationIdentityComponent>(plant).id = 2;
    EXPECT_THROW(ComputeEcologySubHash(registry), std::invalid_argument);
}

TEST(CompleteEcologyProjection, ParticipantAdmissionUsesTheSharedCursorAndRefusesExhaustion) {
    using Ledger = Luminumbra::world::ActiveRegionLedger;
    using Luminumbra::simulation::CreateSimulationParticipant;
    Ledger ledger;
    entt::registry registry;
    EXPECT_THROW((void)CreateSimulationParticipant(registry), std::logic_error);
    registry.ctx().emplace<Luminumbra::simulation::SimulationIdentitySource>(&ledger);
    const auto first = CreateSimulationParticipant(registry);
    const auto id = registry.get<Comp::SimulationIdentityComponent>(first).id;
    registry.destroy(first);
    std::uint64_t ground_id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(ground_id));
    EXPECT_EQ(ground_id, id + 1);
    const auto next = CreateSimulationParticipant(registry);
    EXPECT_EQ(registry.get<Comp::SimulationIdentityComponent>(next).id, ground_id + 1);
    registry.emplace<Comp::WaterHoleComponent>(next);
    ASSERT_TRUE(ledger.reserve_persistent_ids(Ledger::kPersistentIdLimit));
    const auto before = ComputeEcologySubHash(registry);
    EXPECT_THROW((void)CreateSimulationParticipant(registry), std::length_error);
    EXPECT_EQ(registry.storage<entt::entity>().free_list(), 1u);
    EXPECT_EQ(ComputeEcologySubHash(registry), before);
    EXPECT_EQ(ledger.next_persistent_id(), Ledger::kPersistentIdLimit);
}

// Decoration in the session registry takes no identity and never reaches the hash.
TEST(CompleteEcologyProjection, ClientDressingIsNeitherIdentifiedNorHashed) {
    using Luminumbra::simulation::CreateClientDressing;
    entt::registry registry;
    PopulateRoster(registry);
    const auto roster_hash = ComputeEcologySubHash(registry);
    ASSERT_FALSE(roster_hash.empty());
    Luminumbra::world::ActiveRegionLedger ledger;
    registry.ctx().emplace<Luminumbra::simulation::SimulationIdentitySource>(&ledger);
    const auto cursor = ledger.next_persistent_id();

    const auto animal = CreateClientDressing(registry);
    registry.emplace<Comp::TransformComponent>(animal);
    registry.emplace<Comp::CreatureComponent>(animal).hunger = 0.4f;
    registry.emplace<Comp::WaterHoleComponent>(CreateClientDressing(registry)).radius = 6.0f;
    registry.emplace<Comp::ForagerComponent>(CreateClientDressing(registry));
    registry.emplace<Comp::FoodSourceComponent>(CreateClientDressing(registry));

    EXPECT_EQ(ledger.next_persistent_id(), cursor);
    EXPECT_FALSE(registry.all_of<Comp::SimulationIdentityComponent>(animal));
    EXPECT_EQ(ComputeEcologySubHash(registry), roster_hash);
    // The same entity without the tag is a participant and is refused without an identity.
    registry.remove<Comp::ClientDressingTag>(animal);
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
}

TEST(CompleteEcologyProjection, RegionalSnapshotKeepsItsBytesAndIncludesSessionPeers) {
    entt::registry registry;
    const auto creature = Participant(registry, 1);
    registry.emplace<Comp::TransformComponent>(creature);
    registry.emplace<Comp::CreatureComponent>(creature).species_id =
        Comp::CreatureSpeciesId16("grovestrider");
    registry.emplace<Comp::CreatureRegionComponent>(creature, 1u, 0, 0, 0u);
    registry.emplace<Comp::CreatureCoarseComponent>(creature);
    const auto snapshot = luminumbra::ai::BuildCreatureSnapshot(registry);
    const auto expected = Luminumbra::Persistence::StableChecksum(
        "ecology:v3:" + luminumbra::ai::SerializeCreatureSnapshot(snapshot));
    ASSERT_EQ(ComputeEcologySubHash(registry), expected);
    const auto water = Participant(registry, 2);
    registry.emplace<Comp::WaterHoleComponent>(water);
    const auto mixed = ComputeEcologySubHash(registry);
    EXPECT_NE(mixed, expected);
    registry.emplace<Comp::SensesComponent>(creature).nearest_water_source = water;
    EXPECT_NE(ComputeEcologySubHash(registry), mixed);
    EXPECT_THROW(luminumbra::ai::BuildCreatureSnapshot(registry), std::invalid_argument);
    registry.get<Comp::SimulationIdentityComponent>(water).id = 1;
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
}

TEST(CompleteEcologyProjection, RejectsMissingInvalidAndDuplicateIdentities) {
    entt::registry registry;
    registry.emplace<Comp::FoodSourceComponent>(Participant(registry, 7));
    const auto other = registry.create();
    registry.emplace<Comp::ForagerComponent>(other);
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
    auto& identity = registry.emplace<Comp::SimulationIdentityComponent>(other);
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
    identity.id = std::uint64_t{1} << 63;
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
    identity.id = 7;
    EXPECT_THROW(ComputeEcologySubHash(registry), std::logic_error);
    identity.id = 8;
    const auto target = registry.create();
    registry.emplace<Comp::SensesComponent>(other).nearest_threat = target;
    EXPECT_THROW(ComputeEcologySubHash(registry), std::invalid_argument);
}

//  the additivity guard, asserted on the StableChecksum algebra. Appending
// the `|ecology:` term changes the composite ONLY by that suffix; at the empty
// roster the appended value is empty, so the bytes added are EXACTLY "|ecology:"
// and the five existing sub-terms (the prefix) are byte-identical pre/post.
TEST(EcologyHash, AppendingEmptyEcologyAddsOnlyTheSuffix) {
    namespace P = ::Luminumbra::Persistence;
    // A stand-in for the pre-fold composite text (chunk|wind:..|...|scents:..).
    const std::string prefix = "chunkHASH|wind:WINDH|weather:WEATHERH|aether:AETHERH|scents:SCENTH";

    entt::registry empty;
    const std::string ecology_neutral = luminumbra::ai::ComputeEcologySubHash(empty);
    ASSERT_EQ(ecology_neutral, std::string()) << "empty roster must be neutral";

    // The post-fold composite is the checksum of (prefix + "|ecology:" + ecology).
    // With a neutral ecology the appended bytes are EXACTLY "|ecology:".
    const std::string composite_pre = P::StableChecksum(prefix);
    const std::string composite_post = P::StableChecksum(prefix + "|ecology:" + ecology_neutral);
    const std::string composite_expected = P::StableChecksum(prefix + "|ecology:");

    // The fold deliberately BUMPS the composite (bump #6)...
    EXPECT_NE(composite_pre, composite_post)
        << "approach (a): folding the 6th term is a deliberate canonical bump";
    //... but the bump is caused SOLELY by the appended `|ecology:` suffix over an
    // unchanged prefix (the five existing sub-terms are byte-identical).
    EXPECT_EQ(composite_post, composite_expected);

    // And a populated roster appends a NON-empty value (so the term is live, not
    // vestigial) — same prefix, different suffix bytes => different composite.
    entt::registry populated;
    PopulateRoster(populated);
    const std::string ecology_live = luminumbra::ai::ComputeEcologySubHash(populated);
    EXPECT_FALSE(ecology_live.empty());
    EXPECT_NE(P::StableChecksum(prefix + "|ecology:" + ecology_live), composite_expected);
}

} // namespace
