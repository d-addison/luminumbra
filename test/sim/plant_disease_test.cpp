// sim.disease — the deterministic PLANT PEST/BLIGHT tick.
// Deterministic (id-ordered, two-phase snapshot/expose, fixed-point integer state,
// IEEE-sqrt distance — no RNG, no wall-clock). Gated by PlantTag + PlantHealthComponent:
// a world with none — and the canonical headless roster — does ZERO work (the
// NetworkStateHash baseline stays byte-identical).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include <entt/entt.hpp>

#include "components/CoreComponents.h"
#include "components/DiseaseComponents.h"
#include "components/PlantComponents.h"
#include "systems/PlantDiseaseSystem.h"

namespace {

namespace Comp = ::Luminumbra::Components;
using luminumbra::foliage::RunPlantDiseaseOnTick;
using DState = Comp::PlantDiseaseState;

// Spawn a plant participant (PlantTag + PlantHealthComponent + Transform) at a
// position with a given health state, infection, and resistance (fixed-point).
entt::entity spawnPlant(entt::registry& r,
                        float x,
                        float z,
                        DState state = DState::Healthy,
                        std::uint16_t infection = 0,
                        std::uint16_t resistance = 0) {
    auto e = r.create();
    auto& tf = r.emplace<Comp::TransformComponent>(e);
    tf.position.x = x;
    tf.position.y = 0.0f;
    tf.position.z = z;
    r.emplace<Comp::PlantTag>(e);
    auto& h = r.emplace<Comp::PlantHealthComponent>(e);
    h.state = static_cast<std::uint8_t>(state);
    h.infection = infection;
    h.resistance = resistance;
    return e;
}

bool isState(entt::registry& r, entt::entity e, DState s) {
    return r.get<Comp::PlantHealthComponent>(e).state == static_cast<std::uint8_t>(s);
}

// ---- gating: empty roster / no participants ----

// No plants at all -> the system does nothing and reports zeros.
TEST(PlantDisease, EmptyRosterNoOp) {
    entt::registry r;
    const auto stats = RunPlantDiseaseOnTick(r, /*tick*/ 1);
    EXPECT_EQ(stats.considered, 0);
    EXPECT_EQ(stats.new_infections, 0);
    EXPECT_EQ(stats.infected, 0);
    EXPECT_EQ(stats.recovered, 0);
    EXPECT_EQ(stats.died, 0);
}

// A plant WITHOUT a PlantHealthComponent is never considered (the opt-in is health).
TEST(PlantDisease, NoHealthComponentIsIgnored) {
    entt::registry r;
    auto e = r.create();
    r.emplace<Comp::TransformComponent>(e);
    r.emplace<Comp::PlantTag>(e);
    const auto stats = RunPlantDiseaseOnTick(r, /*tick*/ 1);
    EXPECT_EQ(stats.considered, 0);
}

// ---- proximity spread ----

// An infected plant spreads to a NEARBY low-resistance plant: a single tick raises
// the neighbour's infection, and enough ticks tip it to Infected.
TEST(PlantDisease, SpreadsToNearbyLowResistanceNeighbour) {
    entt::registry r;
    spawnPlant(r, 0.0f, 0.0f, DState::Infected, /*infection*/ 800, /*resistance*/ 0);
    auto victim = spawnPlant(r, 1.0f, 0.0f, DState::Healthy, /*infection*/ 0, /*resistance*/ 0);

    // One tick must raise the victim's infection above zero (transmission happened).
    RunPlantDiseaseOnTick(r, /*tick*/ 1);
    EXPECT_GT(r.get<Comp::PlantHealthComponent>(victim).infection, 0u);

    // Keep ticking; a close, zero-resistance neighbour must eventually tip to Infected.
    bool became_infected = isState(r, victim, DState::Infected);
    for (int t = 2; t <= 20 && !became_infected; ++t) {
        RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
        became_infected = isState(r, victim, DState::Infected);
    }
    EXPECT_TRUE(became_infected) << "a close zero-resistance plant must catch the blight";
}

TEST(PlantDisease, ColocatedDistinctSourceContributesPressure) {
    namespace F = luminumbra::foliage;
    namespace W = Luminumbra::world;
    for (const bool regional : {false, true}) {
        for (const bool stable_identity : {false, true}) {
            SCOPED_TRACE(::testing::Message() << regional << " " << stable_identity);
            entt::registry registry;
            const auto source = spawnPlant(registry, 8, 8, DState::Infected, 800);
            const auto recipient = spawnPlant(registry, 8, 8);
            registry.emplace<Comp::SimulationIdentityComponent>(source, std::uint64_t{1});
            registry.emplace<Comp::SimulationIdentityComponent>(recipient, std::uint64_t{2});
            const std::array due{W::RegionKey{0, 0}};
            const std::map<W::RegionKey, std::uint32_t> windows{{due[0], 3}};
            const W::RegionConsumerGate gate(registry, due, W::RegionElapsedTicks(windows));
            if (regional) {
                if (stable_identity) {
                    F::RunPlantDiseaseRegional<true>(registry, 3, gate);
                } else {
                    F::RunPlantDiseaseRegional(registry, 3, gate);
                }
            } else if (stable_identity) {
                F::RunPlantDiseaseOnTick<true>(registry, 1);
            } else {
                F::RunPlantDiseaseOnTick(registry, 1);
            }
            EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(recipient).infection,
                      F::kDiseaseBasePressure * (regional ? 3u : 1u));
            EXPECT_TRUE(
                isState(registry, recipient, regional ? DState::Infected : DState::Healthy));
        }
    }
}

TEST(PlantDisease, IsolatedInfectedPlantOnlyDecays) {
    namespace F = luminumbra::foliage;
    for (const bool regional : {false, true}) {
        for (const bool stable_identity : {false, true}) {
            SCOPED_TRACE(::testing::Message() << regional << " " << stable_identity);
            entt::registry registry;
            const auto source = spawnPlant(registry, 8, 8, DState::Infected, 800);
            registry.emplace<Comp::SimulationIdentityComponent>(source, std::uint64_t{1});
            if (regional) {
                if (stable_identity) {
                    F::RunPlantDiseaseRegional<true>(registry, 1, {});
                } else {
                    F::RunPlantDiseaseRegional(registry, 1, {});
                }
            } else if (stable_identity) {
                F::RunPlantDiseaseOnTick<true>(registry, 1);
            } else {
                F::RunPlantDiseaseOnTick(registry, 1);
            }
            EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(source).infection,
                      800u - F::kInfectionDecayPerTick);
        }
    }
}

// A HIGH-resistance (tended) neighbour resists: its admitted pressure is near zero,
// so it never crosses the infection threshold.
TEST(PlantDisease, HighResistanceNeighbourResists) {
    entt::registry r;
    spawnPlant(r, 0.0f, 0.0f, DState::Infected, /*infection*/ 1000, /*resistance*/ 0);
    // Fully resistant (1000 == 1.0): admits ZERO infection.
    auto tended = spawnPlant(r, 1.0f, 0.0f, DState::Healthy, /*infection*/ 0, /*resistance*/ 1000);

    for (int t = 1; t <= 60; ++t) {
        RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
    }
    EXPECT_TRUE(isState(r, tended, DState::Healthy))
        << "a fully-resistant tended plant must not be infected";
    EXPECT_EQ(r.get<Comp::PlantHealthComponent>(tended).infection, 0u);
}

// A far-away plant (beyond the radius) is not infected even at zero resistance.
TEST(PlantDisease, OutOfRangePlantIsNotInfected) {
    entt::registry r;
    spawnPlant(r, 0.0f, 0.0f, DState::Infected, /*infection*/ 1000, /*resistance*/ 0);
    // Well beyond kDiseaseRadius (4.0).
    auto far = spawnPlant(r, 50.0f, 0.0f, DState::Healthy, /*infection*/ 0, /*resistance*/ 0);

    for (int t = 1; t <= 30; ++t) {
        RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
    }
    EXPECT_TRUE(isState(r, far, DState::Healthy));
    EXPECT_EQ(r.get<Comp::PlantHealthComponent>(far).infection, 0u);
}

// ---- resolution: recover vs die ----

// A LOW-resistance infected plant eventually DIES (deterministically) once it has
// been sick past the resolution window.
TEST(PlantDisease, LowResistanceInfectedDies) {
    entt::registry r;
    auto sick = spawnPlant(r,
                           0.0f,
                           0.0f,
                           DState::Infected,
                           /*infection*/ 600,
                           /*resistance*/ 0); // below kRecoverResistance

    for (int t = 1; t <= 120; ++t) {
        RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
    }
    EXPECT_TRUE(isState(r, sick, DState::Dead))
        << "a low-resistance infected plant must die at resolution";
}

// A HIGH-resistance infected plant eventually RECOVERS, and recovery RAISES its
// resistance (acquired immunity).
TEST(PlantDisease, HighResistanceInfectedRecoversAndGainsResistance) {
    entt::registry r;
    auto sick = spawnPlant(r,
                           0.0f,
                           0.0f,
                           DState::Infected,
                           /*infection*/ 600,
                           /*resistance*/ 600); // at/above kRecoverResistance
    const std::uint16_t before = r.get<Comp::PlantHealthComponent>(sick).resistance;

    for (int t = 1; t <= 120; ++t) {
        RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
    }
    EXPECT_TRUE(isState(r, sick, DState::Recovered))
        << "a resistant infected plant must recover at resolution";
    EXPECT_GT(r.get<Comp::PlantHealthComponent>(sick).resistance, before)
        << "recovery must raise resistance (acquired immunity)";
}

// ---- determinism: run == replay ----

// Identical setup + identical tick sequence -> byte-identical health state.
TEST(PlantDisease, RunEqualsReplay) {
    auto run = [] {
        entt::registry r;
        // A small infected cluster + susceptible + tended neighbours.
        spawnPlant(r, 0.0f, 0.0f, DState::Infected, 700, 100);
        spawnPlant(r, 1.5f, 0.0f, DState::Healthy, 0, 50);
        spawnPlant(r, -1.0f, 1.0f, DState::Healthy, 0, 900);
        spawnPlant(r, 2.0f, 2.0f, DState::Healthy, 0, 500);
        spawnPlant(r, 0.5f, -2.5f, DState::Infected, 400, 700);

        for (int t = 1; t <= 100; ++t) {
            RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
        }

        // Read out every plant's full health state in id order.
        std::vector<entt::entity> ents;
        for (auto e : r.view<Comp::PlantHealthComponent>())
            ents.push_back(e);
        std::sort(ents.begin(), ents.end(), [](entt::entity a, entt::entity b) {
            return entt::to_integral(a) < entt::to_integral(b);
        });
        std::vector<std::uint32_t> out;
        for (auto e : ents) {
            const auto& h = r.get<Comp::PlantHealthComponent>(e);
            out.push_back(h.infection);
            out.push_back(h.resistance);
            out.push_back(h.state);
            out.push_back(h.infected_ticks);
        }
        return out;
    };
    EXPECT_EQ(run(), run());
}

// Determinism is INDEPENDENT of entity creation/insertion order: building the same
// plants in a different order yields the same per-position outcome (id-ordered
// traversal + two-phase snapshot make spread order-independent).
TEST(PlantDisease, OrderIndependentSpread) {
    // Helper: run a fixed scenario, return (victim infection, victim state).
    auto scenario = [](bool source_first) {
        entt::registry r;
        entt::entity src, victim;
        if (source_first) {
            src = spawnPlant(r, 0.0f, 0.0f, DState::Infected, 900, 0);
            victim = spawnPlant(r, 1.0f, 0.0f, DState::Healthy, 0, 0);
        } else {
            victim = spawnPlant(r, 1.0f, 0.0f, DState::Healthy, 0, 0);
            src = spawnPlant(r, 0.0f, 0.0f, DState::Infected, 900, 0);
        }
        (void)src;
        for (int t = 1; t <= 10; ++t) {
            RunPlantDiseaseOnTick(r, static_cast<std::uint64_t>(t));
        }
        const auto& h = r.get<Comp::PlantHealthComponent>(victim);
        return std::pair<std::uint16_t, std::uint8_t>{h.infection, h.state};
    };
    EXPECT_EQ(scenario(true), scenario(false));
}

TEST(PlantDisease, CandidateEmptyAndNonParticipantRostersAreNoOps) {
    entt::registry registry;
    const auto entity = registry.create();
    registry.emplace<Comp::PlantTag>(entity);
    registry.emplace<Comp::TransformComponent>(entity);
    const auto stats = RunPlantDiseaseOnTick<true>(registry, 1);
    EXPECT_EQ(stats.considered, 0);
    EXPECT_EQ(stats.infected, 0);
    EXPECT_EQ(stats.new_infections, 0);
    EXPECT_EQ(stats.recovered, 0);
    EXPECT_EQ(stats.died, 0);
    registry.clear();
    EXPECT_EQ(RunPlantDiseaseOnTick<true>(registry, 2).considered, 0);
    EXPECT_EQ(luminumbra::foliage::RunPlantDiseaseRegional<true>(registry, 2, {}).considered, 0);
}

TEST(PlantDisease, RegionalElapsedPreservesIntegerThresholdsAndFrozenNeighbors) {
    namespace F = luminumbra::foliage;
    namespace W = Luminumbra::world;
    for (const bool stable_identity : {false, true}) {
        SCOPED_TRACE(stable_identity);
        entt::registry regional, reference;
        const std::array owners{
            W::RegionKey{-1, -1}, W::RegionKey{0, -1}, W::RegionKey{-1, 0}, W::RegionKey{0, 0}};
        std::array<entt::entity, 7> entities{};
        for (auto* registry : {&regional, &reference}) {
            entities[0] = spawnPlant(*registry, -1, -1, DState::Infected, 999, 0);
            entities[1] = spawnPlant(*registry, 1, -1, DState::Healthy, 490, 1);
            entities[2] = spawnPlant(*registry, -1, 1, DState::Infected, 900, 0);
            entities[3] = spawnPlant(*registry, 1, 1, DState::Infected, 499, 0);
            entities[4] = spawnPlant(*registry, -100, -100, DState::Infected, 1000, 900);
            entities[5] = spawnPlant(*registry, -120, -100, DState::Infected, 1000, 0);
            entities[6] = spawnPlant(*registry, 1, -1, DState::Healthy, 490, 0);
            registry->emplace<Comp::PlantGrowthComponent>(entities[6]).planted_tick = 195;
            if (registry == &reference)
                registry->remove<Comp::PlantTag>(entities[6]);
            for (std::size_t index = 0; index < entities.size(); ++index) {
                const auto owner = owners[index == 6 ? 1 : (index < 4 ? index : 0)];
                registry->emplace<Comp::PlantRegionComponent>(
                    entities[index], Comp::PlantRegionComponent{index + 1u, owner.x, owner.z, 0u});
                registry->emplace<Comp::SimulationIdentityComponent>(entities[index], index + 1u);
            }
            registry->get<Comp::PlantHealthComponent>(entities[4]).infected_ticks = 89;
            registry->get<Comp::PlantHealthComponent>(entities[5]).infected_ticks = 89;
        }
        const std::array due{owners[0], owners[1], owners[3]};
        const std::map<W::RegionKey, std::uint32_t> windows{
            {owners[0], 120}, {owners[1], 118}, {owners[2], 120}, {owners[3], 0}};
        const W::RegionConsumerGate gate(regional, due, W::RegionElapsedTicks(windows));
        const auto result = stable_identity ? F::RunPlantDiseaseRegional<true>(regional, 200, gate)
                                            : F::RunPlantDiseaseRegional(regional, 200, gate);
        F::PlantDiseaseStats expected;
        for (std::uint64_t tick = 81; tick <= 200; ++tick) {
            if (tick == 195)
                reference.emplace<Comp::PlantTag>(entities[6]);
            std::vector<W::RegionKey> active{owners[0]};
            if (tick >= 83)
                active.push_back(owners[1]);
            const W::RegionConsumerGate step_gate(reference, active);
            const auto step = stable_identity
                                  ? RunPlantDiseaseOnTick<true>(reference, tick, 0, step_gate)
                                  : RunPlantDiseaseOnTick(reference, tick, 0, step_gate);
            expected.considered += step.considered;
            expected.infected += step.infected;
            expected.new_infections += step.new_infections;
            expected.recovered += step.recovered;
            expected.died += step.died;
        }
        EXPECT_EQ(result.considered, expected.considered);
        EXPECT_EQ(result.infected, expected.infected);
        EXPECT_EQ(result.new_infections, expected.new_infections);
        EXPECT_EQ(result.recovered, expected.recovered);
        EXPECT_EQ(result.died, expected.died);
        EXPECT_EQ(result.new_infections, 1);
        EXPECT_EQ(result.recovered, 1);
        EXPECT_EQ(result.died, 3);
        for (const auto entity : entities) {
            const auto& actual = regional.get<Comp::PlantHealthComponent>(entity);
            const auto& oracle = reference.get<Comp::PlantHealthComponent>(entity);
            EXPECT_EQ(actual.infection, oracle.infection);
            EXPECT_EQ(actual.resistance, oracle.resistance);
            EXPECT_EQ(actual.state, oracle.state);
            EXPECT_EQ(actual.infected_ticks, oracle.infected_ticks);
        }
        EXPECT_EQ(regional.get<Comp::PlantHealthComponent>(entities[2]).infection, 900u);
        EXPECT_EQ(regional.get<Comp::PlantHealthComponent>(entities[3]).infection, 499u);
        EXPECT_EQ(regional.get<Comp::PlantHealthComponent>(entities[4]).resistance, 1000u);
        // This late-born target has only frozen/zero-window infectious neighbours.
        EXPECT_TRUE(isState(regional, entities[6], DState::Healthy));
        EXPECT_EQ(regional.get<Comp::PlantHealthComponent>(entities[6]).infection, 442u);
        // Seven membership queries and six elapsed queries, plus the three-owner build.
        EXPECT_EQ(gate.owner_visits(), 16u);
    }
}

TEST(PlantDisease, RegionalZeroBoundsBirthAndSaturatedDuration) {
    namespace F = luminumbra::foliage;
    namespace W = Luminumbra::world;
    for (const std::uint32_t elapsed : {0u, 1u, 36001u, 65536u, 65537u}) {
        SCOPED_TRACE(elapsed);
        entt::registry registry;
        const auto entity = spawnPlant(registry, 100, 100, DState::Infected, 900, 0);
        registry.get<Comp::PlantHealthComponent>(entity).infected_ticks =
            std::numeric_limits<std::uint32_t>::max();
        const std::array due{W::RegionKey{0, 0}};
        const std::map<W::RegionKey, std::uint32_t> windows{{due[0], elapsed}};
        const W::RegionConsumerGate gate(registry, due, W::RegionElapsedTicks(windows));
        if (elapsed > 65536) {
            EXPECT_THROW(F::RunPlantDiseaseRegional(registry, 65536, gate), std::invalid_argument);
            EXPECT_TRUE(isState(registry, entity, DState::Infected));
            EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(entity).infection, 900u);
        } else {
            const auto result = F::RunPlantDiseaseRegional(registry, 65536, gate);
            EXPECT_EQ(result.considered, static_cast<int>(elapsed));
            EXPECT_EQ(result.died, elapsed == 0 ? 0 : 1);
            EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(entity).infected_ticks,
                      std::numeric_limits<std::uint32_t>::max());
            EXPECT_TRUE(isState(registry, entity, elapsed == 0 ? DState::Infected : DState::Dead));
        }
    }
    entt::registry registry;
    const auto entity = spawnPlant(registry, 100, 100, DState::Infected, 900, 0);
    registry.emplace<Comp::PlantGrowthComponent>(entity).planted_tick = 100;
    const std::array due{W::RegionKey{0, 0}};
    std::map<W::RegionKey, std::uint32_t> windows{{due[0], 3}};
    const W::RegionConsumerGate gate(registry, due, W::RegionElapsedTicks(windows));
    EXPECT_THROW(F::RunPlantDiseaseRegional(registry, 1, gate), std::invalid_argument);
    EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(entity).infected_ticks, 0u);
    EXPECT_EQ(F::RunPlantDiseaseRegional(registry, 99, gate).considered, 0);
    EXPECT_EQ(F::RunPlantDiseaseRegional(registry, 100, gate).considered, 1);
    EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(entity).infected_ticks, 1u);
    windows[due[0]] = 0;
    EXPECT_EQ(F::RunPlantDiseaseRegional(registry, 101, gate).considered, 0);
    EXPECT_EQ(RunPlantDiseaseOnTick(registry, 101, 0, gate).considered, 1);
    EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(entity).infected_ticks, 2u);
}

TEST(PlantDisease, RegionalInvalidIdentityRefusesBeforeHealthChanges) {
    namespace F = luminumbra::foliage;
    for (const int failure : {0, 1, 2, 3}) {
        entt::registry registry;
        const auto first = spawnPlant(registry, 100, 100, DState::Infected, 900, 0);
        const auto second = spawnPlant(registry, 101, 100, DState::Healthy, 490, 0);
        registry.emplace<Comp::SimulationIdentityComponent>(first, 1u);
        if (failure != 0) {
            registry.emplace<Comp::SimulationIdentityComponent>(
                second,
                failure == 1
                    ? 0u
                    : (failure == 2 ? 1u
                                    : Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit));
        }
        EXPECT_THROW(F::RunPlantDiseaseRegional<true>(registry, 100, {}), std::logic_error);
        EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(first).infected_ticks, 0u);
        EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(first).infection, 900u);
        EXPECT_EQ(registry.get<Comp::PlantHealthComponent>(second).infection, 490u);
        EXPECT_TRUE(isState(registry, second, DState::Healthy));
    }
}

} // namespace
