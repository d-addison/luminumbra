#include "../support/PollinationOracle.h"
#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/core/PhaseScheduler.h"
#include "luminumbra_common/core/WaterComponents.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/simulation/SimBudgetTelemetry.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_server/ServerWorldRunner.h"
#include "luminumbra_server/modes/SmokeArtifact.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <system_error>
#include <utility>

namespace {
namespace fs = std::filesystem;
using luminumbra::simulation::SimBudgetStage;
using luminumbra::simulation::SimBudgetTelemetry;

// Keep the replay oracle explicit: a new stage must be reviewed before it is covered.
constexpr std::array kWorkComparedStages = {
    SimBudgetStage::ServerPhysics,
    SimBudgetStage::Animation,
    SimBudgetStage::Instinct,
    SimBudgetStage::Perception,
    SimBudgetStage::Scent,
    SimBudgetStage::Locomotion,
    SimBudgetStage::Creatures,
    SimBudgetStage::Wind,
    SimBudgetStage::Weather,
    SimBudgetStage::WindWeather,
    SimBudgetStage::Aether,
    SimBudgetStage::Energy,
    SimBudgetStage::Irrigation,
    SimBudgetStage::Soil,
    SimBudgetStage::Plants,
    SimBudgetStage::Pollination,
    SimBudgetStage::Disease,
    SimBudgetStage::Crops,
    SimBudgetStage::Fire,
    SimBudgetStage::Grazing,
    SimBudgetStage::Lifespan,
    SimBudgetStage::Alarm,
    SimBudgetStage::Decay,
    SimBudgetStage::Circadian,
    SimBudgetStage::Territory,
    SimBudgetStage::Packs,
    SimBudgetStage::Migration,
    SimBudgetStage::Events,
    SimBudgetStage::ServerStreaming,
    SimBudgetStage::ServerWater,
};
static_assert(
    [] {
        if (kWorkComparedStages.size() != static_cast<std::size_t>(SimBudgetStage::Count))
            return false;
        for (std::size_t stage = 0; stage < kWorkComparedStages.size(); ++stage)
            if (static_cast<std::size_t>(kWorkComparedStages[stage]) != stage)
                return false;
        return true;
    }(),
    "Compare every simulation budget stage exactly once in enum order");

void ExpectStageSamples(const SimBudgetTelemetry& trace, std::uint64_t ticks, bool active_regions) {
    for (std::size_t stage = 0; stage < trace.SamplesByStage().size(); ++stage) {
        SCOPED_TRACE(std::string(luminumbra::simulation::kSimBudgetStageNames[stage]));
        const auto& samples = trace.SamplesByStage()[stage];
        const auto identity = static_cast<SimBudgetStage>(stage);
        const bool unexecuted =
            active_regions ? identity == SimBudgetStage::Wind || identity == SimBudgetStage::Weather
                           : identity == SimBudgetStage::WindWeather;
        if (unexecuted) {
            EXPECT_TRUE(samples.empty());
            continue;
        }
        ASSERT_EQ(samples.size(), ticks);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            EXPECT_EQ(samples[i].tick, i + 1);
            if (identity == SimBudgetStage::Wind || identity == SimBudgetStage::Weather) {
                EXPECT_EQ(samples[i].work, 64u * 64u);
            } else if (identity == SimBudgetStage::WindWeather) {
                EXPECT_EQ(samples[i].work, 2u * 64u * 64u);
            } else if (identity == SimBudgetStage::ServerPhysics) {
                EXPECT_EQ(samples[i].work, 1u);
            }
        }
    }
}

// Call after ExpectStageSamples succeeds so the first plant and creature samples exist.
void ExpectWorkSummary(const SimBudgetTelemetry& trace, std::uint64_t ticks, bool active_regions) {
    EXPECT_GT(trace.Summarize(SimBudgetStage::Creatures).work_total, 0u);
    EXPECT_GT(trace.Summarize(SimBudgetStage::Plants).work_total, 0u);
    EXPECT_GT(trace.Summarize(SimBudgetStage::Scent).work_total, 0u);
    EXPECT_EQ(trace.Summarize(SimBudgetStage::Wind).work_total,
              active_regions ? 0u : ticks * 64u * 64u);
    EXPECT_EQ(trace.Summarize(SimBudgetStage::Weather).work_total,
              active_regions ? 0u : ticks * 64u * 64u);
    EXPECT_EQ(trace.Summarize(SimBudgetStage::WindWeather).work_total,
              active_regions ? ticks * 2u * 64u * 64u : 0u);
    EXPECT_EQ(trace.SamplesByStage()[static_cast<std::size_t>(SimBudgetStage::Plants)][0].work, 6u);
    EXPECT_EQ(trace.SamplesByStage()[static_cast<std::size_t>(SimBudgetStage::Creatures)][0].work,
              8u);
}

void ExpectMatchingWork(const SimBudgetTelemetry& first, const SimBudgetTelemetry& repeated) {
    for (const auto identity : kWorkComparedStages) {
        const auto stage = static_cast<std::size_t>(identity);
        SCOPED_TRACE(std::string(luminumbra::simulation::kSimBudgetStageNames[stage]));
        const auto& expected = first.SamplesByStage()[stage];
        const auto& actual = repeated.SamplesByStage()[stage];
        ASSERT_EQ(actual.size(), expected.size());
        // Compare individual ticks and work, including dynamic work invisible to hashes.
        // Duration is observational wall-clock data and must not match across runs.
        for (std::size_t sample = 0; sample < expected.size(); ++sample) {
            EXPECT_EQ(actual[sample].tick, expected[sample].tick) << "sample=" << sample;
            EXPECT_EQ(actual[sample].work, expected[sample].work) << "sample=" << sample;
        }
    }
}

class SimBudgetWorldParity : public testing::TestWithParam<bool> {
private:
    fs::path root;

protected:
    const fs::path& Root() const {
        return root;
    }

    void SetUp() override {
        root = Luminumbra::TestSupport::CreateUniqueTempDirectory("sim_budget_parity_");
        fs::create_directories(root / "worlds/atlas/presets");
        // Telemetry neutrality uses a fixed historical terrain workload.
        fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets-rev6/default.json",
                      root / "worlds/atlas/presets/default.json");
        fs::create_directories(root / "data");
        fs::copy(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common",
                 root / "data/common",
                 fs::copy_options::recursive);
        // The counted roster is the eight fixed creatures, without the shipped founders.
        ASSERT_TRUE(fs::remove(root / "data/common/sim/distant_policy.json"));
        const fs::path systems_path = root / "data/common/systems.json";
        nlohmann::json systems;
        {
            std::ifstream input(systems_path);
            input >> systems;
        }
        // Pin legacy simulation gates; the active-region axis remains exercised.
        for (auto& entry : systems["sim"].items()) {
            if (entry.value().is_object())
                entry.value()["enabled"] = false;
        }
        systems["sim"]["active_regions"]["enabled"] = GetParam();
        std::ofstream(systems_path) << systems.dump(2) << '\n';
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    static std::map<std::string, std::pair<std::uint64_t, std::uint64_t>>
    SavedContentFingerprints(const fs::path& directory) {
        namespace P = Luminumbra::Persistence;
        std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> result;
        for (const auto& entry : fs::recursive_directory_iterator(directory)) {
            if (!entry.is_regular_file())
                continue;
            std::uint64_t bytes = 0, hash = 0;
            if (entry.path() == P::snapshot_index_path(directory)) {
                P::SnapshotIndex index;
                EXPECT_TRUE(P::read_snapshot_index(directory, index, nullptr));
                // design.md:55-60 permits a new transaction header for an identical save;
                // unchanged member identities AND generations must remain identical (:57).
                index.generation = 0;
                index.txn_id = 0;
                const auto canonical = P::encode_snapshot_index(index);
                bytes = canonical.size();
                hash = P::fnv1a64_bytes(canonical.data(), canonical.size());
            } else {
                bool exists = false;
                EXPECT_TRUE(P::hash_file(entry.path(), bytes, hash, exists, nullptr));
                EXPECT_TRUE(exists);
            }
            // Stream payloads: copying two whole saves alongside the live water-authoritative
            // world can exhaust memory. The index uses this same size/FNV identity (design.md:55).
            result.emplace(entry.path().lexically_relative(directory).generic_string(),
                           std::make_pair(bytes, hash));
        }
        return result;
    }
    static void ExpectWorkItemTicks(const SimBudgetTelemetry& trace, std::uint64_t ticks) {
        for (std::size_t counter = 0; counter < trace.WorkItems().size(); ++counter) {
            SCOPED_TRACE(counter);
            const auto& samples = trace.WorkItems()[counter];
            ASSERT_EQ(samples.size(), ticks);
            for (std::size_t i = 0; i < samples.size(); ++i)
                EXPECT_EQ(samples[i].tick, i + 1);
        }
    }
};

TEST_P(SimBudgetWorldParity, Populated3600TicksPreserveWorldHashAndReplayWork) {
    constexpr std::uint64_t ticks = 3600;
    std::string untraced_hash;
    SimBudgetTelemetry first_trace;
    // One untraced world and two independent traced worlds per parameter.
    for (int pass = 0; pass < 3; ++pass) {
        SCOPED_TRACE(pass);
        Luminumbra::Server::ServerWorldRunnerConfig config;
        config.root_path = Root().generic_string() + "/";
        config.seed = "1337";
        config.surface_radius = 1;
        config.collision_radius = 1;
        config.ecology_roster = true;
        config.planted_roster = true;
        config.sim_budget = pass != 0;
        config.autosave_interval_ticks = 0; // Saves are tested explicitly below.
        config.finite_hydrology = false;
        Luminumbra::Server::ServerWorldRunner runner(config);
        ASSERT_TRUE(runner.Boot());
        EXPECT_FALSE(runner.Session()->FiniteHydrologyEnabled());
        EXPECT_EQ(runner.Session()->GetWorldSystem()->debug_water_sim_resolution(), 8);
        EXPECT_FALSE(runner.Session()->WeatherRainEnabled());
        EXPECT_FALSE(runner.Session()->WeatherEventsEnabled());
        EXPECT_FALSE(runner.Session()->AetherStateEnabled());
        ASSERT_EQ(runner.Session()->ActiveRegionsEnabled(), GetParam());
        ASSERT_EQ(runner.CreatureCount(), 8u);
        ASSERT_FALSE(
            runner.Session()->GetRegistry().view<Luminumbra::Components::PlantTag>().empty());
        // This fixture has no avatars, so the runner supplies no activation
        // anchors. Pin plant owners to exercise actual scheduled growth work.
        for (const auto plant :
             runner.Session()->GetRegistry().view<Luminumbra::Components::PlantTag>()) {
            const auto& position = runner.Session()
                                       ->GetRegistry()
                                       .get<Luminumbra::Components::TransformComponent>(plant)
                                       .position;
            runner.Session()->PinActiveRegion(
                Luminumbra::world::ActiveRegionLedger::region_at(position), true);
        }
        const auto report = runner.RunFixedTicks(ticks);
        ASSERT_EQ(report.ticks_executed, ticks);
        // Recorded in every pass, including the one whose hash is the baseline.
        EXPECT_EQ(report.stage_telemetry.ticks, ticks);
        EXPECT_EQ(report.stage_telemetry.regions_enabled, GetParam());
        // Oracle is the previous hard-coded order, repeated once per executed tick.
        Luminumbra::ExecutionTrace expected_schedule;
        for (std::uint64_t tick = 0; tick < ticks; ++tick) {
            expected_schedule.record("phase", "Ecology", "ecology.pollination");
            expected_schedule.record("phase", "Ecology", "ecology.disease");
        }
        EXPECT_EQ(runner.Session()->GetEcologyScheduleTraceHash(), expected_schedule.hash());
        const std::string hash = runner.ComputeWorldHash();
        ASSERT_FALSE(hash.empty());
        std::cout << "SimBudgetParity active_regions=" << GetParam()
                  << " telemetry=" << config.sim_budget << " world_hash=" << hash << '\n';
        if (pass == 0) {
            untraced_hash = hash;
            for (const auto& samples : runner.Session()->GetSimBudgetTelemetry().SamplesByStage()) {
                EXPECT_TRUE(samples.empty());
            }
            for (const auto& samples : runner.Session()->GetSimBudgetTelemetry().WorkItems()) {
                EXPECT_TRUE(samples.empty());
            }
        } else {
            EXPECT_EQ(hash, untraced_hash);
            const auto& trace = runner.Session()->GetSimBudgetTelemetry();
            ASSERT_NO_FATAL_FAILURE(ExpectWorkItemTicks(trace, ticks));
            ASSERT_NO_FATAL_FAILURE(ExpectStageSamples(trace, ticks, GetParam()));
            ExpectWorkSummary(trace, ticks, GetParam());
            // Capture before the save toggle clears session telemetry.
            if (pass == 1)
                first_trace = trace;
            else {
                EXPECT_TRUE(first_trace.WorkMatches(trace));
                ASSERT_NO_FATAL_FAILURE(ExpectMatchingWork(first_trace, trace));
            }
        }

        // Exercise the ordinary save path, including live plant persistence and
        // metadata, across the toggle at the same settled tick.
        ASSERT_TRUE(runner.Session()->SaveWorldState());
        ASSERT_TRUE(runner.Session()->SaveWorld());
        const auto before = SavedContentFingerprints(runner.Session()->GetWorldSaveDir());
        runner.Session()->SetSimBudgetTelemetryEnabled(!config.sim_budget);
        ASSERT_TRUE(runner.Session()->SaveWorldState());
        ASSERT_TRUE(runner.Session()->SaveWorld());
        EXPECT_EQ(SavedContentFingerprints(runner.Session()->GetWorldSaveDir()), before);
        runner.Shutdown();
    }
}
TEST_P(SimBudgetWorldParity, EcologyScheduleVisitsOnlyExecutedTicksWithEmptyRoster) {
    Luminumbra::Server::ServerWorldRunnerConfig config;
    config.root_path = Root().generic_string() + "/";
    config.seed = "1337";
    config.surface_radius = 1;
    config.collision_radius = 1;
    config.autosave_interval_ticks = 0;
    config.finite_hydrology = false;
    Luminumbra::Server::ServerWorldRunner runner(config);
    ASSERT_TRUE(runner.Boot());
    auto* session = runner.Session();
    ASSERT_NE(session, nullptr);
    ASSERT_EQ(session->ActiveRegionsEnabled(), GetParam());
    ASSERT_TRUE(session->GetRegistry().view<Luminumbra::Components::PlantTag>().empty());
    Luminumbra::ExecutionTrace expected;
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    EXPECT_EQ(session->TickSimulation(0.0), 0u);
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    const double fixed_dt = session->GetSimulationClock().fixed_dt();
    EXPECT_EQ(session->TickSimulation(fixed_dt * 0.5), 0u);
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    ASSERT_EQ(session->TickSimulation(fixed_dt * 0.5), 1u);
    expected.record("phase", "Ecology", "ecology.pollination");
    expected.record("phase", "Ecology", "ecology.disease");
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    // The session clamps catch-up below the shared clock default. Request one
    // tick past that cap, so only the executed batch may reach the trace.
    const std::uint32_t cap = session->GetSimulationClock().max_catch_up_ticks();
    ASSERT_GE(cap, 2u);
    ASSERT_EQ(session->TickSimulation(fixed_dt * static_cast<double>(cap + 1)), cap);
    for (std::uint32_t tick = 0; tick < cap; ++tick) {
        expected.record("phase", "Ecology", "ecology.pollination");
        expected.record("phase", "Ecology", "ecology.disease");
    }
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    EXPECT_FALSE(session->CreateTransientWorld("Refused schedule", "1337", "missing-preset"));
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    ASSERT_TRUE(session->CreateTransientWorld("Reset schedule", "1337", "default"));
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    ASSERT_EQ(session->TickSimulation(fixed_dt), 1u);
    expected.record("phase", "Ecology", "ecology.pollination");
    expected.record("phase", "Ecology", "ecology.disease");
    EXPECT_EQ(session->GetEcologyScheduleTraceHash(), expected.hash());
    runner.Shutdown();
    runner.Shutdown();
    // A new session starts with its own registry and trace after teardown.
    const Luminumbra::world::GameSession next;
    EXPECT_EQ(next.GetEcologyScheduleTraceHash(), Luminumbra::ExecutionTrace{}.hash());
}

TEST_P(SimBudgetWorldParity, PollinationIndexMatchesBruteForceWorldHash) {
    namespace C = Luminumbra::Components;
    namespace F = luminumbra::foliage;
    using Gate = Luminumbra::world::RegionConsumerGate;
    std::string reference_hash;
    std::string reference_bytes;
    for (const bool indexed : {false, true}) {
        Luminumbra::Server::ServerWorldRunnerConfig config;
        config.root_path = Root().generic_string() + "/";
        config.seed = "1337";
        config.surface_radius = 1;
        config.collision_radius = 1;
        config.ecology_roster = true;
        config.planted_roster = true;
        config.autosave_interval_ticks = 0;
        config.finite_hydrology = false;
        Luminumbra::Server::ServerWorldRunner runner(config);
        ASSERT_TRUE(runner.Boot());
        auto& registry = runner.Session()->GetRegistry();
        std::uint32_t count = 0;
        for (const auto plant : registry.view<C::PlantTag, C::PlantGrowthComponent>()) {
            registry.patch<C::PlantGrowthComponent>(plant, [](auto& growth) {
                growth.stage = static_cast<std::uint8_t>(C::PlantStage::Flowering);
            });
            registry.emplace_or_replace<C::PollinationTag>(plant);
            registry.emplace_or_replace<C::PollinationComponent>(plant);
            // Coincident donors exercise identity ties.
            registry.patch<C::TransformComponent>(
                plant, [](auto& transform) { transform.position = {0.0f, 0.0f, 0.0f}; });
            ++count;
        }
        ASSERT_GE(count, 2u);
        const Gate gate;
        for (const auto tick : {1u, 2u, 99u}) {
            const auto stats =
                indexed ? F::RunPollinationOnTick(registry, tick, {1.0f, -1.0f}, 99, 0.05f, gate)
                        : Luminumbra::TestSupport::PollinationOracle::BrutePollination(
                              registry, tick, {1.0f, -1.0f}, gate);
            EXPECT_EQ(stats.crossed, count);
        }
        const auto bytes = Luminumbra::Ecs::SerializeEntityRegistrySnapshotJson(
            F::BuildPlantEntitySnapshot(registry));
        const auto hash = runner.ComputeWorldHash();
        ASSERT_FALSE(hash.empty());
        if (indexed) {
            EXPECT_EQ(bytes, reference_bytes);
            EXPECT_EQ(hash, reference_hash);
        } else {
            reference_bytes = bytes;
            reference_hash = hash;
        }
        runner.Shutdown();
    }
}
INSTANTIATE_TEST_SUITE_P(ActiveRegions,
                         SimBudgetWorldParity,
                         testing::Bool(),
                         [](const testing::TestParamInfo<bool>& parameter) {
                             return parameter.param ? "Enabled" : "Disabled";
                         });

class SimBudgetAutosave : public testing::TestWithParam<std::string> {
protected:
    fs::path root;

    void SetUp() override {
        root = Luminumbra::TestSupport::CreateUniqueTempDirectory("sim_budget_autosave_");
        fs::create_directories(root / "worlds/atlas/presets");
        const auto preset = GetParam() + ".json";
        fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets" / preset,
                      root / "worlds/atlas/presets" / preset);
        fs::create_directories(root / "data");
        fs::copy(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common",
                 root / "data/common",
                 fs::copy_options::recursive);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

TEST_P(SimBudgetAutosave, StationaryCaptureStaysSettledAcrossAutosaves) {
    // Cross several capture autosaves while keeping the integration workload bounded.
    constexpr std::uint64_t ticks = 120;
    Luminumbra::Server::ServerWorldRunnerConfig config;
    config.root_path = root.generic_string() + "/";
    config.seed = "1337";
    config.preset = GetParam();
    config.surface_radius = 1;
    config.collision_radius = 1;
    config.avatar_count = 0;
    config.moving_anchor = false;
    config.ecology_roster = true;
    config.planted_roster = true;
    config.sim_budget = true;
    config.autosave_interval_ticks = 30;
    Luminumbra::Server::ServerWorldRunner runner(config);
    ASSERT_TRUE(runner.Boot());
    ASSERT_TRUE(runner.Session()->ActiveRegionsEnabled());
    ASSERT_TRUE(runner.Session()->FiniteHydrologyEnabled());
    namespace C = Luminumbra::Components;
    const auto plants = runner.Session()->GetRegistry().view<const C::PlantGrowthComponent>();
    ASSERT_EQ(plants.size(), 6u);
    for (const auto entity : plants) {
        const auto& growth = plants.get<const C::PlantGrowthComponent>(entity);
        EXPECT_EQ(growth.last_tick, 0u);
        EXPECT_EQ(growth.growth_points, 0u);
        EXPECT_EQ(growth.stress_points, 0u);
    }
    // Drain between intervals so even a slow filesystem exercises each scheduled save.
    for (std::uint64_t tick = 0; tick < ticks; tick += config.autosave_interval_ticks) {
        auto report = runner.RunFixedTicks(config.autosave_interval_ticks);
        ASSERT_EQ(report.ticks_executed, config.autosave_interval_ticks);
        EXPECT_FALSE(report.region_fault) << report.region_fault_message;
        runner.DrainAutosave(report);
        EXPECT_EQ(report.autosave_passes, 1u);
    }
    EXPECT_EQ(runner.Session()->GetPersistenceStatus().failures, 0u);
    // Exercise the shipping no-avatar configuration without supplying anchors or pinning
    // regions here. Candidate counts alone used to report work for plants that never grew.
    ASSERT_EQ(plants.size(), 6u);
    for (const auto entity : plants) {
        const auto& growth = plants.get<const C::PlantGrowthComponent>(entity);
        EXPECT_EQ(growth.last_tick, ticks);
        EXPECT_TRUE(growth.growth_points > 0u || growth.stress_points > 0u);
    }
    const auto& trace = runner.Session()->GetSimBudgetTelemetry();
    EXPECT_GT(trace.Summarize(SimBudgetStage::Plants).work_total, 0u);
    const auto& samples =
        runner.Session()
            ->GetSimBudgetTelemetry()
            .SamplesByStage()[static_cast<std::size_t>(SimBudgetStage::ServerStreaming)];
    ASSERT_EQ(samples.size(), ticks);
    for (const auto& sample : samples) {
        EXPECT_EQ(sample.work, 0u) << "tick=" << sample.tick;
    }
    runner.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(CapturePresets,
                         SimBudgetAutosave,
                         testing::Values("default", "mountains", "archipelago"),
                         [](const testing::TestParamInfo<std::string>& parameter) {
                             return parameter.param;
                         });

class RegionalCadenceRunner : public SimBudgetAutosave {};

void ExpectCurrentRegionalWater(const Luminumbra::Server::ServerTickReport& report,
                                const Luminumbra::Systems::WaterSystem& water,
                                std::int64_t sources_before,
                                std::uint64_t tick) {
    using Luminumbra::Server::RegionalCadenceWorkload;
    ASSERT_FALSE(report.region_fault) << report.region_fault_message;
    ASSERT_EQ(report.ticks_executed, 1u);
    ASSERT_EQ(report.frames_executed, 1u);
    ASSERT_TRUE(report.regional_cadence.has_value());
    if (!report.regional_cadence) {
        return;
    }
    const auto& diagnostic = report.regional_cadence.value();
    EXPECT_EQ(diagnostic.tick, tick);
    EXPECT_EQ(diagnostic.observations, 1u);
    EXPECT_EQ(diagnostic.owner_visits, RegionalCadenceWorkload::kParticipants);
    ASSERT_EQ(water.debug_sources_seen() - sources_before, 9);
    EXPECT_EQ(diagnostic.water_sources_seen, water.debug_sources_seen());
    EXPECT_EQ(diagnostic.water_publications, 1u);
    EXPECT_EQ(diagnostic.water_deferred_samples, 0u);
    const auto& work = water.regional_work();
    EXPECT_EQ(diagnostic.water_completed_cells, work.water_cells);
    EXPECT_EQ(diagnostic.water_preparation_cells, work.preparation_cells);
    EXPECT_EQ(diagnostic.water_granted_windows, work.allocated_windows);
    EXPECT_EQ(diagnostic.water_border_windows, work.border_windows);
    EXPECT_EQ(diagnostic.water_total_cells_max, work.total_cells);
    EXPECT_EQ(diagnostic.water_resident_visits, work.residents_visited);
    EXPECT_EQ(diagnostic.water_participant_visits, work.participants_visited);
    EXPECT_LE(diagnostic.water_total_cells_max, 4096u);
    for (const auto& owner : diagnostic.owners) {
        EXPECT_EQ(owner.missing_samples, 0u);
        EXPECT_EQ(owner.frozen_water_windows, 0u);
    }
    EXPECT_EQ(diagnostic.owners.back().unadmitted_samples, 1u);
    EXPECT_EQ(diagnostic.owners.back().services, 0u);
}

TEST_P(RegionalCadenceRunner, WorkloadReportsEachWaterTickAndEmitsFinalPublication) {
    namespace S = Luminumbra::Server;
    namespace C = Luminumbra::Components;
    S::ServerWorldRunnerConfig config;
    config.root_path = root.generic_string() + "/";
    config.seed = "1337";
    config.surface_radius = 0;
    config.collision_radius = 0;
    config.regional_cadence_workload = true;
    config.regional_diagnostics = true;
    config.autosave_interval_ticks = 0;
    config.finite_hydrology = false;
    S::ServerWorldRunner runner(config);
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    auto* session = runner.Session();
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->SimulationHostIntegrationEnabled());
    ASSERT_EQ(session->GetSimulationTickCount(), 0u);
    EXPECT_EQ(session->GetRegistry().view<const C::PlantGrowthComponent>().size(), 9u);
    EXPECT_EQ(session->GetRegistry().view<const C::FlowingWaterSourceComponent>().size(), 9u);
    const auto* water = session->GetWaterSystem();
    ASSERT_NE(water, nullptr);
    // Boot settling must not leak publications into a counted invocation.
    const auto empty = runner.RunFixedTicks(0);
    ASSERT_TRUE(empty.regional_cadence.has_value());
    if (!empty.regional_cadence) {
        return;
    }
    EXPECT_EQ(empty.stage_telemetry.ticks, 0u);
    EXPECT_EQ(empty.regional_cadence->observations, 0u);
    EXPECT_EQ(empty.regional_cadence->water_publications, 0u);
    S::SmokeRunResult run;
    // Four single-tick invocations expose absolute attribution, stale work and
    // the final publication without a long capture or an unbounded trace.
    constexpr std::uint64_t ticks = 4;
    // Boot-settled water may spend its first counted tick waking residents, so
    // completed cells are required across the run rather than on every tick.
    std::uint64_t completed_cells = 0;
    for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
        SCOPED_TRACE(tick);
        const auto sources_before = water->debug_sources_seen();
        run.ticks = runner.RunFixedTicks(1);
        ASSERT_NO_FATAL_FAILURE(
            ExpectCurrentRegionalWater(run.ticks, *water, sources_before, tick));
        const auto& stages = run.ticks.stage_telemetry;
        EXPECT_EQ(stages.ticks, 1u);
        EXPECT_EQ(stages[S::ServerStage::Water].work_total, water->cells_stepped_last_update());
        EXPECT_DOUBLE_EQ(stages[S::ServerStage::Simulation].total_ms,
                         run.ticks.timing.simulation_ms);
        EXPECT_TRUE(stages.regions_enabled);
        EXPECT_EQ(stages.regions.due_total, session->GetRegionSchedule().due.size());
        EXPECT_GT(stages.regions.records_max, 0u);
        if (run.ticks.regional_cadence) {
            completed_cells += run.ticks.regional_cadence->water_completed_cells;
        }
    }
    EXPECT_GT(completed_cells, 0u);
    run.ok = true;
    run.world_hash = runner.ComputeWorldHash();
    run.sub_hashes = runner.ComputeWorldSubHashes();
    run.chunks_streamed = runner.StreamedChunkCount();
    ASSERT_FALSE(run.world_hash.empty());
    ASSERT_GT(run.chunks_streamed, 0u);
    ServerCliOptions options;
    options.ticks = 1;
    options.regional_cadence_workload = true;
    options.artifact_path = (root / "regional.json").generic_string();
    ASSERT_EQ(S::WriteSmokeArtifact(options, run, run), 0);
    nlohmann::json artifact;
    {
        std::ifstream input(root / "regional.json");
        ASSERT_TRUE(input.is_open());
        input >> artifact;
    }
    EXPECT_TRUE(artifact.at("passed").get<bool>());
    const auto& regional = artifact.at("regional_cadence");
    EXPECT_EQ(regional.at("anchors"), 8u);
    EXPECT_EQ(regional.at("participants"), 9u);
    for (const auto* label : {"run", "replay"}) {
        const auto& diagnostic = regional.at(label);
        EXPECT_EQ(diagnostic.at("tick"), ticks);
        EXPECT_EQ(diagnostic.at("observations"), 1u);
        EXPECT_EQ(diagnostic.at("water_publications"), 1u);
        EXPECT_EQ(diagnostic.at("water_deferred_samples"), 0u);
        EXPECT_EQ(diagnostic.at("water_completed_cells"), water->regional_work().water_cells);
    }
    runner.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(DistributedWorkload, RegionalCadenceRunner, testing::Values("default"));
} // namespace
