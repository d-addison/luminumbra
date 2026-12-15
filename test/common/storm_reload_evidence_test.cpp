// Headless storm quit/reload continuity.
//
// Drives the real client capture module (core/scenarios/StormReloadEvidence) against
// two GameSession instances that share one saved-world directory, exactly as the native
// scenario's save and load processes do. Set STORM_RELOAD_ARTIFACT_DIR to also write the
// two phase artifacts, which tools/perf/storm_reload_evidence.py validates.

#include "../support/GameSessionTestWorld.h"

#include "luminumbra_client/core/scenarios/StormReloadEvidence.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/fields/FieldPageState.h"
#include "luminumbra_common/world/GameSession.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

namespace fs = std::filesystem;
namespace Storm = Luminumbra::Client::ScenarioHarness::StormReload;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::world::GameSession;
using nlohmann::json;

constexpr const char* kWorldName = "Storm reload";
constexpr const char* kSeed = "1337";
constexpr const char* kWorldType = "default";

void ConfigureSession(GameSession& session, const HeadlessRoot& root, Luminumbra::JobSystem& jobs) {
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetWaterHighResEnabled(false);
    session.SetWeatherRainEnabled(false);
}

Storm::TickFn TickFor(GameSession& session) {
    return [&session] {
        return session.TickSimulation(session.GetSimulationClock().fixed_dt()) == 1u &&
               !session.GetRegionSchedulerFault();
    };
}

// Mirrors the validator's structural continuity rules for the headless run.
struct Phases {
    Storm::PhaseResult save;
    Storm::PhaseResult load;
};

bool RunPhases(const HeadlessRoot& root, Luminumbra::JobSystem& jobs, Phases& phases) {
    const fs::path session_dir = root.path() / "storm-session";
    {
        GameSession saver;
        ConfigureSession(saver, root, jobs);
        if (!saver.CreateWorld(kWorldName, kSeed, kWorldType)) {
            return false;
        }
        phases.save =
            Storm::RunSavePhase(saver, session_dir, TickFor(saver), "2026-01-01T00:00:00Z");
    }
    GameSession loader;
    ConfigureSession(loader, root, jobs);
    if (!loader.CreateWorld(kWorldName, kSeed, kWorldType) ||
        !loader.LoadWorldStateFrom(session_dir)) {
        return false;
    }
    phases.load = Storm::RunLoadPhase(loader, session_dir, TickFor(loader), "2026-01-01T00:00:00Z");
    return true;
}

void MaybeDump(const Phases& phases) {
    const char* directory = std::getenv("STORM_RELOAD_ARTIFACT_DIR");
    if (directory == nullptr || *directory == '\0') {
        return;
    }
    EXPECT_TRUE(Storm::WriteArtifact(directory, Storm::kSaveArtifactName, phases.save.artifact));
    EXPECT_TRUE(Storm::WriteArtifact(directory, Storm::kLoadArtifactName, phases.load.artifact));
}

} // namespace

TEST(StormReloadEvidenceTest, SaveReloadResumeKeepsTheActiveStormContinuous) {
    const HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Phases phases;
    ASSERT_TRUE(RunPhases(root, jobs, phases));
    ASSERT_TRUE(phases.save.passed) << phases.save.failure_reason;
    ASSERT_TRUE(phases.load.passed) << phases.load.failure_reason;
    MaybeDump(phases);

    const auto& at_save = phases.save.artifact["captures"]["at_save"];
    const auto& after_continuation = phases.save.artifact["captures"]["after_continuation"];
    const auto& at_load = phases.load.artifact["captures"]["at_load"];
    const auto& after_resume = phases.load.artifact["captures"]["after_resume"];

    // The save captured a live storm, not a quiet world.
    ASSERT_EQ(at_save["storms"].size(), 1u);
    EXPECT_GE(at_save["storms"][0]["active_age"].get<std::uint32_t>(), Storm::kSaveActiveAge);
    EXPECT_GT(at_save["storms"][0]["intensity"]["value"].get<double>(), 0.0);
    EXPECT_EQ(at_save["probes"].size(), at_save["storms"].size() + 4);

    // Reload restores the exact saved state: same clock, anchor, storm identity and bits,
    // pages, per-owner bytes, sub-hashes and probe samples.
    EXPECT_EQ(at_load["simulation_tick"], at_save["simulation_tick"]);
    for (const char* key : {"world_seed",
                            "world_type",
                            "world_identity",
                            "ambient_anchor",
                            "storms",
                            "strikes",
                            "page_count",
                            "fields_digest",
                            "owner_digests",
                            "subhashes",
                            "probes"}) {
        EXPECT_EQ(at_load[key], at_save[key]) << key;
    }

    // Resuming for the same tick count lands on the same state as never quitting.
    EXPECT_EQ(after_resume["simulation_tick"].get<std::uint64_t>(),
              at_load["simulation_tick"].get<std::uint64_t>() + Storm::kResumeTicks);
    for (const char* key : {"simulation_tick",
                            "storms",
                            "strikes",
                            "page_count",
                            "fields_digest",
                            "owner_digests",
                            "subhashes",
                            "probes"}) {
        EXPECT_EQ(after_resume[key], after_continuation[key]) << key;
    }
    EXPECT_EQ(after_resume["storms"][0]["active_age"].get<std::uint32_t>(),
              at_save["storms"][0]["active_age"].get<std::uint32_t>() + Storm::kResumeTicks);
    EXPECT_EQ(after_resume["storms"][0]["spawn_tick"], at_save["storms"][0]["spawn_tick"]);
    EXPECT_EQ(after_resume["storms"][0]["seed_salt"], at_save["storms"][0]["seed_salt"]);
}

TEST(StormReloadEvidenceTest, CaptureDistinguishesAReloadThatDroppedTheStorm) {
    const HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const fs::path session_dir = root.path() / "storm-session";
    GameSession saver;
    ConfigureSession(saver, root, jobs);
    ASSERT_TRUE(saver.CreateWorld(kWorldName, kSeed, kWorldType));
    const auto saved =
        Storm::RunSavePhase(saver, session_dir, TickFor(saver), "2026-01-01T00:00:00Z");
    ASSERT_TRUE(saved.passed) << saved.failure_reason;

    // A reload that forgot to restore the saved state starts a fresh clock with no storm.
    GameSession fresh;
    ConfigureSession(fresh, root, jobs);
    ASSERT_TRUE(fresh.CreateWorld(kWorldName, kSeed, kWorldType));
    const auto dropped = Storm::CaptureSnapshot(fresh);
    const auto& at_save = saved.artifact["captures"]["at_save"];
    EXPECT_TRUE(dropped["storms"].empty());
    EXPECT_NE(dropped["simulation_tick"], at_save["simulation_tick"]);
    EXPECT_NE(dropped["fields_digest"], at_save["fields_digest"]);
    EXPECT_NE(dropped["subhashes"], at_save["subhashes"]);
}

TEST(StormReloadEvidenceTest, SavePhaseRefusesMissingSessionDirectory) {
    const HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    ConfigureSession(session, root, jobs);
    ASSERT_TRUE(session.CreateWorld(kWorldName, kSeed, kWorldType));
    const auto result =
        Storm::RunSavePhase(session, fs::path{}, TickFor(session), "2026-01-01T00:00:00Z");
    EXPECT_FALSE(result.passed);
    EXPECT_EQ(result.failure_reason, "session_dir_missing");
    EXPECT_EQ(result.artifact["passed"], false);
    EXPECT_EQ(result.artifact["failure_reason"], "session_dir_missing");
}

TEST(StormReloadEvidenceTest, SavePhaseReportsRefusedTicks) {
    const HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    ConfigureSession(session, root, jobs);
    ASSERT_TRUE(session.CreateWorld(kWorldName, kSeed, kWorldType));
    const auto result = Storm::RunSavePhase(
        session, root.path() / "storm-session", [] { return false; }, "2026-01-01T00:00:00Z");
    EXPECT_FALSE(result.passed);
    EXPECT_EQ(result.failure_reason, "tick_refused");
}

TEST(StormReloadEvidenceTest, PrimingRefusesEpochZeroAndOverflow) {
    const HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    ConfigureSession(session, root, jobs);
    ASSERT_TRUE(session.CreateWorld(kWorldName, kSeed, kWorldType));
    EXPECT_FALSE(Storm::PrimeStormEpoch(session, 0, 0, 0));
    EXPECT_FALSE(Storm::PrimeStormEpoch(session, 0, 0, ~std::uint64_t{0}));
}
