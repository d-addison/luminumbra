#include "../support/GameSessionTestWorld.h"
#include "../support/SystemConfigVariants.h"
#include "ai/CreatureCoarse.h"
#include "ai/CreaturePersistence.h"
#include "ai/CreatureReproductionSystem.h"
#include "ai/DistantPolicy.h"
#include "core/JobSystem.h"

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <limits>

namespace {
using namespace Luminumbra;
namespace C = Components;
namespace A = luminumbra::ai;
using world::GameSession;
using world::RegionKey;

class CreatureCoarse : public testing::Test {
protected:
    TestSupport::SpeciesIdentityFixture fixture;
    JobSystem jobs;
    GameSession session;
    unsigned square = 0; // animals allowed in one 64 m square; none authored at zero

    void Configure(GameSession& game) {
        game.SetRootPath(fixture.Root().string());
        game.SetJobSystem(&jobs);
        game.SetActiveRegionsEnabled(true);
        game.SetAetherStateEnabled(false);
        game.SetWeatherRainEnabled(false);
    }

    void Start(A::PopulationLimits caps = {16, 16, 16}, unsigned travel = 0, unsigned workers = 1) {
        jobs.startup(workers);
        fixture.Write("elk.json", R"({"id":"elk"})");
        const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
        std::filesystem::create_directories(path.parent_path());
        const nlohmann::json rules{{"coarse_need_rate_ppm", 17u},
                                   {"coarse_travel_m_per_cadence", travel},
                                   {"promote_distance_m", 512u},
                                   {"lifespan_cadences", 120u},
                                   {"reproduce_cadences", 5u}};
        nlohmann::json policy{{"schema", A::DistantPolicy::kSchema},
                              {"creature_species", {{"deer", rules}, {"elk", rules}}},
                              {"population",
                               {{"max_creatures", caps.max_creatures},
                                {"max_per_species", caps.max_per_species},
                                {"max_per_region", caps.max_per_region}}}};
        if (square != 0)
            policy["population"]["bounds"] = {{"player_distance_m", 0},
                                              {"predator_distance_m", 0},
                                              {"animals_per_square", square},
                                              {"predators_per_square", 1},
                                              {"active_near_player", caps.max_creatures},
                                              {"generalists", {"deer", "elk"}}};
        std::ofstream(path) << policy;
        Configure(session);
        ASSERT_TRUE(session.CreateWorld("Coarse", "777", "default")) << session.GetWorldOpenError();
        session.SetReplicatedSimulationAnchors({});
    }

    static void Tick(GameSession& game) {
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1);
        if (const auto& fault = game.GetRegionSchedulerFault())
            FAIL() << fault->message;
    }

    entt::entity Spawn(float x, bool female, const char* species = "deer") {
        auto& registry = session.GetRegistry();
        const auto entity = registry.create();
        registry.emplace<C::TransformComponent>(entity).position = {x, 0, 12};
        registry.emplace<C::CreatureComponent>(entity).species_id = C::CreatureSpeciesId16(species);
        registry.emplace<C::CreatureGenomeComponent>(entity).female = female;
        EXPECT_TRUE(session.AdmitCreature(entity));
        auto& coarse = registry.get<C::CreatureCoarseComponent>(entity);
        coarse.age_cadences = 90;
        coarse.reproduce_cadences = 5;
        coarse.courting_cadences = 2;
        return entity;
    }

    std::vector<world::RegionWork> Step(world::ActiveRegionLedger& ledger) {
        auto& registry = session.GetRegistry();
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {}, &ledger);
        std::vector<world::RegionWork> work;
        A::StepCoarseCreatures(registry,
                               admission,
                               *session.GetDistantPolicy(),
                               *session.GetSpeciesTable(),
                               {},
                               ledger,
                               777,
                               &jobs,
                               work);
        return work;
    }
};

class CoarsePopulation : public CreatureCoarse,
                         public testing::WithParamInterface<A::PopulationLimits> {};

TEST_P(CoarsePopulation, TwoPairsCompeteForOneSlotInMotherOrder) {
    ASSERT_NO_FATAL_FAILURE(Start(GetParam()));
    auto& registry = session.GetRegistry();
    const auto mother = Spawn(10, true);
    const auto father = Spawn(11, false);
    const auto refused = Spawn(40, true);
    const auto other = Spawn(41, false);
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(registry.view<C::CreatureComponent>().size(), 5u);
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor + 1);
    for (const auto entity : {mother, father})
        EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(entity).reproduce_cooldown_cadences, 5u);
    for (const auto entity : {refused, other})
        EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(entity).reproduce_cooldown_cadences, 0u);
    const auto born = registry.view<A::ReproductionBorn>();
    ASSERT_EQ(born.size(), 1u);
    const auto child = *born.begin();
    EXPECT_EQ(registry.get<C::CreatureRegionComponent>(child).persistent_id, cursor);
    EXPECT_EQ(registry.get<C::TransformComponent>(child).position.x, 10.0f);
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(child).age_cadences, 0u);
    EXPECT_EQ(registry.get<C::CreatureGenomeComponent>(child).age_ticks, 0u);
    EXPECT_EQ(registry.get<C::MortalComponent>(child).age_ticks, 0u);
    EXPECT_TRUE(session.SaveWorldState());
}
INSTANTIATE_TEST_SUITE_P(Policy,
                         CoarsePopulation,
                         testing::Values(A::PopulationLimits{5, 5, 5},
                                         A::PopulationLimits{8, 5, 8},
                                         A::PopulationLimits{8, 8, 5}));

TEST_F(CreatureCoarse, LifespanStopsTravelAndMatingAndNeedsSaturateOnce) {
    ASSERT_NO_FATAL_FAILURE(Start({8, 8, 8}, 1));
    auto& registry = session.GetRegistry();
    const auto mother = Spawn(10, true);
    const auto father = Spawn(11, false);
    auto& old = registry.get<C::CreatureCoarseComponent>(father);
    old.age_cadences = 119;
    old.travel_pending = true;
    old.destination_x = 1;
    registry.emplace<C::MortalComponent>(father);
    registry.emplace<C::DecayComponent>(father).decay_duration = 4;
    auto& survivor = registry.get<C::CreatureCoarseComponent>(mother);
    survivor.needs.push_back({"rest", 999990});
    survivor.reproduce_cadences = std::numeric_limits<std::uint64_t>::max();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(old.age_cadences, 120u);
    EXPECT_EQ(old.x_mm, 1000 * 11);
    EXPECT_TRUE(registry.get<C::CreatureComponent>(father).eaten);
    EXPECT_EQ(registry.get<C::MortalComponent>(father).dead, 1);
    EXPECT_EQ(registry.get<C::DecayComponent>(father).decay_ticks, 0u);
    EXPECT_EQ(survivor.hunger_ppm, 17u);
    EXPECT_EQ(survivor.thirst_ppm, 17u);
    EXPECT_EQ(survivor.needs.front().pressure_ppm, 1000000u);
    EXPECT_EQ(survivor.reproduce_cadences, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(survivor.courting_cadences, 0u);
    EXPECT_TRUE(registry.view<A::ReproductionBorn>().empty());
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(old.age_cadences, 120u);
    EXPECT_EQ(registry.get<C::DecayComponent>(father).decay_ticks, 1u);
    EXPECT_EQ(registry.get<C::CreatureGenomeComponent>(mother).age_ticks, 0u);
}

TEST_F(CreatureCoarse, GlobalCapacityReturnsOnlyAfterAnotherSpeciesCarcassRetires) {
    ASSERT_NO_FATAL_FAILURE(Start({3, 3, 3}));
    auto& registry = session.GetRegistry();
    Spawn(10, true);
    Spawn(11, false);
    const auto elder = Spawn(530, false, "elk");
    registry.emplace<A::ReproductionBorn>(elder);
    registry.emplace<C::DecayComponent>(elder).decay_duration = 1;
    registry.get<C::CreatureCoarseComponent>(elder).age_cadences = 119;
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    ASSERT_TRUE(registry.valid(elder));
    EXPECT_TRUE(registry.get<C::CreatureComponent>(elder).eaten);
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_FALSE(registry.valid(elder));
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor + 1);
    EXPECT_EQ(registry.view<C::CreatureComponent>().size(), 3u);
}

TEST_F(CreatureCoarse, CourtshipUsesPreviousNeedsAndBreaksInclusiveRadiusTiesById) {
    ASSERT_NO_FATAL_FAILURE(Start());
    auto& registry = session.GetRegistry();
    const auto mother = Spawn(10, true);
    const auto first = Spawn(12.6f, false);
    const auto second = Spawn(7.4f, false);
    const auto immature = Spawn(10, false);
    for (const auto entity : {mother, first, second, immature}) {
        auto& state = registry.get<C::CreatureCoarseComponent>(entity);
        state.tier = C::CreatureTier::Coarse;
        state.x_mm = entity == first ? 12600 : entity == second ? 7400 : 10000;
        state.z_mm = 12000;
        state.thirst_ppm = 300000;
    }
    registry.get<C::CreatureCoarseComponent>(immature).age_cadences = 89;
    auto ledger = session.GetActiveRegionLedger();
    ledger.schedule(world::WorldClock(1));
    const auto work = Step(ledger);
    ASSERT_EQ(work.size(), 1u);
    EXPECT_EQ(work.front().entity_updates, 5u);
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(first).reproduce_cooldown_cadences, 5u);
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(second).reproduce_cooldown_cadences, 0u);
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(immature).reproduce_cooldown_cadences, 0u);
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(mother).thirst_ppm, 300017u);
}

class CoarseGolden : public CreatureCoarse, public testing::WithParamInterface<unsigned> {};

TEST_P(CoarseGolden, EightTicksIncludeBirthTravelDeathAndReload) {
    ASSERT_NO_FATAL_FAILURE(Start({12, 12, 8}, 1, GetParam()));
    auto& registry = session.GetRegistry();
    Spawn(128, true);
    Spawn(129, false);
    const auto traveler = Spawn(-0.25f, false);
    auto& route = registry.get<C::CreatureCoarseComponent>(traveler);
    route.travel_pending = true;
    route.destination_x = 0;
    route.destination_z = 0;
    route.needs.push_back({"social", 1234});
    const auto elder = Spawn(-100, true);
    registry.get<C::CreatureCoarseComponent>(elder).age_cadences = 114;
    registry.emplace<C::MortalComponent>(elder);
    if (GetParam() == 2) {
        registry.sort<C::CreatureRegionComponent>(
            [](const auto& a, const auto& b) { return a.persistent_id < b.persistent_id; });
    }
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(registry.get<C::CreatureRegionComponent>(traveler).owner_x, 0);
    EXPECT_EQ(route.x_mm, 750);
    EXPECT_FALSE(route.travel_pending);
    for (int i = 1; i < 3; ++i)
        ASSERT_NO_FATAL_FAILURE(Tick(session));
    ASSERT_TRUE(session.SaveWorldState());
    GameSession reopened;
    Configure(reopened);
    ASSERT_TRUE(reopened.LoadWorld(session.GetMetadata().worldId)) << reopened.GetWorldOpenError();
    reopened.SetReplicatedSimulationAnchors({});
    EXPECT_EQ(A::ComputeEcologySubHash(registry), A::ComputeEcologySubHash(reopened.GetRegistry()));
    for (int i = 3; i < 8; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(session));
        ASSERT_NO_FATAL_FAILURE(Tick(reopened));
        EXPECT_EQ(A::ComputeEcologySubHash(registry),
                  A::ComputeEcologySubHash(reopened.GetRegistry()));
    }
    EXPECT_EQ(registry.view<A::ReproductionBorn>().size(), 1u);
    EXPECT_TRUE(registry.get<C::CreatureComponent>(elder).eaten);
    EXPECT_EQ(route.age_cadences, 98u);
    EXPECT_EQ(route.needs.front().pressure_ppm, 1370u);
    const auto hash = A::ComputeEcologySubHash(registry);
    EXPECT_EQ(hash, "69e964d6e2cd41bf");
    ++route.needs.front().pressure_ppm;
    EXPECT_NE(A::ComputeEcologySubHash(registry), hash);
}
INSTANTIATE_TEST_SUITE_P(Workers, CoarseGolden, testing::Values(1u, 2u));

TEST_F(CreatureCoarse, RefusesWholeBirthBatchBeforeSpendingTheLastId) {
    ASSERT_NO_FATAL_FAILURE(Start());
    for (const auto entity :
         {Spawn(10, true), Spawn(11, false), Spawn(40, true), Spawn(41, false)}) {
        auto& coarse = session.GetRegistry().get<C::CreatureCoarseComponent>(entity);
        coarse.tier = C::CreatureTier::Coarse;
        coarse.x_mm = 10000;
        coarse.z_mm = 12000;
    }
    auto ledger = session.GetActiveRegionLedger();
    ledger.schedule(world::WorldClock(1));
    const auto last = world::ActiveRegionLedger::kPersistentIdLimit - 1;
    ASSERT_TRUE(ledger.reserve_persistent_ids(last));
    const auto before = A::ComputeEcologySubHash(session.GetRegistry());
    EXPECT_THROW(Step(ledger), std::length_error);
    EXPECT_EQ(ledger.next_persistent_id(), last);
    EXPECT_EQ(A::ComputeEcologySubHash(session.GetRegistry()), before);
}

TEST_F(CreatureCoarse, FrozenBorderRetriesOnceOnThawAndChargesOnlyTheSource) {
    ASSERT_NO_FATAL_FAILURE(Start({8, 8, 8}, 1));
    const auto actor = Spawn(511.75f, false);
    auto& state = session.GetRegistry().get<C::CreatureCoarseComponent>(actor);
    state.tier = C::CreatureTier::Coarse;
    state.x_mm = 511750;
    state.z_mm = 12000;
    state.travel_pending = true;
    state.destination_x = 1;
    const RegionKey source{0, 0}, target{1, 0};
    world::ActiveRegionLedger ledger({0, 1, 1});
    ASSERT_TRUE(ledger.reserve_persistent_ids(2));
    ledger.mark_edited(target, world::WorldClock{});
    ledger.schedule(world::WorldClock(1));
    const std::array pressure{world::RegionWork{target, 1}};
    const auto advance = [&](std::uint64_t tick) {
        ledger.schedule(world::WorldClock(tick), {}, pressure, [](RegionKey) { return 1ull; });
    };
    advance(2);
    advance(3);
    ledger.activate_owned(source, world::WorldClock(3));
    advance(4);
    ASSERT_EQ(ledger.records().at(target).state, world::RegionState::Frozen);
    auto work = Step(ledger);
    ASSERT_EQ(work.size(), 1u);
    EXPECT_EQ(work[0].key, source);
    EXPECT_EQ(work[0].entity_updates, 1u);
    EXPECT_EQ(state.x_mm, 511999);
    EXPECT_TRUE(state.travel_pending);
    EXPECT_TRUE(Step(ledger).empty());
    ledger.wake_frozen(target);
    ledger.activate_owned(source, world::WorldClock(4));
    advance(100);
    work = Step(ledger);
    ASSERT_EQ(work.size(), 1u);
    EXPECT_EQ(work[0].key, source);
    EXPECT_EQ(work[0].entity_updates, 1u);
    EXPECT_EQ(state.x_mm, 512999);
    EXPECT_FALSE(state.travel_pending);
    EXPECT_EQ(state.age_cadences, 92u);
    const auto& owner = session.GetRegistry().get<C::CreatureRegionComponent>(actor);
    EXPECT_EQ(owner.owner_x, 1);
    EXPECT_EQ(owner.region_stamp, 100u);
}

TEST_F(CreatureCoarse, FullOrMissingNeighborsParkOnSourceSideAndRetryWithoutCatchup) {
    ASSERT_NO_FATAL_FAILURE(Start({8, 8, 1}, 1));
    const auto traveler = Spawn(-0.25f, false);
    const auto occupant = Spawn(40, false);
    const auto blocked = Spawn(1535.75f, false);
    auto& reg = session.GetRegistry();
    auto& first = reg.get<C::CreatureCoarseComponent>(traveler);
    auto& second = reg.get<C::CreatureCoarseComponent>(blocked);
    first.travel_pending = second.travel_pending = true;
    first.destination_x = 0;
    second.destination_x = 3;
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(first.x_mm, -1);
    EXPECT_EQ(second.x_mm, 1535999);
    EXPECT_TRUE(first.travel_pending && second.travel_pending);
    EXPECT_EQ(reg.get<C::CreatureRegionComponent>(traveler).owner_x, -1);
    reg.destroy(occupant);
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(first.x_mm, 999);
    EXPECT_FALSE(first.travel_pending);
    EXPECT_EQ(second.x_mm, 1535999);
    EXPECT_TRUE(second.travel_pending);
    EXPECT_TRUE(session.SaveWorldState());
}

TEST_F(CreatureCoarse, FullMatingCannotSpendSlotsAlreadyHeldByCoarseResidents) {
    ASSERT_NO_FATAL_FAILURE(Start({3, 3, 3}));
    const auto mother = Spawn(10, true);
    const auto father = Spawn(11, false);
    const auto far = Spawn(5120, false);
    auto& registry = session.GetRegistry();
    for (const auto entity : {mother, father})
        registry.get<C::CreatureGenomeComponent>(entity).age_ticks = 100;
    auto& genome = registry.get<C::CreatureGenomeComponent>(mother);
    genome.courting_ticks = A::kCourtshipTicks - 1;
    session.SetReplicatedSimulationAnchors({Vec3{10, 0, 12}});
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(far).age_cadences, 91u);
    EXPECT_EQ(genome.age_ticks, 101u);
    EXPECT_EQ(genome.reproduce_cooldown, 0u);
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
    EXPECT_TRUE(registry.view<A::ReproductionBorn>().empty());
}

TEST_F(CreatureCoarse, AuthoredZeroTravelLeavesRequestPending) {
    ASSERT_NO_FATAL_FAILURE(Start());
    const auto actor = Spawn(511.99f, false);
    auto& registry = session.GetRegistry();
    auto& state = registry.get<C::CreatureCoarseComponent>(actor);
    state.travel_pending = true;
    state.destination_x = 1;
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(state.travel_pending);
    EXPECT_EQ(registry.get<C::CreatureRegionComponent>(actor).owner_x, 0);
    EXPECT_EQ(registry.get<C::TransformComponent>(actor).position.x, 511.99f);
}

TEST_F(CreatureCoarse, AFullSquareHoldsBackADistantBirth) {
    square = 4;
    ASSERT_NO_FATAL_FAILURE(Start());
    for (const float x : {10.f, 40.f}) {
        Spawn(x, true);
        Spawn(x + 1, false);
    }
    auto& registry = session.GetRegistry();
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(registry.view<A::ReproductionBorn>().empty());
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
}

TEST_F(CreatureCoarse, OneFreePlaceInASquareTakesOneOfTwoDistantBirths) {
    square = 5;
    ASSERT_NO_FATAL_FAILURE(Start());
    for (const float x : {10.f, 40.f}) {
        Spawn(x, true);
        Spawn(x + 1, false);
    }
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(session.GetRegistry().view<A::ReproductionBorn>().size(), 1u);
}

TEST_F(CreatureCoarse, AFullSquareHoldsBackABirthNearAPlayer) {
    square = 2;
    ASSERT_NO_FATAL_FAILURE(Start());
    const auto mother = Spawn(10, true);
    const auto father = Spawn(11, false);
    auto& registry = session.GetRegistry();
    for (const auto entity : {mother, father})
        registry.get<C::CreatureGenomeComponent>(entity).age_ticks = 100;
    registry.get<C::CreatureGenomeComponent>(mother).courting_ticks = A::kCourtshipTicks - 1;
    session.SetReplicatedSimulationAnchors({Vec3{10, 0, 12}});
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(registry.view<A::ReproductionBorn>().empty());
}

TEST_F(CreatureCoarse, ADistantAnimalDoesNotTravelIntoAFullSquare) {
    square = 1;
    ASSERT_NO_FATAL_FAILURE(Start({8, 8, 8}, 64));
    const auto traveller = Spawn(10, true);
    Spawn(70, true);
    auto& state = session.GetRegistry().get<C::CreatureCoarseComponent>(traveller);
    state.travel_pending = true;
    state.destination_x = 1;
    state.destination_z = 0;
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_EQ(state.x_mm, 10000);
    EXPECT_FALSE(state.travel_pending);
}
} // namespace
