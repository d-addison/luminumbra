#pragma once

#include "RegionalCadenceWorkload.h"
#include "luminumbra_common/simulation/SimBudgetProfile.h"
#include "luminumbra_common/simulation/SimBudgetTelemetry.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Server {

// Independent diagnostic block; telemetry-v2 stage identities and units stay unchanged.
inline nlohmann::json RegionalCadenceJson(const RegionalCadenceDiagnostics& diagnostic) {
    nlohmann::json owners = nlohmann::json::array();
    for (const auto& owner : diagnostic.owners) {
        owners.push_back({{"x", owner.key.x},
                          {"z", owner.key.z},
                          {"plant_services", owner.services},
                          {"elapsed_steps", owner.elapsed_steps},
                          {"last_plant_tick", owner.last_plant_tick},
                          {"max_service_gap", owner.max_service_gap},
                          {"service_gap", owner.service_gap},
                          {"frozen_samples", owner.frozen_samples},
                          {"unadmitted_samples", owner.unadmitted_samples},
                          {"frozen_services", owner.frozen_services},
                          {"missing_samples", owner.missing_samples},
                          {"water_services", owner.water_services},
                          {"water_interior_windows", owner.water_interior_windows},
                          {"water_service_gap", owner.water_service_gap},
                          {"max_water_service_gap", owner.max_water_service_gap},
                          {"frozen_water_windows", owner.frozen_water_windows}});
    }
    return {{"tick", diagnostic.tick},
            {"observations", diagnostic.observations},
            {"owner_visits", diagnostic.owner_visits},
            {"water_window_visits", diagnostic.water_window_visits},
            {"owners", std::move(owners)},
            {"replay_cell_visits_last", diagnostic.replay_cell_visits_last},
            {"replay_cell_visits_max", diagnostic.replay_cell_visits_max},
            {"preparation_pages_last", diagnostic.preparation_pages_last},
            {"preparation_pages_max", diagnostic.preparation_pages_max},
            {"replay_remaining_steps", diagnostic.replay_remaining_steps},
            {"water_publications", diagnostic.water_publications},
            {"water_deferred_samples", diagnostic.water_deferred_samples},
            {"water_granted_windows", diagnostic.water_granted_windows},
            {"water_border_windows", diagnostic.water_border_windows},
            {"water_completed_cells", diagnostic.water_completed_cells},
            {"water_preparation_cells", diagnostic.water_preparation_cells},
            {"water_total_cells_max", diagnostic.water_total_cells_max},
            {"water_resident_visits", diagnostic.water_resident_visits},
            {"water_participant_visits", diagnostic.water_participant_visits}};
}

// Header shared by the paired artifact and the single-pass diagnostic.
inline nlohmann::json RegionalCadenceHeaderJson(const RegionalCadenceDiagnostics& first) {
    const auto anchors = first.owners.size() - 1;
    return {{"schema",
             anchors == 8 ? "luminumbra.regional_cadence.v1" : "luminumbra.regional_cadence.v2"},
            {"workload", anchors == 8 ? "eight_distant_regions_v1" : "distant_regions_v2"},
            {"anchors", anchors},
            {"participants", first.owners.size()}};
}

inline void AppendRegionalCadenceArtifact(nlohmann::json& artifact,
                                          const std::optional<RegionalCadenceDiagnostics>& first,
                                          const std::optional<RegionalCadenceDiagnostics>& replay) {
    if (!first)
        return;
    auto block = RegionalCadenceHeaderJson(*first);
    block["observations_replay_match"] = replay && *first == *replay;
    block["run"] = RegionalCadenceJson(*first);
    block["replay"] = replay ? RegionalCadenceJson(*replay) : nlohmann::json(nullptr);
    artifact["regional_cadence"] = std::move(block);
}

// One pass only: no replay block and no match flag, so nothing here can claim determinism.
inline void AppendRegionalCadencePassArtifact(nlohmann::json& artifact,
                                              const RegionalCadenceDiagnostics& run) {
    auto block = RegionalCadenceHeaderJson(run);
    block["run"] = RegionalCadenceJson(run);
    artifact["regional_cadence"] = std::move(block);
}

// Stage and work-item traces of one collector. The replay verdict is added only by the caller
// that actually holds a replay.
inline nlohmann::json SimBudgetBlockJson(const luminumbra::simulation::SimBudgetTelemetry& first) {
    using namespace luminumbra::simulation;
    const auto stages_json = [](const auto& names, const auto& traces) {
        nlohmann::json stages = nlohmann::json::array();
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto summary = SimBudgetTelemetry::Summarize(traces[i]);
            nlohmann::json work = nlohmann::json::array();
            for (const auto& sample : traces[i])
                work.push_back({{"tick", sample.tick}, {"work", sample.work}});
            stages.push_back(
                {{"name", names[i]},
                 {"samples", summary.samples},
                 {"work_total", summary.work_total},
                 {"work_trace", std::move(work)},
                 {"duration_ms",
                  summary.samples == 0 ? nlohmann::json(nullptr)
                                       : nlohmann::json{{"p50", summary.p50_ms},
                                                        {"p95", summary.p95_ms},
                                                        {"p99", summary.p99_ms},
                                                        {"maximum", summary.max_ms}}}});
        }
        return stages;
    };
    nlohmann::json block = {
        {"schema", "luminumbra.sim_budget.v2"},
        {"stages", stages_json(kSimBudgetStageNames, first.SamplesByStage())},
    };
    nlohmann::json counters = nlohmann::json::array();
    for (std::size_t i = 0; i < kSimWorkNames.size(); ++i) {
        nlohmann::json trace = nlohmann::json::array();
        for (const auto& sample : first.WorkItems()[i])
            trace.push_back({{"tick", sample.tick}, {"work", sample.work}});
        counters.push_back({{"name", kSimWorkNames[i]}, {"work_trace", std::move(trace)}});
    }
    block["work_items"] = {{"schema", "luminumbra.sim_work.v1"}, {"counters", std::move(counters)}};
    // Present only when the region system ran, so a world without it keeps its artifact bytes.
    const auto& regions = first.RegionSamples();
    if (std::any_of(regions.begin(), regions.end(), [](const auto& s) { return !s.empty(); }))
        block["region_stages"] = {{"schema", "luminumbra.sim_region_stages.v1"},
                                  {"stages", stages_json(kSimRegionStageNames, regions)}};
    return block;
}

// Additive artifact extension. Calling this with a disabled collector is byte-neutral.
inline void AppendSimBudgetArtifact(nlohmann::json& artifact,
                                    const luminumbra::simulation::SimBudgetTelemetry& first,
                                    const luminumbra::simulation::SimBudgetTelemetry& replay) {
    if (!first.Enabled())
        return;
    artifact["sim_budget"] = SimBudgetBlockJson(first);
    artifact["sim_budget"]["work_replay_match"] = replay.Enabled() && first.WorkMatches(replay);
}

// Single-pass diagnostic block: the same traces, but never a replay verdict.
inline void AppendSimBudgetPassArtifact(nlohmann::json& artifact,
                                        const luminumbra::simulation::SimBudgetTelemetry& run) {
    if (!run.Enabled())
        return;
    artifact["sim_budget"] = SimBudgetBlockJson(run);
}

// Both timed stages and deterministic work counters use inclusive per-tick limits.
inline luminumbra::simulation::BudgetVerdict
EvaluateSimBudgetProfile(const luminumbra::simulation::SimBudgetProfile& profile,
                         const luminumbra::simulation::SimBudgetTelemetry& telemetry) {
    using namespace luminumbra::simulation;
    std::vector<StageTick> ticks;
    const auto append = [&](const auto& names, const auto& traces) {
        for (std::size_t i = 0; i < names.size(); ++i) {
            const std::string name(names[i]);
            if (profile.stage_max_work.contains(name))
                for (const auto& sample : traces[i])
                    ticks.push_back({name, sample.tick, sample.work});
        }
    };
    append(kSimBudgetStageNames, telemetry.SamplesByStage());
    append(kSimRegionStageNames, telemetry.RegionSamples());
    append(kSimWorkNames, telemetry.WorkItems());
    std::vector<ResidencySample> residency;
    for (std::size_t i = 0; i < kSimResidencyNames.size(); ++i) {
        const auto& stats = telemetry.Residency()[i];
        if (stats.observed)
            residency.push_back({std::string(kSimResidencyNames[i]), stats.peak_bytes});
    }
    return EvaluateSimBudget(profile, ticks, residency);
}

// Additive enforcement block under artifact["sim_budget"]["enforcement"]. Does nothing (and
// returns a passing verdict) when the collector is disabled or AppendSimBudgetArtifact did not
// write a sim_budget block. Returns the verdict that was written.
inline luminumbra::simulation::BudgetVerdict
AppendSimBudgetEnforcement(nlohmann::json& artifact,
                           const luminumbra::simulation::SimBudgetProfile& profile,
                           std::uint64_t profile_bytes,
                           const luminumbra::simulation::SimBudgetTelemetry& first) {
    using luminumbra::simulation::BudgetViolation;
    if (!first.Enabled() || !artifact.contains("sim_budget"))
        return luminumbra::simulation::BudgetVerdict{};
    const luminumbra::simulation::BudgetVerdict verdict = EvaluateSimBudgetProfile(profile, first);
    if (!profile.residency_max_bytes.empty()) {
        auto& rows = artifact["residency"] = nlohmann::json::array();
        for (const auto& [name, limit] : profile.residency_max_bytes) {
            for (std::size_t i = 0; i < luminumbra::simulation::kSimResidencyNames.size(); ++i) {
                const auto& stats = first.Residency()[i];
                if (stats.observed && name == luminumbra::simulation::kSimResidencyNames[i])
                    rows.push_back({{"class", name},
                                    {"resident_bytes", stats.resident_bytes},
                                    {"peak_bytes", stats.peak_bytes},
                                    {"count", stats.count},
                                    {"budget_bytes", limit}});
            }
        }
    }
    nlohmann::json violations = nlohmann::json::array();
    for (const auto& violation : verdict.violations) {
        const bool is_stage = violation.kind == BudgetViolation::Kind::Stage;
        violations.push_back({{"kind", is_stage ? "stage" : "residency"},
                              {"name", violation.name},
                              {"tick", violation.tick},
                              {"observed", violation.observed},
                              {"limit", violation.limit}});
    }
    artifact["sim_budget"]["enforcement"] = {
        {"schema", "luminumbra.sim_budget_enforcement.v1"},
        {"profile_bytes", profile_bytes},
        {"no_violation", verdict.no_violation},
        {"coverage_complete", verdict.coverage_complete},
        {"violations", std::move(violations)},
        {"unevaluated", verdict.unevaluated},
    };
    return verdict;
}

} // namespace Luminumbra::Server
