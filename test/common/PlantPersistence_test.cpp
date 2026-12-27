#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/ai/WildlifeFoliageSystem.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/CropLifecycleSystem.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PollinationSystem.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace {
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
namespace T = Luminumbra::TestSupport;
using Luminumbra::world::ActiveRegionLedger;
using Luminumbra::world::GameSession;
using Luminumbra::world::RegionConsumerGate;

TEST(PlantPersistence, LiveNonPlantOwnersStayOutOfTheSavedRosterInBothRegionModes) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        GameSession session;
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(regional);
        session.SetAetherStateEnabled(false);
        ASSERT_TRUE(session.CreateWorld(regional ? "Regional crops" : "Crops", "1337", "default"));
        auto& registry = session.GetRegistry();
        auto& ledger = *registry.ctx().get<F::PlantIdentitySource>().ledger;
        const auto transient = registry.create();
        const auto identity = Luminumbra::simulation::AllocateSimulationIdentity(ledger);
        if (!identity)
            FAIL() << "no identity left to allocate";
        registry.emplace<C::SimulationIdentityComponent>(transient, *identity);
        registry.destroy(T::ClockTestPlant(registry, {1, 0, 1}));
        const auto edible = T::ClockTestPlant(registry, {2, 0, 2});
        registry.emplace<C::GrazeableComponent>(edible, 0.375f, UINT32_MAX);
        T::ClockTestPlant(registry, {3, 0, 3});
        // The next ID cannot be inferred from the largest surviving plant ID.
        registry.destroy(T::ClockTestPlant(registry, {4, 0, 4}));
        const auto hash = session.ComputePlantSubHash();
        const auto save = session.GetWorldSaveDir();
        const auto world = session.GetMetadata().worldId;
        ASSERT_TRUE(session.SaveWorldStateTo(save));
        const auto bytes = T::ReadClockTestFile(
            Luminumbra::Persistence::WorldSaveService::plant_entities_path(save));
        ASSERT_FALSE(bytes.empty());
        ASSERT_TRUE(registry.valid(transient));

        T::ClockTestPlant(registry, {5, 0, 5});
        ASSERT_TRUE(session.LoadWorld(world)) << session.GetWorldOpenError();
        ASSERT_EQ(registry.view<C::SimulationIdentityComponent>().size(), 2u);
        const auto resident = registry.create();
        registry.emplace<C::TransformComponent>(resident).position.x = 42.0f;
        for (int reload = 0; reload < 3; ++reload) {
            SCOPED_TRACE(reload);
            if (reload != 0) {
                ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
            }
            ASSERT_TRUE(registry.valid(resident));
            ASSERT_TRUE(registry.all_of<C::TransformComponent>(resident));
            EXPECT_EQ(registry.get<C::TransformComponent>(resident).position.x, 42.0f);
            ASSERT_EQ(registry.view<C::PlantTag>().size(), 2u);
            EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 6u);
            EXPECT_EQ(session.ComputePlantSubHash(), hash);
            std::string encoded, error;
            ASSERT_TRUE(
                F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(registry), encoded, error))
                << error;
            EXPECT_EQ(encoded, bytes);
            const auto grass = registry.view<C::GrazeableComponent>();
            ASSERT_EQ(grass.size(), 1u);
            const auto plant = *grass.begin();
            EXPECT_EQ(F::RequirePlantSimulationId(registry, plant), 3u);
            auto& grazing = registry.get<C::GrazeableComponent>(plant);
            EXPECT_EQ(grazing.last_grazed_tick, UINT32_MAX);
            EXPECT_EQ(grazing.biomass, 0.375f);
            if (reload < 2)
                grazing.biomass = 0.0f;
        }
    }
    jobs.shutdown();
}

TEST(PlantPersistence, ReplacedCropsKeepFarmingGrazingAndReproductionDeterministic) {
    ActiveRegionLedger original_ids, restored_ids;
    entt::registry live, restored;
    live.ctx().emplace<F::PlantIdentitySource>(&original_ids);
    restored.ctx().emplace<F::PlantIdentitySource>(&restored_ids);
    live.destroy(F::PlantSeed(live, {}, {}, 1, 0));
    const auto first = F::PlantSeed(live, {-1, 0, 0}, {}, 1, 0);
    const auto second = F::PlantSeed(live, {1, 0, 0}, {}, 1, 0);
    ASSERT_GT(entt::to_integral(first), entt::to_integral(second));
    for (const auto plant : {first, second}) {
        live.get<C::PlantGenomeComponent>(plant).genes.fill(plant == first ? 0.2f : 0.8f);
        live.get<C::PlantGrowthComponent>(plant).stage =
            static_cast<std::uint8_t>(C::PlantStage::Fruiting);
        live.emplace<C::PollinationTag>(plant);
        live.emplace<C::PollinationComponent>(plant);
        live.emplace<C::CropLifecycleComponent>(plant).lifespan_ticks = 1;
    }
    live.emplace<C::GrazeableComponent>(first, 0.375f, 7u);
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(live), bytes, error)) << error;
    Luminumbra::Ecs::EntityRegistrySnapshot saved;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, saved, error)) << error;
    const auto resident = restored.create();
    const auto stale = F::PlantSeed(restored, {}, {}, 1, 0);
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, saved));
    EXPECT_FALSE(restored.valid(stale));
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, saved));
    EXPECT_TRUE(restored.valid(resident));

    const RegionConsumerGate gate(RegionConsumerGate::PlantIdentity::Simulation);
    for (auto* registry : {&live, &restored}) {
        ASSERT_EQ(registry->view<C::PlantTag>().size(), 2u);
        const auto target = F::FarmingController::NearestPlant(*registry, {0, 0, 0}, 2);
        ASSERT_TRUE(registry->valid(target));
        ASSERT_EQ(F::RequirePlantSimulationId(*registry, target), 2u);
        ASSERT_TRUE(registry->all_of<C::GrazeableComponent>(target));
        const auto& grass = registry->get<C::GrazeableComponent>(target);
        const auto grazer = registry->create();
        registry->emplace<C::CreatureComponent>(grazer);
        registry->emplace<C::TransformComponent>(grazer).position = {0, 0, 0};
        EXPECT_EQ(luminumbra::ai::RunWildlifeFoliageOnTick(*registry, 8).grazed_plants, 1);
        EXPECT_EQ(grass.biomass, 0.375f - luminumbra::ai::kGrazePerCreature);
        registry->destroy(grazer);
        const float grazed = grass.biomass;
        luminumbra::ai::RunWildlifeFoliageOnTick(*registry, 9);
        EXPECT_EQ(grass.biomass, grazed + luminumbra::ai::kRegrowPerTick);
        EXPECT_EQ(grass.last_grazed_tick, 8u);

        ASSERT_EQ(F::RunPollinationOnTick(*registry, 10, {0, 0}, 99, 0.05f, gate).crossed, 2);
        auto& ledger = *registry->ctx().get<F::PlantIdentitySource>().ledger;
        ASSERT_EQ(F::RunCropLifecycleOnTick(*registry, 10, 99, gate, ledger).died, 2);
        EXPECT_EQ(ledger.next_persistent_id(), 6u);
        EXPECT_EQ(registry->view<C::GrazeableComponent>().size(), 1u);
    }
    std::string resumed;
    ASSERT_TRUE(F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(live), bytes, error)) << error;
    ASSERT_TRUE(F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(restored), resumed, error))
        << error;
    EXPECT_EQ(resumed, bytes);
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, {}));
    EXPECT_TRUE(restored.view<C::PlantTag>().empty());
    EXPECT_TRUE(restored.valid(resident));
    EXPECT_EQ(restored_ids.next_persistent_id(), 6u);
}

void CheckOffspringReload(GameSession& session, bool perennial) {
    namespace ai = luminumbra::ai;
    auto& registry = session.GetRegistry();
    const auto parent = T::ClockTestPlant(registry, {8, 0, 8});
    registry.patch<C::PlantGrowthComponent>(parent, [](auto& growth) {
        growth.stage = static_cast<std::uint8_t>(C::PlantStage::Fruiting);
    });
    auto& crop = registry.emplace<C::CropLifecycleComponent>(parent);
    crop.perennial = perennial;
    crop.lifespan_ticks = 1;
    registry.emplace<C::GrazeableComponent>(parent, 0.375f, 1u);

    auto& ledger = *registry.ctx().get<F::PlantIdentitySource>().ledger;
    const auto child_id = ledger.next_persistent_id();
    const RegionConsumerGate gate(RegionConsumerGate::PlantIdentity::Simulation);
    const auto birth = F::RunCropLifecycleOnTick(registry, 2, 1337, gate, ledger);
    ASSERT_EQ(birth.reseeded, 1);
    ASSERT_EQ(birth.died, perennial ? 0 : 1);
    ASSERT_EQ(birth.reset, perennial ? 1 : 0);
    ASSERT_EQ(registry.valid(parent), perennial);
    const auto find_child = [&]() -> entt::entity {
        for (const auto plant : registry.view<C::PlantTag>()) {
            if (F::RequirePlantSimulationId(registry, plant) == child_id)
                return plant;
        }
        return entt::null;
    };
    const auto child = find_child();
    ASSERT_TRUE(registry.valid(child));
    ASSERT_TRUE(registry.all_of<C::GrazeableComponent>(child));
    EXPECT_EQ(registry.get<C::GrazeableComponent>(child).biomass, 1.0f);
    EXPECT_EQ(registry.get<C::GrazeableComponent>(child).last_grazed_tick, 0u);

    // Dispersal puts the seed at least a metre away. Graze only the child, even
    // when its perennial parent survives nearby.
    const auto graze = [&](entt::entity plant, std::uint64_t tick) {
        const auto position = registry.get<C::TransformComponent>(plant).position;
        const auto grazer = registry.create();
        registry.emplace<C::CreatureComponent>(grazer);
        registry.emplace<C::TransformComponent>(grazer).position = position;
        const auto stats = ai::RunWildlifeFoliageOnTick(registry, tick, {.graze_radius = 0.5f});
        registry.destroy(grazer);
        EXPECT_EQ(stats.grazed_plants, 1);
    };
    // Save a real bite so restoring default grazing fields cannot pass.
    graze(child, 3);
    const auto saved = session.ComputePlantSubHash();
    ASSERT_TRUE(session.SaveWorldState());
    const auto continue_growth = [&](entt::entity plant) {
        ASSERT_EQ(registry.view<C::PlantTag>().size(), perennial ? 2u : 1u);
        ASSERT_TRUE(registry.valid(plant));
        const auto& growth = registry.get<C::PlantGrowthComponent>(plant);
        EXPECT_EQ(growth.stage, static_cast<std::uint8_t>(C::PlantStage::Seed));
        EXPECT_EQ(growth.planted_tick, 2u);
        ASSERT_TRUE(registry.all_of<C::CropLifecycleComponent>(plant));
        ASSERT_EQ(registry.get<C::CropLifecycleComponent>(plant).perennial, perennial);
        ASSERT_TRUE(registry.all_of<C::GrazeableComponent>(plant));
        const auto& grass = registry.get<C::GrazeableComponent>(plant);
        constexpr float first_bite = 1.0f - ai::kGrazePerCreature;
        constexpr float second_bite = first_bite - ai::kGrazePerCreature;
        ASSERT_EQ(grass.biomass, first_bite);
        ASSERT_EQ(grass.last_grazed_tick, 3u);
        graze(plant, 4);
        EXPECT_LT(grass.biomass, first_bite);
        ASSERT_EQ(grass.biomass, second_bite);
        ASSERT_EQ(grass.last_grazed_tick, 4u);
        EXPECT_EQ(ai::RunWildlifeFoliageOnTick(registry, 5).grazed_plants, 0);
        EXPECT_GT(grass.biomass, second_bite);
        EXPECT_EQ(grass.biomass, second_bite + ai::kRegrowPerTick);
        EXPECT_EQ(grass.last_grazed_tick, 4u);
    };

    ASSERT_NO_FATAL_FAILURE(continue_growth(child));
    const auto uninterrupted = session.ComputePlantSubHash();
    EXPECT_NE(uninterrupted, saved);
    registry.destroy(child); // A successful no-op load must fail the replay.
    ASSERT_TRUE(session.LoadWorldState()) << session.GetWorldOpenError();
    ASSERT_EQ(session.ComputePlantSubHash(), saved);
    ASSERT_NO_FATAL_FAILURE(continue_growth(find_child()));
    EXPECT_EQ(session.ComputePlantSubHash(), uninterrupted);
}

TEST(PlantPersistence, AnnualAndPerennialOffspringResumeGrazingAndRegrowthAfterWorldReload) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        for (const bool perennial : {false, true}) {
            SCOPED_TRACE(perennial);
            GameSession session;
            session.SetRootPath(root.root_string());
            session.SetJobSystem(&jobs);
            session.SetActiveRegionsEnabled(regional);
            session.SetAetherStateEnabled(false);
            std::string name = regional ? "Regional " : "";
            name += perennial ? "Perennial" : "Annual";
            ASSERT_TRUE(session.CreateWorld(name, "1337", "default"));
            ASSERT_NO_FATAL_FAILURE(CheckOffspringReload(session, perennial));
        }
    }
    jobs.shutdown();
}

TEST(PlantPersistence, TiedTargetsRequireDistinctIdentitiesOncePlantsHaveStableIds) {
    entt::registry registry;
    registry.emplace<C::SimulationIdentityComponent>(registry.create(), 1u);
    const auto first = F::PlantSeed(registry, {-1, 0, 0}, {}, 1, 0);
    const auto second = F::PlantSeed(registry, {1, 0, 0}, {}, 1, 0);
    const auto target = [&registry] {
        return F::FarmingController::NearestPlant(registry, {0, 0, 0}, 2);
    };
    EXPECT_EQ(target(), first);
    registry.emplace<C::SimulationIdentityComponent>(first, 3u);
    EXPECT_THROW((void)target(), std::runtime_error);
    auto& identity = registry.emplace<C::SimulationIdentityComponent>(second, 3u);
    EXPECT_THROW((void)target(), std::runtime_error);
    identity.id = 2;
    EXPECT_EQ(target(), second);
}

TEST(PlantPersistence, ExhaustedRestoredCursorPreservesSeedInventoryAndRandomStream) {
    ActiveRegionLedger ledger;
    entt::registry registry;
    registry.ctx().emplace<F::PlantIdentitySource>(&ledger);
    Luminumbra::Ecs::EntityRegistrySnapshot empty;
    empty.next_id = ActiveRegionLedger::kPersistentIdLimit;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(registry, empty));
    auto rng = luminumbra::core::DeterministicRng::seeded(4);
    auto control = rng;
    F::FarmingController controller;
    const auto seeds = controller.seeds;
    EXPECT_TRUE(controller.Seed(registry, {}, {}, rng, 1) == entt::null);
    EXPECT_EQ(controller.seeds, seeds);
    EXPECT_EQ(rng.next_u64(), control.next_u64());
    EXPECT_TRUE(registry.view<C::PlantTag>().empty());
}
} // namespace
