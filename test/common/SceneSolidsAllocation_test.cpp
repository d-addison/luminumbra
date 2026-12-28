#include "../support/GameSessionTestWorld.h"
#include "../support/ScopedAllocationObserver.h"

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/GrownTrunks.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace {
namespace C = Luminumbra::Components;
using Luminumbra::Test::ScopedAllocationObserver;
using Luminumbra::World::GrownTrunk;
using Luminumbra::World::GrownTrunkTracker;
using Luminumbra::World::SceneSolids;

// An unannounced write through the exposed session registry: the plant trunk publication must
// still see it, which is what these tests pin.
entt::registry& Raw(Luminumbra::world::SessionRegistry& registry) {
    return registry;
}

std::vector<luminumbra::body::RockPose> Bare(int, int) {
    return {};
}

entt::entity AddPlant(entt::registry& registry) {
    const auto plant = registry.create();
    registry.emplace<C::PlantTag>(plant);
    registry.emplace<C::TransformComponent>(plant).position = {4, 8, 4};
    registry.emplace<C::PlantGenomeComponent>(plant).genes.fill(1);
    auto& growth = registry.emplace<C::PlantGrowthComponent>(plant);
    growth.species_id = 77;
    growth.stage = static_cast<std::uint8_t>(C::PlantStage::Fruiting);
    return plant;
}

TEST(SceneSolidsAllocationTest, UnchangedPlantsDoNotAddAllocations) {
    entt::registry registry;
    SceneSolids solids({}, Bare);
    GrownTrunkTracker tracker;
    const auto add = [&](std::uint64_t id) {
        const auto plant = AddPlant(registry);
        registry.emplace<C::SimulationIdentityComponent>(plant).id = id;
        return plant;
    };
    const auto allocations = [&] {
        tracker.Refresh(registry, solids);
        std::size_t calls = 0;
        const ScopedAllocationObserver observer(
            [](void* context) { ++*static_cast<std::size_t*>(context); }, &calls);
        tracker.Refresh(registry, solids);
        return calls;
    };
    add(1);
    EXPECT_EQ(allocations(), 0u);
    for (std::uint64_t id = 2; id <= 1024; ++id)
        add(id);
    EXPECT_EQ(allocations(), 0u);
    EXPECT_EQ(tracker.work().trunks, 1024u);
    for (std::uint64_t id = 1025; id <= 4096; id += 3) {
        registry.get<C::PlantGrowthComponent>(add(id)).stage =
            static_cast<std::uint8_t>(C::PlantStage::Juvenile);
        registry.emplace<C::GrazeableComponent>(add(id + 1)).biomass = 0.5f;
        registry.get<C::PlantGrowthComponent>(add(id + 2)).species_id =
            luminumbra::foliage::WildTreeSpecies();
    }
    EXPECT_EQ(allocations(), 0u);
    EXPECT_EQ(tracker.work().trunks, 1024u);
    EXPECT_EQ(tracker.work().full, 1u);
}

void FailAfter(void* context) {
    auto& remaining = *static_cast<std::size_t*>(context);
    if (remaining == 0)
        throw std::bad_alloc();
    --remaining;
}

TEST(SceneSolidsAllocationTest, InterruptedChangesKeepEveryColumnAndItsRevision) {
    const GrownTrunk moved{1, {4, 8, 4}, 0.2f, 3};
    const GrownTrunk resized{2, {36, 8, 4}, 0.2f, 3};
    const GrownTrunk kept{3, {40, 8, 4}, 0.2f, 3};
    const GrownTrunk other{4, {52, 8, 4}, 0.2f, 3};
    const std::array gone{moved, resized};
    const std::array come{GrownTrunk{1, {20, 8, 4}, 0.2f, 3}, GrownTrunk{2, {36, 8, 4}, 0.2f, 4}};
    const std::vector before{moved, resized, kept, other};
    const std::vector after{come.front(), come.back(), kept, other};
    bool completed = false;
    // Fail each allocation in turn, including staging the second removal and the new column.
    for (std::size_t failure = 0; failure < 64; ++failure) {
        SCOPED_TRACE(failure);
        SceneSolids solids({}, Bare);
        solids.SetGrown(before);
        const auto revision = solids.grown_revision();
        const auto old = solids.column(0, 0, nullptr);
        const auto pair = solids.column(2, 0, nullptr);
        const auto untouched = solids.column(3, 0, nullptr);
        ASSERT_TRUE(old && pair && untouched);
        ASSERT_FALSE(solids.column(1, 0, nullptr));
        auto remaining = failure;
        try {
            const ScopedAllocationObserver observer(FailAfter, &remaining);
            solids.ChangeGrown(gone, come);
            completed = true;
        } catch (const std::bad_alloc&) {
            EXPECT_EQ(solids.grown_revision(), revision);
            EXPECT_EQ(solids.column(0, 0, nullptr), old);
            EXPECT_FALSE(solids.column(1, 0, nullptr));
            EXPECT_EQ(solids.column(2, 0, nullptr), pair);
            // Equality checks the underlying map too, including any leaked empty entry.
            solids.SetGrown(before);
            EXPECT_EQ(solids.grown_revision(), revision);
            EXPECT_EQ(solids.ChangeGrown(gone, come), 3u);
        }
        EXPECT_NE(solids.grown_revision(), revision);
        EXPECT_FALSE(solids.column(0, 0, nullptr));
        EXPECT_TRUE(solids.column(1, 0, nullptr));
        EXPECT_NE(solids.column(2, 0, nullptr), pair);
        EXPECT_EQ(solids.column(3, 0, nullptr), untouched);
        const auto changed = solids.grown_revision();
        solids.SetGrown(after);
        EXPECT_EQ(solids.grown_revision(), changed);
        if (completed) {
            EXPECT_GT(failure, 1u);
            break;
        }
    }
    EXPECT_TRUE(completed);
}

TEST(SceneSolidsAllocationTest, FailedTrackerMoveRebuildsOnRetry) {
    for (std::size_t failure = 0; failure < 64; ++failure) {
        SCOPED_TRACE(failure);
        entt::registry registry;
        SceneSolids solids({}, Bare);
        GrownTrunkTracker tracker;
        const auto plant = AddPlant(registry);
        tracker.Refresh(registry, solids);
        const auto old = solids.column(0, 0, nullptr);
        ASSERT_TRUE(old);
        const auto revision = solids.grown_revision();
        registry.get<C::TransformComponent>(plant).position.x = 20;
        auto remaining = failure;
        try {
            const ScopedAllocationObserver observer(FailAfter, &remaining);
            tracker.Refresh(registry, solids);
        } catch (const std::bad_alloc&) {
            EXPECT_EQ(solids.grown_revision(), revision);
            EXPECT_EQ(solids.column(0, 0, nullptr), old);
            EXPECT_FALSE(solids.column(1, 0, nullptr));
            tracker.Flush(registry, solids);
            EXPECT_EQ(tracker.work().full, 2u);
            EXPECT_FALSE(solids.column(0, 0, nullptr));
            EXPECT_TRUE(solids.column(1, 0, nullptr));
            continue;
        }
        EXPECT_GT(failure, 1u);
        EXPECT_FALSE(solids.column(0, 0, nullptr));
        EXPECT_TRUE(solids.column(1, 0, nullptr));
        return;
    }
    FAIL() << "The tracker move never completed";
}

TEST(SceneSolidsAllocationTest, AFailedCellReadCannotDuplicateSceneryOnRetry) {
    const auto sites = [](int, int) {
        return std::vector<luminumbra::body::RockPose>{{1, 0, {4, 8, 4}, 0, 1},
                                                       {2, 0, {6, 8, 4}, 0, 1}};
    };
    const auto expected = SceneSolids({}, sites).column(0, 0, nullptr);
    ASSERT_TRUE(expected);
    for (std::size_t failure = 0; failure < 64; ++failure) {
        SceneSolids solids({}, sites);
        auto remaining = failure;
        try {
            const ScopedAllocationObserver observer(FailAfter, &remaining);
            (void)solids.column(0, 0, nullptr);
        } catch (const std::bad_alloc&) {
            const auto retried = solids.column(0, 0, nullptr);
            ASSERT_TRUE(retried);
            EXPECT_EQ(retried->poses, expected->poses);
            EXPECT_EQ(retried->digest, expected->digest);
            continue;
        }
        EXPECT_GT(failure, 1u);
        return;
    }
    FAIL() << "The cell read never completed";
}

TEST(SceneSolidsAllocationTest, AnUnrecordedEditFallsBackToScanningAtTheBarrier) {
    GrownTrunkTracker tracker;
    entt::registry registry;
    tracker.Observe(registry);
    SceneSolids solids({}, Bare);
    const auto plant = AddPlant(registry);
    tracker.Flush(registry, solids);
    ASSERT_TRUE(solids.column(0, 0, nullptr));
    const auto before = tracker.work();
    std::size_t remaining = 0;
    {
        const ScopedAllocationObserver observer(FailAfter, &remaining);
        registry.patch<C::TransformComponent>(plant,
                                              [](auto& transform) { transform.position.x = 20; });
    }
    tracker.Flush(registry, solids);
    EXPECT_EQ(tracker.work().scans, before.scans + 1);
    EXPECT_FALSE(solids.column(0, 0, nullptr));
    EXPECT_TRUE(solids.column(1, 0, nullptr));
}

void CheckPublicationFailures(unsigned failures) {
    namespace W = Luminumbra::world;
    struct Consumer {
        bool called = false;
        bool saw_move = false;
    } consumer;
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetSceneSolidSource([](const auto&) {
        return std::make_shared<SceneSolids>(Luminumbra::World::SolidShapes{}, Bare);
    });
    W::SessionModule module;
    module.tasks.push_back({.id = "probe.collision",
                            .phase = "Completion",
                            .state = &consumer,
                            .run = [](void* state, const W::SessionTaskContext& context) {
                                auto& probe = *static_cast<Consumer*>(state);
                                probe.called = true;
                                const auto& world = *context.session.GetWorldSystem();
                                probe.saw_move =
                                    !world.collision_rocks(0, 0) && world.collision_rocks(1, 0);
                            }});
    ASSERT_EQ(session.RegisterModule("probe", std::move(module)), W::SessionModuleResult::Ok);
    ASSERT_TRUE(session.CreateWorld("Plants", "1337", "default"));
    ASSERT_TRUE(session.SaveWorldState());
    ASSERT_TRUE(session.CaptureAuthorityHashes().capture);
    auto& registry = session.GetRegistry();
    const auto plant = AddPlant(registry);
    bool admitted = true;
    std::size_t remaining = 0;
    {
        const ScopedAllocationObserver observer(FailAfter, &remaining);
        admitted = session.PrepareSimulationCollisions(1);
    }
    EXPECT_FALSE(admitted);
    EXPECT_FALSE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.GetSimulationTickCount(), 0u);
    EXPECT_FALSE(session.GetWorldSystem()->collision_rocks(0, 0));
    ASSERT_TRUE(session.PrepareSimulationCollisions(1));
    ASSERT_TRUE(session.GetWorldSystem()->collision_rocks(0, 0));
    const auto before = session.grown_trunk_work();
    struct Failure {
        const GrownTrunkTracker::Work& work;
        std::uint64_t scans;
        bool armed = false;
        unsigned remaining;
        bool persistent;
        unsigned further_refusals = 0;
    } failure{session.grown_trunk_work(), before.scans, false, failures, failures == 2};
    session.GetSimulationEventBus().subscribe([&](const auto& event) {
        if (event.topic == "move") {
            Raw(registry).get<C::TransformComponent>(plant).position.x = 20;
            failure.scans = failure.work.scans;
            failure.armed = true;
        }
    });
    session.GetSimulationEventBus().publish(1, "move", "");
    std::uint32_t advanced = 0;
    std::uint32_t subsequent = 1;
    {
        const ScopedAllocationObserver observer(
            [](void* context) {
                auto& trigger = *static_cast<Failure*>(context);
                if (trigger.persistent && trigger.remaining == 0) {
                    ++trigger.further_refusals;
                    throw std::bad_alloc();
                }
                if (trigger.armed && trigger.remaining && trigger.work.scans > trigger.scans) {
                    // The callback itself completes before any refusal.
                    trigger.scans = trigger.work.scans;
                    --trigger.remaining;
                    throw std::bad_alloc();
                }
            },
            &failure);
        advanced = session.TickSimulation(session.GetSimulationClock().fixed_dt());
        if (failure.persistent)
            subsequent = session.TickSimulation(session.GetSimulationClock().fixed_dt());
    }
    EXPECT_EQ(advanced, 1u);
    ASSERT_EQ(failure.remaining, 0u);
    if (failures == 2) {
        EXPECT_GT(failure.further_refusals, 0u);
        EXPECT_EQ(subsequent, 0u);
        EXPECT_FALSE(consumer.called);
        ASSERT_TRUE(session.GetRegionSchedulerFault());
        EXPECT_EQ(session.GetRegionSchedulerFault()->tick, 1u);
        EXPECT_FALSE(session.PrepareSimulationCollisions(2));
        EXPECT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 0u);
        EXPECT_FALSE(session.SaveWorldState());
        EXPECT_FALSE(session.StartAutosave());
        EXPECT_FALSE(session.CaptureAuthorityHashes().capture);
        return;
    }
    EXPECT_TRUE(consumer.called);
    EXPECT_TRUE(consumer.saw_move);
    EXPECT_FALSE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.grown_trunk_work().full, before.full + 1);
    EXPECT_FALSE(session.GetWorldSystem()->collision_rocks(0, 0));
    EXPECT_TRUE(session.GetWorldSystem()->collision_rocks(1, 0));
    EXPECT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
}

TEST(SceneSolidsAllocationTest, ARefusedPublicationRefreshRetriesWithoutFaultingTheRegion) {
    CheckPublicationFailures(1);
}

TEST(SceneSolidsAllocationTest, RepeatedFailureStopsBeforeCompletionAndRefusesCapture) {
    CheckPublicationFailures(2);
}

enum class Preflight {
    Regional,
    Legacy,
    LegacyBatch
};

void RefuseSecondShape(Preflight mode) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    const bool regional = mode == Preflight::Regional;
    session.SetActiveRegionsEnabled(regional);
    session.SetSceneSolidSource([](const auto&) {
        return std::make_shared<SceneSolids>(Luminumbra::World::SolidShapes{}, Bare);
    });
    ASSERT_TRUE(session.CreateWorld("Plants", "1337", "default"));
    auto& physics = *session.GetPhysicsSystem();
    const auto dt = session.GetSimulationClock().fixed_dt();
    if (regional) {
        ASSERT_TRUE(session.SetHostSimulationAnchors(std::array{Luminumbra::Vec3(4, 8, 4)}));
    } else {
        ASSERT_EQ(session.TickSimulation(dt * 2), 2u);
        ASSERT_EQ(session.GetSimulationTickCount(), 2u);
        for (const int x : {0, 1}) {
            Luminumbra::Chunk chunk(Luminumbra::IVec3(x, 0, 0));
            chunk.heightmap_data.assign(luminumbra::body::kColumnSamples, 8.0f);
            ASSERT_TRUE(physics.add_chunk_collision(chunk));
        }
    }
    const auto completed = session.GetSimulationTickCount();
    auto& registry = session.GetRegistry();
    const auto plant = AddPlant(registry);
    auto& position = Raw(registry).get<C::TransformComponent>(plant).position;
    position.y = 1000;
    ASSERT_TRUE(session.PrepareSimulationCollisions(completed + 1));
    const auto hit = [&](float x) {
        return physics.audio_raycast({x - 1, 1001, 4}, {x + 1, 1001, 4}).hit;
    };
    ASSERT_TRUE(hit(4));
    ASSERT_FALSE(hit(20));
    const auto published = physics.simulation_collision_hash();
    position.x = 20;
    struct Failure {
        const Luminumbra::Systems::PhysicsSystem& physics;
        std::uint64_t next;
        unsigned remaining = 2;
        unsigned further_refusals = 0;
    } failure{physics, physics.grown_collision_visits() + 2};
    bool admitted = true;
    {
        const ScopedAllocationObserver observer(
            [](void* context) {
                auto& fail = *static_cast<Failure*>(context);
                if (fail.remaining == 0) {
                    ++fail.further_refusals;
                    throw std::bad_alloc();
                }
                // Let the removal stage, then fail preparing the destination column.
                if (fail.physics.grown_collision_visits() == fail.next) {
                    fail.next += 2;
                    --fail.remaining;
                    throw std::bad_alloc();
                }
            },
            &failure);
        admitted = mode == Preflight::LegacyBatch
                       ? session.TickSimulation(dt * 3) != 0
                       : session.PrepareSimulationCollisions(completed + 1);
    }
    ASSERT_EQ(failure.remaining, 0u);
    EXPECT_GT(failure.further_refusals, 0u);
    EXPECT_FALSE(admitted);
    EXPECT_TRUE(hit(4));
    EXPECT_FALSE(hit(20));
    EXPECT_EQ(physics.simulation_collision_hash(), published);
    EXPECT_FALSE(physics.simulation_collisions_ready());
    ASSERT_TRUE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.GetRegionSchedulerFault()->tick, completed);
    EXPECT_EQ(session.GetSimulationClock().tick_count(), completed);
    EXPECT_EQ(session.TickSimulation(dt), 0u);
    EXPECT_EQ(session.GetSimulationTickCount(), completed);
    EXPECT_FALSE(session.SaveWorldState());
    EXPECT_FALSE(session.CaptureAuthorityHashes().capture);
}

TEST(SceneSolidsAllocationTest, ARefusedSecondShapeLeavesBothBodiesIntactAndStopsTheWorld) {
    RefuseSecondShape(Preflight::Regional);
}

TEST(SceneSolidsAllocationTest, LegacyRefitFailureKeepsTheLastCompletedTick) {
    ASSERT_NO_FATAL_FAILURE(RefuseSecondShape(Preflight::Legacy));
    ASSERT_NO_FATAL_FAILURE(RefuseSecondShape(Preflight::LegacyBatch));
}
} // namespace
