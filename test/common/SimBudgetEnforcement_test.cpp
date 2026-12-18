#include "../fixtures/smoke_artifact/FixedInputs.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_server/SimBudgetArtifact.h"
#include "luminumbra_server/modes/SmokeArtifact.h"
#include <fstream>

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>

namespace {
using namespace luminumbra::simulation;
using namespace Luminumbra::Server;

TEST(SimBudgetEnforcement, PerTickCapsIncludeRegionAndStreamingWork) {
    const auto parsed = ParseSimBudgetProfile(
        R"({"schema":"luminumbra.sim_budget_profile.v1","stages":{"active_region_records":4,)"
        R"("active_region_due":2,"streaming_generation":8,"streaming_meshing":3}})");
    ASSERT_EQ(parsed.error, ProfileError::None);
    SimBudgetTelemetry telemetry;
    telemetry.SetEnabled(true);
    telemetry.RecordWork(SimWork::ActiveRegionRecords, 1, 4);
    telemetry.RecordWork(SimWork::ActiveRegionDue, 1, 2);
    telemetry.RecordWork(SimWork::StreamingGeneration, 1, 8);
    telemetry.RecordWork(SimWork::StreamingMeshing, 1, 3);
    const auto exact = EvaluateSimBudgetProfile(parsed.profile, telemetry);
    EXPECT_TRUE(exact.coverage_complete);
    EXPECT_TRUE(exact.no_violation);

    telemetry.RecordWork(SimWork::ActiveRegionDue, 2, 3);
    telemetry.RecordWork(SimWork::StreamingMeshing, 2, 4);
    const auto over = EvaluateSimBudgetProfile(parsed.profile, telemetry);
    EXPECT_FALSE(over.no_violation);
    ASSERT_EQ(over.violations.size(), 2u);
    EXPECT_EQ(over.violations[0].name, "active_region_due");
    EXPECT_EQ(over.violations[1].name, "streaming_meshing");
    EXPECT_EQ(over.violations[1].tick, 2u);
}

TEST(SimBudgetEnforcement, RepeatedWorkCannotHideAnOverrun) {
    SimBudgetTelemetry telemetry;
    telemetry.SetEnabled(true);
    telemetry.RecordWork(SimWork::WaterCells, 3, 4);
    telemetry.RecordWork(SimWork::WaterCells, 3, 3);
    telemetry.Record(SimBudgetStage::Plants, 3, std::numeric_limits<std::uint64_t>::max(), 0);
    telemetry.Record(SimBudgetStage::Plants, 3, 1, 0);
    SimBudgetProfile profile;
    profile.stage_max_work = {{"water_cells", 6}, {"plants", 10}};
    const auto verdict = EvaluateSimBudgetProfile(profile, telemetry);
    ASSERT_EQ(verdict.violations.size(), 2u);
    EXPECT_EQ(verdict.violations[0].observed, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(verdict.violations[1].observed, 7u);
}

TEST(SimBudgetEnforcement, UnsupportedClassCannotQualifySmoke) {
    const Luminumbra::TestSupport::ScopedTempFile output("incomplete_profile_", ".json");
    ServerCliOptions options;
    SmokeRunResult first, replay;
    FixedSmokeInputs(0, options, first, replay);
    options.artifact_path = output.Path().string();
    options.sim_budget = true;
    options.sim_budget_profile.emplace().residency_max_bytes["unobserved"] = 100;
    first.sim_budget.SetEnabled(true);
    replay.sim_budget.SetEnabled(true);
    EXPECT_EQ(WriteSmokeArtifact(options, first, replay), 1);
    std::ifstream file(output.Path());
    const auto artifact = nlohmann::json::parse(file);
    EXPECT_FALSE(artifact.at("passed").get<bool>());
    EXPECT_FALSE(artifact.at("sim_budget").at("enforcement").at("coverage_complete").get<bool>());
}

TEST(SimBudgetEnforcement, SmokeUsesPeaksAndRejectsMismatchedReplay) {
    const Luminumbra::TestSupport::ScopedTempFile output("residency_profile_", ".json");
    ServerCliOptions options;
    SmokeRunResult first, replay;
    FixedSmokeInputs(0, options, first, replay);
    options.artifact_path = output.Path().string();
    options.sim_budget = true;
    auto& caps = options.sim_budget_profile.emplace().residency_max_bytes;
    caps["streamed_mesh"] = 80;
    for (auto* run : {&first, &replay}) {
        run->sim_budget.SetEnabled(true);
        run->sim_budget.RecordResidency(SimResidency::StreamedMesh, 80, 2);
        run->sim_budget.RecordResidency(SimResidency::StreamedMesh, 16, 1);
    }
    EXPECT_EQ(WriteSmokeArtifact(options, first, replay), 0);
    caps["streamed_mesh"] = 79;
    EXPECT_EQ(WriteSmokeArtifact(options, first, replay), 1);
    {
        std::ifstream file(output.Path());
        const auto artifact = nlohmann::json::parse(file);
        const auto& row = artifact.at("residency").at(0);
        EXPECT_EQ(row.at("class"), "streamed_mesh");
        EXPECT_EQ(row.at("count"), 1u);
        EXPECT_EQ(row.at("resident_bytes"), 16u);
        EXPECT_EQ(row.at("peak_bytes"), 80u);
        EXPECT_EQ(row.at("budget_bytes"), 79u);
        EXPECT_EQ(artifact.at("sim_budget").at("enforcement").at("violations").at(0).at("observed"),
                  80u);
    }
    caps["streamed_mesh"] = 80;
    replay.sim_budget.RecordResidency(SimResidency::StreamedMesh, 81, 2);
    replay.sim_budget.RecordResidency(SimResidency::StreamedMesh, 16, 1);
    EXPECT_EQ(WriteSmokeArtifact(options, first, replay), 1);
}

TEST(SimBudgetEnforcement, DisabledOrClearedCollectorCannotInventZeroByteSamples) {
    SimBudgetTelemetry telemetry;
    SimBudgetProfile profile;
    profile.residency_max_bytes["streamed_sdf"] = 0;
    telemetry.RecordResidency(SimResidency::StreamedSdf, 42, 1);
    EXPECT_FALSE(telemetry.Residency().front().observed);
    telemetry.SetEnabled(true);
    telemetry.RecordResidency(SimResidency::StreamedSdf, 0, 1);
    EXPECT_TRUE(EvaluateSimBudgetProfile(profile, telemetry).coverage_complete);
    telemetry.Clear();
    EXPECT_FALSE(EvaluateSimBudgetProfile(profile, telemetry).coverage_complete);
}
} // namespace
