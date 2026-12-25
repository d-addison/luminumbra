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
