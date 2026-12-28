#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "entt/entity/fwd.hpp"
#include "luminumbra/core/Types.h"
#include "luminumbra_client/app/RenderBenchmarkReport.h"
#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/FarVolumeResidency.h"
#include "luminumbra_client/rendering/FarWorldBudgetDisplay.h"
#include "luminumbra_client/rendering/FarWorldDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldHandoffDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldSelection.h"
#include "luminumbra_client/rendering/FarWorldWaterMesh.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "world/FarHorizon.h"
#include "world/FarVolume.h"
#include "world/FarVolumeRuntime.h"
#include "world/FarWantedSet.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <ios>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::World;
static_assert(std::is_trivially_copyable_v<FarWorldDiagnosticSnapshot>);
static_assert(std::is_trivially_copyable_v<FarWorldBudgetDisplay>);

TEST(FarWorldDiagnostics, BindingReportRoundTripsExactContract) {
    using Luminumbra::Client::Measurement::add_far_ladder_binding;
    const auto check = [&](const FarLadderBindingReport& binding, const nlohmann::json& expected) {
        nlohmann::json report;
        add_far_ladder_binding(report, binding, true);
        const auto parsed = nlohmann::json::parse(report.dump());
        EXPECT_EQ(parsed["far_world"]["diagnostics_binding"], expected);
    };
    check({},
          {{"enabled", false},
           {"attempted", false},
           {"attached", false},
           {"refused", false},
           {"refusal", "None"},
           {"error", ""},
           {"epoch", 0}});
    for (const auto reason : {FarWorldRefusal::ImmutableAuthorityUnavailable,
                              FarWorldRefusal::MissingLimits,
                              FarWorldRefusal::InvalidCavePolicy,
                              FarWorldRefusal::HostAttachFailed}) {
        FarLadderBindingReport binding;
        binding.enabled = binding.attempted = true;
        binding.epoch = std::numeric_limits<std::uint64_t>::max();
        binding.Refuse(reason, "Source capture membership exceeds its limit.");
        check(binding,
              {{"enabled", true},
               {"attempted", true},
               {"attached", false},
               {"refused", true},
               {"refusal", FarWorldRefusalName(reason)},
               {"error", "Source capture membership exceeds its limit."},
               {"epoch", binding.epoch}});
    }
    FarLadderBindingReport attached;
    attached.enabled = attached.attempted = attached.attached = true;
    attached.epoch = 7;
    check(attached,
          {{"enabled", true},
           {"attempted", true},
           {"attached", true},
           {"refused", false},
           {"refusal", "None"},
           {"error", ""},
           {"epoch", 7}});
    nlohmann::json production;
    add_far_ladder_binding(production, attached, false);
    EXPECT_EQ(production["far_world"]["diagnostics_binding"]["enabled"], false);
    EXPECT_EQ(production["far_world"]["session_binding"]["attached"], true);
    EXPECT_EQ(production["far_world"]["session_binding"]["epoch"], 7);
    attached.Refuse(FarWorldRefusal::MissingLimits, std::string(300, 'x'));
    EXPECT_EQ(attached.error, std::string(255, 'x'));
    EXPECT_FALSE(attached.attached);
    attached.Refuse(FarWorldRefusal::MissingLimits, std::string(254, 'x') + "\xc3\xa9");
    EXPECT_EQ(attached.error, std::string(254, 'x'));
    nlohmann::json truncated;
    add_far_ladder_binding(truncated, attached, true);
    EXPECT_EQ(nlohmann::json::parse(truncated.dump())["far_world"]["diagnostics_binding"]["error"],
              std::string(254, 'x'));
}

TEST(FarWorldDiagnostics, RefusedBindingNeverReportsNoneAsItsReason) {
    using Luminumbra::Client::Measurement::add_far_ladder_binding;
    FarLadderBindingReport binding;
    binding.enabled = binding.attempted = binding.attached = true;
    binding.Refuse(FarWorldRefusal::None, "Host reported nothing.");
    EXPECT_TRUE(binding.refused);
    EXPECT_FALSE(binding.attached);
    EXPECT_EQ(binding.refusal, FarWorldRefusal::HostAttachFailed);
    nlohmann::json report;
    add_far_ladder_binding(report, binding, true);
    const auto& block = report["far_world"]["diagnostics_binding"];
    EXPECT_TRUE(block["refused"].get<bool>());
    EXPECT_NE(block["refusal"], "None");
    EXPECT_EQ(block["refusal"], "HostAttachFailed");
    EXPECT_STREQ(FarWorldRefusalName(FarWorldRefusal::HostAttachFailed), "HostAttachFailed");
}

TEST(FarWorldDiagnostics, HostAttachFailureAfterSuccessfulConfigureIsARefusedBinding) {
    int attach_calls = 0;
    const auto host_result = [&](bool attached) {
        return [&attach_calls, attached] {
            ++attach_calls;
            return attached;
        };
    };
    FarLadderBindingReport binding;
    binding.enabled = binding.attempted = true;
    const auto refusal = FarLadderBindingRefusal(FarWorldRefusal::None, host_result(false));
    EXPECT_EQ(attach_calls, 1);
    ASSERT_EQ(refusal, FarWorldRefusal::HostAttachFailed);
    binding.Refuse(refusal, "Host could not attach.");
    EXPECT_TRUE(binding.refused);
    EXPECT_FALSE(binding.attached);
    EXPECT_EQ(binding.refusal, FarWorldRefusal::HostAttachFailed);
    EXPECT_EQ(binding.error, "Host could not attach.");
    for (const auto purpose : {FarWorldPurpose::World, FarWorldPurpose::Preview}) {
        const auto selected = binding.Resolve(SelectFarWorld(
            FarWorldMode::Ladder, purpose, FarWorldRefusal::ImmutableAuthorityUnavailable));
        EXPECT_EQ(selected.effective, FarWorldMode::Legacy);
        EXPECT_EQ(selected.refusal,
                  purpose == FarWorldPurpose::World ? FarWorldRefusal::HostAttachFailed
                                                    : FarWorldRefusal::PreviewOverride);
    }

    attach_calls = 0;
    EXPECT_EQ(FarLadderBindingRefusal(FarWorldRefusal::None, host_result(true)),
              FarWorldRefusal::None);
    EXPECT_EQ(attach_calls, 1);
    // A Configure refusal wins and the host is never asked.
    attach_calls = 0;
    EXPECT_EQ(FarLadderBindingRefusal(FarWorldRefusal::MissingLimits, host_result(false)),
              FarWorldRefusal::MissingLimits);
    EXPECT_EQ(attach_calls, 0);
}

TEST(FarWorldBudgetDisplay, ProjectsEveryTierWithoutChangingCounters) {
    auto snapshot = std::make_unique<FarWorldDiagnosticSnapshot>();
    snapshot->captured = snapshot->advanced = true;
    snapshot->selection.effective = FarWorldMode::Ladder;
    for (std::size_t i = 0; i < snapshot->tiers.size(); ++i) {
        const auto count = i * 100;
        const auto bytes = static_cast<std::uint64_t>(i) * 1000;
        snapshot->tiers[i] = {.resident = {.wanted = count + 1,
                                           .pending = count + 2,
                                           .building = count + 3,
                                           .ready = count + 4,
                                           .settled = count + 5,
                                           .request_rejected = count + 6,
                                           .budget_evicted = count + 7,
                                           .uploaded_pairs = count + 8,
                                           .empty_pairs = count + 9,
                                           .covering = count + 10,
                                           .ready_cpu_bytes = bytes + 11,
                                           .retained_gpu_bytes = bytes + 12,
                                           // Deliberate sample skew: total must not be recomputed.
                                           .memory = {.limit = bytes + 1000,
                                                      .bytes_cpu = bytes + 20,
                                                      .bytes_gpu = bytes + 30,
                                                      .bytes_total = bytes + 99,
                                                      .peak_total = bytes + 120,
                                                      .admission_refusals = bytes + 4},
                                           .water_known_dry_tiles = count + 13,
                                           .water_wet_tiles = count + 14,
                                           .retained_water_indices = bytes + 15,
                                           .submitted_water_indices = bytes + 16},
                              .evicted_range = bytes + 17,
                              .evicted_budget = bytes + 18,
                              .stale_rebuilds = bytes + 19,
                              .draws = count + 20,
                              .indices = count + 21,
                              .draw_refusals = count + 22};
        snapshot->upload.tiers[i] = {.dispatched = count + 7,
                                     .completed = count + 5,
                                     .uploaded = count + 2,
                                     .rejected = count + 3,
                                     .evicted = count + 1,
                                     .build_attempts = count + 11,
                                     .upload_attempts = count + 4,
                                     .upload_bytes = bytes + 900,
                                     .successful_upload_bytes = bytes + 800};
    }
    // Values near the integer limit must also survive without summing samples.
    auto& memory = snapshot->tiers.back().resident.memory;
    memory.limit = memory.peak_total = std::numeric_limits<std::uint64_t>::max();
    memory.bytes_cpu = memory.limit - 1;
    memory.bytes_gpu = memory.limit - 2;
    memory.bytes_total = memory.limit - 3;
    const auto expected_work = snapshot->upload.tiers;
    const auto work_counters = [](const FarVolumeTierWork& work) {
        return std::tie(work.dispatched,
                        work.completed,
                        work.uploaded,
                        work.rejected,
                        work.evicted,
                        work.build_attempts,
                        work.upload_attempts,
                        work.upload_bytes,
                        work.successful_upload_bytes);
    };
    auto projected = std::make_unique<FarWorldDiagnosticSnapshot>();
    for (const auto authority : {FarWorldAuthorityKind::Fixture, FarWorldAuthorityKind::Session}) {
        snapshot->authority_kind = authority;
        for (const bool complete : {false, true}) {
            snapshot->complete = complete;
            const auto before = FarWorldDiagnosticJson(*snapshot);
            for (int observation = 0; observation < 2; ++observation) {
                const auto display = ProjectFarWorldBudgetDisplay(*snapshot);
                EXPECT_EQ(display.size(), kFarTierCount);
                for (std::size_t i = 0; i < display.size(); ++i) {
                    SCOPED_TRACE(i);
                    ASSERT_TRUE(display[i].diagnostic);
                    ASSERT_TRUE(display[i].work);
                    projected->tiers[i] = *display[i].diagnostic;
                    EXPECT_EQ(work_counters(*display[i].work), work_counters(expected_work[i]));
                    EXPECT_EQ(work_counters(snapshot->upload.tiers[i]),
                              work_counters(expected_work[i]));
                }
                EXPECT_EQ(FarWorldDiagnosticJson(*projected)["tiers"], before["tiers"]);
                EXPECT_EQ(FarWorldDiagnosticJson(*snapshot), before);
            }
        }
    }
}

TEST(FarWorldBudgetDisplay, UnavailableSnapshotDoesNotDisplayMeasuredZero) {
    auto snapshot = std::make_unique<FarWorldDiagnosticSnapshot>();
    for (const bool captured : {false, true}) {
        snapshot->captured = captured;
        for (const auto& row : ProjectFarWorldBudgetDisplay(*snapshot)) {
            EXPECT_FALSE(row.diagnostic);
            EXPECT_FALSE(row.work);
        }
    }
    // Nonzero stale values cannot turn an uncaptured snapshot into a sample.
    snapshot->captured = false;
    snapshot->advanced = true;
    snapshot->selection.effective = FarWorldMode::Ladder;
    for (auto& tier : snapshot->tiers) {
        tier.resident.memory.limit = 128;
        tier.resident.memory.bytes_total = 64;
    }
    snapshot->upload.tiers.back().build_attempts = 42;
    for (const auto& row : ProjectFarWorldBudgetDisplay(*snapshot)) {
        EXPECT_FALSE(row.diagnostic);
        EXPECT_FALSE(row.work);
    }
    snapshot->captured = true;
    // A valid empty pool, including an unlimited one, really measures zero.
    snapshot->tiers.front().resident.memory.bytes_total = 0;
    snapshot->tiers.front().resident.memory.limit = std::numeric_limits<std::uint64_t>::max();
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        snapshot->selection.effective = mode;
        for (const bool advanced : {false, true}) {
            snapshot->advanced = advanced;
            const auto display = ProjectFarWorldBudgetDisplay(*snapshot);
            for (const auto& row : display) {
                ASSERT_TRUE(row.diagnostic);
                EXPECT_EQ(row.work.has_value(), advanced && mode == FarWorldMode::Ladder);
            }
            ASSERT_TRUE(display.front().diagnostic);
            EXPECT_EQ(display.front().diagnostic->resident.memory.bytes_total, 0u);
            if (advanced && mode == FarWorldMode::Ladder) {
                ASSERT_TRUE(display.front().work);
                EXPECT_EQ(display.front().work->build_attempts, 0u);
                ASSERT_TRUE(display.back().work);
                EXPECT_EQ(display.back().work->build_attempts, 42u);
            }
        }
    }
    // One unavailable tier must not hide other measured tiers or expose stale work.
    snapshot->tiers.back().resident.memory.limit = 0;
    const auto partial = ProjectFarWorldBudgetDisplay(*snapshot);
    EXPECT_FALSE(partial.back().diagnostic);
    EXPECT_FALSE(partial.back().work);
    ASSERT_TRUE(partial.front().diagnostic);
    ASSERT_TRUE(partial.front().work);
}

void FillSessionManifest(FarWorldHandoffDiagnosticSnapshot& input) {
    input.captured = true;
    input.frame = 23;
    input.state.world_epoch = 12;
    input.state.committed_generation = input.state.serving_committed_generation = 9;
    input.state.serving_serial = input.state.target_serial = 7;
    input.tile_count = 2;
    for (std::size_t i = 0; i < input.tile_count; ++i) {
        auto& slot = input.tiles[i];
        slot.key = {5, -2 + static_cast<std::int64_t>(i), 3};
        auto& value = slot.observation;
        auto& target = value.target.emplace();
        target.identity = {12, 42 + i, 0, slot.key, 7, 1};
        ASSERT_TRUE(ToFarVolumeTileKey(slot.key, target.intent.key));
        target.intent.extra_span = FarVolumeCoverageSpan{-512, 128};
        value.target_built = {target.intent.key, {-512, 256}, 42 + i};
        value.target_coverage = {FarTileState::Empty, true, true};
        value.target_eligibility = FarVolumeEligibility::Settled;
        value.target_water_complete = value.target_water_known_dry = true;
    }
}

void ProjectSessionManifest(const FarWorldHandoffDiagnosticSnapshot& input,
                            FarWorldDiagnosticSnapshot& output,
                            FarVolumeNumericProfile numeric = FarVolumeNumericProfile::RawFloat) {
    output.Reset();
    output.captured = output.advanced = true;
    output.frame = input.frame;
    output.world_epoch = input.state.world_epoch;
    output.selection = {
        FarWorldMode::Ladder, FarWorldMode::Ladder, FarWorldRefusal::None, true, true};
    ProjectFarWorldSessionDiagnostic(input, numeric, output);
}

TEST(FarWorldDiagnostics, SessionBenchmarkPreservesPublicationMetadata) {
    using namespace Luminumbra::Client::Measurement;
    auto input = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    auto output = std::make_unique<FarWorldDiagnosticSnapshot>();
    FillSessionManifest(*input);
    ProjectSessionManifest(*input, *output);
    ASSERT_TRUE(FarWorldReportState(*output).coverage_settled);
    EXPECT_EQ(FarWorldDiagnosticJson(*output).at("coverage_settled"), true);
    ASSERT_NE(output->manifest_fingerprint, 0u);
    output->source_failure.source = FarWorldAuthorityProducer::Error::SourceReadExpired;
    EXPECT_FALSE(FarWorldReportState(*output).coverage_settled);
    output->source_failure = {};
    output->source_failure.capture = FarFrozenCaptureError::DeadlineExceeded;
    EXPECT_FALSE(FarWorldReportState(*output).coverage_settled);
    output->source_failure = {};
    --output->serving_committed_generation;
    EXPECT_FALSE(FarWorldReportState(*output).coverage_settled);
    EXPECT_EQ(FarWorldDiagnosticJson(*output).at("coverage_settled"), false);
    // An older serving cohort remains observable but cannot qualify as current.
    input->state.serving_serial = 6;
    input->state.serving_committed_generation = 8;
    ProjectSessionManifest(*input, *output);
    output->source_failure = {FarWorldAuthorityProducer::Error::SourceReadExpired,
                              FarFrozenCaptureError::DeadlineExceeded};
    output->refresh_work = FarWorldRefreshWork{11, 12, 13, 14, 15, 16, 1.25, 17};
    const auto diagnostic_work = FarWorldDiagnosticJson(*output)["refresh_work"];
    EXPECT_FALSE(FarWorldReportState(*output).coverage_settled);
    SampleRing ring(2);
    capture_far_world_authority(ring.append(23).far_world, *output, false);
    ring.at(23).far_render.session_ms = 4.5;
    output->refresh_work.reset();
    capture_far_world_authority(ring.append(24).far_world, *output, false);
    nlohmann::json report;
    add_far_world_reporting(report, ring);
    add_distributions(report, ring);
    const auto parsed = nlohmann::json::parse(report.dump());
    EXPECT_EQ(parsed.at("frame_samples").at(0).at("cpu_far_session_ms"), 4.5);
    EXPECT_EQ(parsed.at("frame_samples").at(1).at("cpu_far_session_ms"), 0.0);
    const auto& row = parsed["far_world"]["frames"][0];
    EXPECT_EQ(row["authority_kind"], "session");
    EXPECT_EQ(row["content_identity"], "0");
    EXPECT_EQ(row["manifest_fingerprint"], std::to_string(output->manifest_fingerprint));
    EXPECT_EQ(row["world_epoch"], 12);
    EXPECT_EQ(row["committed_generation"], 9);
    EXPECT_EQ(row["serving_committed_generation"], 8);
    EXPECT_EQ(row["serving_serial"], 6);
    EXPECT_EQ(row["target_serial"], 7);
    EXPECT_EQ(row["latest_target_ready"], true);
    EXPECT_EQ(row["source_error"], static_cast<int>(output->source_failure.source));
    EXPECT_EQ(row["capture_error"], static_cast<int>(output->source_failure.capture));
    EXPECT_EQ(row["refresh_work"], diagnostic_work);
    EXPECT_EQ(row["refresh_work"],
              (nlohmann::json{{"source_read_bytes", 11},
                              {"source_copied_bytes", 12},
                              {"source_decode_work", 13},
                              {"capture_work", 14},
                              {"admission_work", 15},
                              {"admission_records", 17},
                              {"admission_height_observations", 16},
                              {"source_ms", 1.25}}));
    EXPECT_TRUE(parsed["far_world"]["frames"][1]["refresh_work"].is_null());
    const auto diagnostic = FarWorldDiagnosticJson(*output);
    EXPECT_EQ(diagnostic["manifest_fingerprint"], output->manifest_fingerprint);
    EXPECT_EQ(diagnostic["committed_generation"], 9);
    EXPECT_EQ(diagnostic["serving_committed_generation"], 8);
    FillSessionManifest(*input);
    ProjectSessionManifest(*input, *output);
    auto& pending = ring.at(24).far_world;
    pending.coverage_settled = true;
    capture_far_world_authority(pending, *output, true);
    EXPECT_FALSE(pending.latest_target_ready);
    EXPECT_FALSE(pending.coverage_settled);
    output->authority_kind = FarWorldAuthorityKind::Fixture;
    output->content_identity = 42;
    pending.coverage_settled = true;
    capture_far_world_authority(pending, *output, true);
    EXPECT_TRUE(pending.coverage_settled);
    EXPECT_EQ(pending.content_identity, 42u);
}

TEST(FarWorldDiagnostics, SessionBenchmarkProjectsSameFrameWorkAndReadiness) {
    using namespace Luminumbra::Client::Measurement;
    auto input = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    auto output = std::make_unique<FarWorldDiagnosticSnapshot>();
    FillSessionManifest(*input);
    input->upload.tiers.back().dispatched = 2;
    input->upload.tiers.back().completed = 1;
    input->upload.tiers.back().rejected = 1;
    input->upload.horizon_refused = true;
    input->tiles[0].observation.target_water_known_dry = false;
    ProjectSessionManifest(*input, *output);
    const auto observed = ProjectFarBudget(*output);
    EXPECT_EQ(observed.tiers.back().work.dispatched, 2u);
    EXPECT_EQ(observed.tiers.back().work.completed, 1u);
    EXPECT_FALSE(FarWorldReportState(*output).coverage_settled);
    SampleRing ring(1);
    capture_far_world_authority(ring.append(input->frame).far_world, *output, false);
    nlohmann::json report;
    add_far_world_reporting(report, ring);
    const auto& row = report.at("far_world").at("frames").at(0);
    EXPECT_EQ(row.at("captured"), true);
    EXPECT_EQ(row.at("complete"), true);
    EXPECT_EQ(row.at("advancement_occurred"), true);
    EXPECT_EQ(row.at("ladder_water_available"), true);
    EXPECT_EQ(row.at("frame_upload").at("horizon_refused"), true);
    const auto& tier = row.at("tiers").at(4);
    EXPECT_EQ(tier.at("water_known_dry_tiles"), 1);
    EXPECT_EQ(tier.at("water_wet_tiles"), 1);
    EXPECT_EQ(tier.at("request_rejected"), 0);
    EXPECT_EQ(tier.at("budget_evicted"), 0);
    EXPECT_EQ(tier.at("dispatched"), 2);
    EXPECT_EQ(tier.at("completed"), 1);
    EXPECT_EQ(tier.at("rejected"), 1);
    EXPECT_EQ(tier.at("stuck_building"), 0);
    EXPECT_EQ(tier.at("oldest_building_age_frames"), 0);
    ++output->frame;
    ProjectFarWorldSessionDiagnostic(*input, output->numeric, *output);
    EXPECT_FALSE(output->advanced);
    EXPECT_EQ(output->upload.tiers.back().dispatched, 0u);
    EXPECT_FALSE(output->upload.horizon_refused);
}

TEST(FarWorldDiagnostics, SessionManifestIdentityIsOrderIndependent) {
    auto input = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    auto output = std::make_unique<FarWorldDiagnosticSnapshot>();
    FillSessionManifest(*input);
    ProjectSessionManifest(*input, *output);
    const auto fingerprint = output->manifest_fingerprint;
    ASSERT_NE(fingerprint, 0u);
    EXPECT_EQ(output->content_identity, 0u);
    EXPECT_EQ(output->tiles[0].accepted_content_identity, 42u);
    EXPECT_EQ(output->tiles[1].accepted_content_identity, 43u);
    std::swap(input->tiles[0], input->tiles[1]);
    ProjectSessionManifest(*input, *output);
    EXPECT_EQ(output->manifest_fingerprint, fingerprint);
    // Every admitted identity, requested/resolved span and policy participates.
    for (int control = 0; control < 14; ++control) {
        FillSessionManifest(*input);
        auto& value = input->tiles[0].observation;
        ASSERT_TRUE(value.target);
        if (!value.target) {
            return;
        }
        auto& target = *value.target;
        switch (control) {
            case 0:
                ++target.identity.content_hash;
                break;
            case 1:
                ++target.identity.span_generation;
                break;
            case 2:
                ++target.identity.bake_generation;
                break;
            case 3:
                ++target.identity.world_epoch;
                break;
            case 4:
                ++target.identity.key.tx;
                break;
            case 5:
                ++target.identity.key.tz;
                break;
            case 6:
                ++target.identity.cave_policy;
                break;
            case 7:
                target.intent.extra_span = FarVolumeCoverageSpan{-768, 128};
                break;
            case 8:
                target.intent.extra_span.reset();
                break;
            case 9:
                value.target_built.span.min_y -= 256;
                break;
            case 10:
                value.target_built.span.max_y += 256;
                break;
            case 11:
                ++value.target_built.field_identity;
                break;
            case 12:
                ++input->state.committed_generation;
                break;
            case 13:
                ++input->state.target_serial;
                break;
        }
        ProjectSessionManifest(*input, *output);
        EXPECT_NE(output->manifest_fingerprint, fingerprint) << control;
    }
    FillSessionManifest(*input);
    ProjectSessionManifest(*input, *output, FarVolumeNumericProfile::LegacySigned16);
    EXPECT_NE(output->manifest_fingerprint, fingerprint);
    FillSessionManifest(*input);
    auto& signed_zero = input->tiles[0].observation.target;
    ASSERT_TRUE(signed_zero);
    if (!signed_zero) {
        return;
    }
    auto& signed_zero_intent = signed_zero->intent;
    signed_zero_intent.extra_span = FarVolumeCoverageSpan{0.0f, 128};
    ProjectSessionManifest(*input, *output);
    const auto zero_fingerprint = output->manifest_fingerprint;
    signed_zero_intent.extra_span = FarVolumeCoverageSpan{-0.0f, 128};
    ProjectSessionManifest(*input, *output);
    EXPECT_EQ(output->manifest_fingerprint, zero_fingerprint);
}

TEST(FarWorldDiagnostics, SessionManifestRefusesUnavailableAndIncompleteEvidence) {
    auto input = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    auto output = std::make_unique<FarWorldDiagnosticSnapshot>();
    for (int control = 0; control < 13; ++control) {
        input->Reset();
        FillSessionManifest(*input);
        switch (control) {
            case 0:
                input->tile_count = 0;
                break;
            case 1:
                input->tile_count = input->tiles.size() + 1;
                break;
            case 2:
                input->complete = false;
                break;
            case 3:
                input->captured = false;
                break;
            case 4:
                input->state.target_serial = 0;
                break;
            case 5:
                input->tiles[0].observation.target_water_complete = false;
                break;
            case 6:
                input->tiles[0].observation.target_coverage.current = false;
                break;
            case 7:
                input->tiles[0].observation.target.reset();
                input->tiles[1].observation.target.reset();
                break;
            case 8:
                input->tiles[0].observation.target_built.span = {};
                break;
            case 9:
                input->draw_count = input->draws.size() + 1;
                break;
            case 10: {
                auto& target = input->tiles[0].observation.target;
                ASSERT_TRUE(target);
                if (!target) {
                    return;
                }
                target->identity.content_hash = 0;
                break;
            }
            case 11: {
                auto& target = input->tiles[0].observation.target;
                ASSERT_TRUE(target);
                if (!target) {
                    return;
                }
                target->intent.extra_span =
                    FarVolumeCoverageSpan{std::numeric_limits<float>::quiet_NaN(), 128};
                break;
            }
            case 12:
                input->tiles[0].observation.target_coverage.span_ok = false;
                break;
        }
        ProjectSessionManifest(*input, *output);
        EXPECT_EQ(output->manifest_fingerprint, 0u) << control;
    }
}

TEST(RenderBenchmarkOverrides, WorkloadAssignmentsDoNotConsumeSuccessorsOrHideOverrides) {
    for (const char* option : {"--render-benchmark",
                               "--render-benchmark-schema",
                               "--render-benchmark-frames",
                               "--render-benchmark-warmup",
                               "--render-benchmark-screenshot",
                               "--capture-size",
                               "--load-world",
                               "--perf-profile",
                               "--traversal",
                               "--runtime-root",
                               "--save-root",
                               "--declare-render-overrides",
                               "--world-preset",
                               "--cam-pos",
                               "--cam-yaw",
                               "--cam-pitch",
                               "--window-mode"}) {
        for (const bool assigned : {false, true}) {
            for (const std::string value : {"4", "0", "", "a=b"}) {
                SCOPED_TRACE(::testing::Message()
                             << option << " value: " << value << " assigned: " << assigned);
                std::vector<std::string> arguments{"client", option};
                if (assigned)
                    arguments.back() += "=" + value;
                else
                    arguments.push_back(value);
                arguments.insert(arguments.end(),
                                 {"successor",
                                  "--render-scale=0.5",
                                  "tail",
                                  "--systems-config",
                                  "systems.json"});
                std::vector<char*> argv;
                argv.reserve(arguments.size());
                for (auto& argument : arguments)
                    argv.push_back(argument.data());
                const auto active = Luminumbra::Client::Measurement::render_overrides(
                    static_cast<int>(argv.size()), argv.data());
                nlohmann::json cli = nlohmann::json::object();
                for (const auto& item : active.items())
                    if (item.key().rfind("cli:", 0) == 0)
                        cli[item.key()] = item.value();
                const nlohmann::json expected{{"cli:successor", "true"},
                                              {"cli:--render-scale", "0.5"},
                                              {"cli:tail", "true"},
                                              {"cli:--systems-config", "systems.json"}};
                EXPECT_EQ(cli, expected);
            }
        }
        // A missing workload value must leave the next option visible, and a
        // terminal workload option must not read beyond argv.
        for (const bool terminal : {false, true}) {
            SCOPED_TRACE(::testing::Message() << option << " terminal: " << terminal);
            std::vector<std::string> arguments{"client", option};
            if (!terminal)
                arguments.push_back("--render-scale=0");
            std::vector<char*> argv;
            argv.reserve(arguments.size());
            for (auto& argument : arguments)
                argv.push_back(argument.data());
            const auto active = Luminumbra::Client::Measurement::render_overrides(
                static_cast<int>(argv.size()), argv.data());
            EXPECT_FALSE(active.contains(std::string("cli:") + option));
            if (!terminal) {
                EXPECT_EQ(active.at("cli:--render-scale"), "0");
            }
        }
    }
}

TEST(RenderBenchmarkOverrides, OverrideSyntaxPreservesValuesAndSuccessors) {
    for (const bool assigned : {false, true}) {
        for (const std::string value : {"0.5", "0", "", "a=b"}) {
            SCOPED_TRACE(::testing::Message() << "value: " << value << " assigned: " << assigned);
            std::vector<std::string> arguments{"client", "--render-scale"};
            if (assigned)
                arguments.back() += "=" + value;
            else
                arguments.push_back(value);
            arguments.insert(
                arguments.end(),
                {"tail", "--systems-config=systems.json", "--no-audio=false", "--terminal"});
            std::vector<char*> argv;
            argv.reserve(arguments.size());
            for (auto& argument : arguments)
                argv.push_back(argument.data());
            const auto active = Luminumbra::Client::Measurement::render_overrides(
                static_cast<int>(argv.size()), argv.data());
            nlohmann::json cli = nlohmann::json::object();
            for (const auto& item : active.items())
                if (item.key().rfind("cli:", 0) == 0)
                    cli[item.key()] = item.value();
            const nlohmann::json expected{{"cli:--render-scale", value},
                                          {"cli:tail", "true"},
                                          {"cli:--systems-config", "systems.json"},
                                          {"cli:--no-audio", "false"},
                                          {"cli:--terminal", "true"}};
            EXPECT_EQ(cli, expected);
        }
    }
}

class IncompleteBenchmarkBuffer : public std::streambuf {
    bool fail_flush_;

public:
    explicit IncompleteBenchmarkBuffer(bool fail_flush)
        : fail_flush_(fail_flush) {}
    std::streamsize xsputn(const char*, std::streamsize count) override {
        return fail_flush_ ? count : count - 1;
    }
    int sync() override {
        return fail_flush_ ? -1 : 0;
    }
};

TEST(RenderBenchmarkOutput, BothSchemasRejectPartialWritesAndFlushFailures) {
    using Luminumbra::Client::Measurement::write_render_benchmark;
    for (const char* schema : {"luminumbra.render_benchmark.v2",
                               "luminumbra.render_benchmark.v3",
                               "luminumbra.render_benchmark.v4"}) {
        const nlohmann::json report{{"schema", schema}, {"frames", 4}};
        std::ostringstream complete;
        EXPECT_TRUE(write_render_benchmark(complete, report));
        EXPECT_EQ(nlohmann::json::parse(complete.str()), report);
        for (const bool fail_flush : {false, true}) {
            IncompleteBenchmarkBuffer buffer(fail_flush);
            std::ostream incomplete(&buffer);
            EXPECT_FALSE(write_render_benchmark(incomplete, report));
        }
    }
}

TEST(RenderBenchmarkOutput, BothSchemasCheckFileOpenAndDirectoryCreation) {
    using Luminumbra::Client::Measurement::write_render_benchmark;
    const auto directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("render-report-");
    for (const char* schema : {"luminumbra.render_benchmark.v2",
                               "luminumbra.render_benchmark.v3",
                               "luminumbra.render_benchmark.v4"}) {
        const bool binary = std::string_view(schema) != "luminumbra.render_benchmark.v2";
        const nlohmann::json report{{"schema", schema}};
        const auto output = directory / schema / "report.json";
        EXPECT_TRUE(write_render_benchmark(output, report, binary));
        {
            std::ifstream input(output, std::ios::binary);
            EXPECT_EQ(nlohmann::json::parse(input), report);
        }
        EXPECT_FALSE(write_render_benchmark(directory, report, binary));
        EXPECT_FALSE(write_render_benchmark(output / "child.json", report, binary));
    }
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    EXPECT_FALSE(error);
}

TEST(FarWorldDiagnostics, ReportsOnlyModeReasonAndSubmissionTransitions) {
    FarWorldReportingState state;
    EXPECT_TRUE(FarWorldReportChanged(std::nullopt, state));
    std::optional<FarWorldReportingState> previous = state;
    EXPECT_FALSE(FarWorldReportChanged(previous, state));
    state.coverage_settled = true;
    state.selection.advance = false;
    EXPECT_FALSE(FarWorldReportChanged(previous, state));
    state.selection.requested = FarWorldMode::Ladder;
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    previous = state;
    state.selection.effective = FarWorldMode::Ladder;
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    previous = state;
    state.selection.refusal = FarWorldRefusal::ImmutableAuthorityUnavailable;
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    previous = state;
    state.selection.refusal = FarWorldRefusal::BackendUnavailable;
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    previous = state;
    state.selection.submit = false;
    EXPECT_TRUE(FarWorldReportSuppressed(state));
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    previous = state;
    state.selection.submit = true;
    EXPECT_TRUE(FarWorldReportChanged(previous, state));
    for (const auto refusal : {FarWorldSubmissionRefusal::LiveOwnershipIncomplete,
                               FarWorldSubmissionRefusal::LogicalStoreAdmission,
                               FarWorldSubmissionRefusal::BackendUnavailable,
                               FarWorldSubmissionRefusal::DrawRejected,
                               FarWorldSubmissionRefusal::IsolationSuppressed,
                               FarWorldSubmissionRefusal::None}) {
        previous = state;
        state.submission_refusal = refusal;
        EXPECT_TRUE(FarWorldReportChanged(previous, state));
        EXPECT_EQ(FarWorldReportSuppressed(state), refusal != FarWorldSubmissionRefusal::None);
        previous = state;
        EXPECT_FALSE(FarWorldReportChanged(previous, state));
    }
}

TEST(FarWorldDiagnostics, IsolationReportsSubmissionSuppressionForBothModes) {
    namespace SH = Luminumbra::Client::ScenarioHarness;
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        FarWorldDiagnosticSnapshot snapshot;
        snapshot.selection = {mode, mode, FarWorldRefusal::None, true, true};
        for (const bool captured : {false, true}) {
            snapshot.captured = captured;
            const auto previous = FarWorldReportState(snapshot);
            EXPECT_FALSE(FarWorldReportSuppressed(previous));
            for (const char* layers : {"foliage", "farfield", "water,foliage"}) {
                const auto isolation = SH::ParseIsolationConfig(layers, "");
                const auto state =
                    FarWorldReportState(snapshot, isolation.renders(SH::IsolationLayer::Terrain));
                EXPECT_TRUE(state.selection.submit);
                EXPECT_TRUE(FarWorldReportSuppressed(state));
                EXPECT_EQ(state.submission_refusal, FarWorldSubmissionRefusal::IsolationSuppressed);
                EXPECT_STREQ(FarWorldSubmissionRefusalName(state.submission_refusal),
                             "IsolationSuppressed");
                EXPECT_TRUE(FarWorldReportChanged(previous, state));
                EXPECT_TRUE(FarWorldReportChanged(state, previous));
            }
            const auto isolation = SH::ParseIsolationConfig("terrain,foliage", "void");
            const auto restored =
                FarWorldReportState(snapshot, isolation.renders(SH::IsolationLayer::Terrain));
            EXPECT_FALSE(FarWorldReportSuppressed(restored));
            EXPECT_FALSE(FarWorldReportChanged(previous, restored));
        }
    }
}

TEST(FarWorldDiagnostics, BenchmarkFrameCountStrictlyParsesBeforeApplyingBounds) {
    using namespace Luminumbra::Client::Measurement;
    const auto parse = [](std::vector<std::string> args) {
        std::vector<char*> argv;
        argv.reserve(args.size());
        for (auto& arg : args)
            argv.push_back(arg.data());
        return benchmark_frame_count(static_cast<int>(argv.size()), argv.data());
    };
    EXPECT_EQ(parse({"client"}), 120);
    for (const auto count : {1, 120, 18000}) {
        EXPECT_EQ(parse({"client", "--render-benchmark-frames", std::to_string(count)}), count);
        EXPECT_EQ(parse({"client", "--render-benchmark-frames=" + std::to_string(count)}), count);
    }
    EXPECT_THROW(parse({"client", "--render-benchmark-frames"}), std::invalid_argument);
    for (const char* value : {"0",
                              "-1",
                              "18001",
                              "999999999999999999999999",
                              "4junk",
                              "4.0",
                              "+4",
                              " 4",
                              "4 ",
                              "",
                              "--no-audio"}) {
        EXPECT_THROW(parse({"client", "--render-benchmark-frames", value}), std::invalid_argument);
        EXPECT_THROW(parse({"client", std::string("--render-benchmark-frames=") + value}),
                     std::invalid_argument);
    }
}

TEST(FarWorldDiagnostics, OutstandingBatchesPreventSettlingWithZeroDeferredWork) {
    using namespace Luminumbra::Client::Measurement;
    SampleRing ring(1);
    auto& far = ring.append(2).far_world;
    far.coverage_settled = true;
    ASSERT_TRUE(far_frame_settled(far));
    for (const bool generation : {true, false}) {
        far.generation_outstanding = generation;
        far.meshing_outstanding = !generation;
        EXPECT_EQ(far.generation_pending, 0u);
        EXPECT_EQ(far.meshing_pending, 0u);
        EXPECT_EQ(far.terrain_uploads_pending, 0u);
        EXPECT_FALSE(far_frame_settled(far));
        nlohmann::json report;
        add_far_world_reporting(report, ring);
        EXPECT_EQ(report["far_world"]["summary"]["unsettled_frames"], 1);
        const auto& streaming = report["far_world"]["frames"][0]["streaming"];
        EXPECT_EQ(streaming["generation_outstanding"], generation);
        EXPECT_EQ(streaming["meshing_outstanding"], !generation);
    }
    far.generation_outstanding = false;
    far.meshing_outstanding = false;
    EXPECT_TRUE(far_frame_settled(far));
    nlohmann::json report;
    add_far_world_reporting(report, ring);
    EXPECT_EQ(report["far_world"]["summary"]["unsettled_frames"], 0);
}

TEST(FarWorldDiagnostics, StreamingCachesNewlyDispatchedBatchesBeforeReturning) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::Systems::SHIELD_WorldSystem world(
        &jobs, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    world.debug_set_streaming_radius_cap(1);
    // A fixed simulation tick keeps dispatched work pending publication even
    // when the worker has completed, without depending on thread timing.
    world.begin_tick(0);
    entt::registry registry;
    const Luminumbra::Vec3 anchor(0.0f, world.GetTerrainHeightAt(0.0f, 0.0f) + 2.0f, 0.0f);
    for (int frame = 0; frame < 4; ++frame)
        world.update(registry, anchor, nullptr);
    const auto generation = world.get_last_streaming_budget_stats();
    ASSERT_GT(generation.scheduled_generation, 0u);
    EXPECT_TRUE(generation.generation_job_active);
    world.wait_for_streaming_jobs();
    world.update(registry, anchor, nullptr);
    const auto meshing = world.get_last_streaming_budget_stats();
    ASSERT_GT(meshing.scheduled_meshing, 0u);
    EXPECT_TRUE(meshing.meshing_job_active);
    world.wait_for_streaming_jobs();
}

TEST(FarWorldDiagnostics, BenchmarkSerializesEveryMeasuredFarStateAndSummary) {
    using namespace Luminumbra::Client::Measurement;
    SampleRing ring(3);
    auto& first = ring.append(4).far_world;
    first.requested_mode = "ladder";
    first.effective_mode = "legacy";
    first.refusal = "ImmutableAuthorityUnavailable";
    first.submission_refusal = "None";
    first.gns_compiled = true;
    first.active_regions = true;
    first.water_cells_per_side = 16;
    first.grass_density_scale = 1.6f;
    first.content_identity = std::numeric_limits<std::uint64_t>::max();
    ring.append(5).far_world = first;
    auto& second = ring.at(5).far_world;
    second.effective_mode = "ladder";
    second.refusal = "None";
    second.submission_refusal = "LiveOwnershipIncomplete";
    second.suppressed = true;
    ring.append(6).far_world = second;
    auto& third = ring.at(6).far_world;
    third.submission_refusal = "None";
    third.suppressed = false;
    third.coverage_settled = true;
    third.grass_density_scale.reset();
    nlohmann::json report;
    add_far_world_reporting(report, ring);
    const auto json = nlohmann::json::parse(report.dump()).at("far_world");
    const auto& rows = json.at("frames");
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0]["frame"], 4);
    EXPECT_EQ(rows[2]["frame"], 6);
    EXPECT_EQ(rows[0]["requested_mode"], "ladder");
    EXPECT_EQ(rows[0]["effective_mode"], "legacy");
    EXPECT_EQ(rows[0]["refusal"], "ImmutableAuthorityUnavailable");
    EXPECT_EQ(rows[1]["submission_refusal"], "LiveOwnershipIncomplete");
    EXPECT_EQ(rows[1]["suppressed"], true);
    EXPECT_EQ(rows[2]["coverage_settled"], true);
    EXPECT_EQ(rows[0]["content_identity"], "18446744073709551615");
    EXPECT_EQ(rows[0]["settings"]["gns_compiled"], true);
    EXPECT_EQ(rows[0]["settings"]["active_regions"], true);
    EXPECT_EQ(rows[0]["settings"]["water_cells_per_side"], 16);
    EXPECT_FLOAT_EQ(rows[0]["settings"]["grass_density_scale"].get<float>(), 1.6f);
    EXPECT_TRUE(rows[2]["settings"]["grass_density_scale"].is_null());
    EXPECT_EQ(rows[2]["streaming"]["generation_pending"], 0);
    EXPECT_EQ(rows[2]["streaming"]["meshing_pending"], 0);
    EXPECT_EQ(rows[2]["streaming"]["terrain_uploads_pending"], 0);
    EXPECT_EQ(json["summary"]["requested_mode"]["ladder"], 3);
    EXPECT_EQ(json["summary"]["effective_mode"]["legacy"], 1);
    EXPECT_EQ(json["summary"]["effective_mode"]["ladder"], 2);
    EXPECT_EQ(json["summary"]["refusal"]["ImmutableAuthorityUnavailable"], 1);
    EXPECT_EQ(json["summary"]["submission_refusal"]["LiveOwnershipIncomplete"], 1);
    EXPECT_EQ(json["summary"]["suppressed_frames"], 1);
    EXPECT_EQ(json["summary"]["unsettled_frames"], 2);
    for (int control = 0; control < 3; ++control) {
        auto& pending = ring.at(6).far_world;
        pending.generation_pending = control == 0 ? 1u : 0u;
        pending.meshing_pending = control == 1 ? 1u : 0u;
        pending.terrain_uploads_pending = control == 2 ? 1u : 0u;
        EXPECT_FALSE(far_frame_settled(pending));
        add_far_world_reporting(report, ring);
        EXPECT_EQ(report["far_world"]["summary"]["unsettled_frames"], 3);
    }
}

class Station {
public:
    Station() {
        EXPECT_EQ(ComputeFarWantedSet(-512, 1024, expected), FarWantedError::None);
        snapshot.selection = {
            FarWorldMode::Ladder, FarWorldMode::Ladder, FarWorldRefusal::None, true, true};
        snapshot.world_epoch = 7;
        snapshot.content_identity = 42;
        snapshot.bake_generation = 5;
        snapshot.requested_cave_policy = FarCaveMode::BandLimited;
        snapshot.bound_cave_policy = FarCaveMode::BandLimited;
        snapshot.frame = 8;
        snapshot.far_plane = kFarPlaneMeters;
        snapshot.camera = {-512, 12, 1024};
        snapshot.captured = true;
        snapshot.advanced = true;
        snapshot.ladder_water_available = true;
        snapshot.water_capability = FarWorldWaterCapability::ExplicitlyDry;
        for (const auto& key : expected) {
            auto& tile = snapshot.tiles[snapshot.tile_count++];
            tile.desired = {7, 42, 0, key, 5, 2};
            tile.built = tile.desired;
            EXPECT_TRUE(ToFarVolumeTileKey(key, tile.intent.key));
            tile.intent.extra_span = FarVolumeCoverageSpan{-256, 80};
            tile.request.span = {-320, 128};
            tile.coverage = {FarTileState::Empty, true, true};
            tile.eligibility = FarVolumeEligibility::Settled;
            tile.has_pair = true;
            tile.water_complete = tile.water_known_dry = true;
            auto& tier = snapshot.tiers[key.tier - 1].resident;
            ++tier.wanted;
            ++tier.settled;
            ++tier.empty_pairs;
            ++tier.covering;
            ++tier.water_known_dry_tiles;
        }
    }
    bool Ready(double seconds = 1) const {
        return FarWorldStationReady(snapshot, expected, seconds);
    }
    FarWorldDiagnosticSnapshot& Snapshot() noexcept {
        return snapshot;
    }
    const FarWorldDiagnosticSnapshot& Snapshot() const noexcept {
        return snapshot;
    }
    std::vector<FarTileKey>& Expected() noexcept {
        return expected;
    }
    const std::vector<FarTileKey>& Expected() const noexcept {
        return expected;
    }

private:
    FarWorldDiagnosticSnapshot snapshot;
    std::vector<FarTileKey> expected;
};

TEST(FarBudgetMeasurement, ColdFillIncludesWarmupAndRequiresCurrentCoverage) {
    using namespace Luminumbra::Client::Measurement;
    auto station = std::make_unique<Station>();
    auto& snapshot = station->Snapshot();
    FarBudgetMeasurement measurement(3);
    FarBudgetObservation unavailable;
    unavailable.render_frame = 1;
    ASSERT_TRUE(measurement.record(unavailable, 10, 10));
    snapshot.frame = 2;
    snapshot.tiers[0].resident.memory = {1024, 10, 20, 30, 40, 2};
    snapshot.upload.tiers[0] = {1, 2, 1, 1, 1, 1, 2, 100, 50};
    const auto identity = snapshot.tiles[0].built;
    const auto stale_tier = static_cast<std::size_t>(identity.key.tier - 1);
    snapshot.tiles[0].built.content_hash = 1;
    const auto stale = ProjectFarBudget(snapshot);
    ASSERT_TRUE(stale.accepted);
    EXPECT_FALSE(stale.current_coverage);
    EXPECT_FALSE(stale.tiers[stale_tier].current_coverage);
    ASSERT_TRUE(measurement.record(stale, 20, 5));
    snapshot.tiles[0].built = identity;
    snapshot.frame = 3;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 30, 5, 60));
    const auto& completed = measurement.frames().back();
    EXPECT_EQ(completed.origin_ms, 0);
    EXPECT_EQ(completed.accepted_ms, 20);
    EXPECT_EQ(completed.completed_ms, 30);
    for (std::size_t i = 0; i < completed.tier_completed_ms.size(); ++i)
        EXPECT_EQ(completed.tier_completed_ms[i], i == stale_tier ? 30 : 20);
    nlohmann::json report;
    add_far_budget_reporting(report, measurement, true);
    const auto& block = report["far_budget"];
    EXPECT_EQ(block["frames"].size(), 3u);
    EXPECT_TRUE(block["frames"][0]["timing_frame"].is_null());
    EXPECT_EQ(block["frames"][2]["timing_frame"], 60);
    EXPECT_EQ(block["fills"][0]["status"], "complete");
    EXPECT_EQ(block["frames"][1]["tiers"][0]["memory"]["total_bytes"], 30);
    EXPECT_EQ(block["frames"][1]["tiers"][0]["work"]["upload_bytes"], 100);
    EXPECT_EQ(block["frames"][1]["tiers"][0]["work"]["successful_upload_bytes"], 50);
    // Diagnostic order does not change cohort identity.
    const auto original = ProjectFarBudget(snapshot);
    std::swap(snapshot.tiles[0], snapshot.tiles[snapshot.tile_count - 1]);
    EXPECT_EQ(ProjectFarBudget(snapshot).target_cohort, original.target_cohort);
    snapshot.complete = false;
    EXPECT_FALSE(ProjectFarBudget(snapshot).accepted);
    snapshot.complete = true;
    snapshot.tile_count = snapshot.tiles.size() + 1;
    EXPECT_FALSE(ProjectFarBudget(snapshot).accepted);
}

TEST(FarBudgetMeasurement, TierWorkTotalsIncludeWarmupAndSeparateMeasuredRenders) {
    using namespace Luminumbra::Client::Measurement;
    FarBudgetMeasurement measurement(4);
    FarBudgetObservation observation;
    auto& work = observation.tiers[1].work;
    observation.render_frame = 1;
    work = {.dispatched = 2, .build_attempts = 2};
    ASSERT_TRUE(measurement.record(observation, 1, 1));
    observation.render_frame = 2;
    work = {.dispatched = 1,
            .completed = 2,
            .uploaded = 1,
            .rejected = 1,
            .build_attempts = 1,
            .upload_attempts = 1,
            .upload_bytes = 100,
            .successful_upload_bytes = 100};
    ASSERT_TRUE(measurement.record(observation, 2, 1));
    observation.render_frame = 3;
    work = {.completed = 1,
            .uploaded = 1,
            .upload_attempts = 1,
            .upload_bytes = 50,
            .successful_upload_bytes = 50};
    ASSERT_TRUE(measurement.record(observation, 3, 1, 400));
    observation.render_frame = 4;
    work = {};
    ASSERT_TRUE(measurement.record(observation, 4, 1, 401));
    nlohmann::json report;
    add_far_budget_reporting(report, measurement, true);
    const auto& block = report.at("far_budget");
    EXPECT_EQ(block.at("frames").back().at("tiers").at(1).at("work").at("uploaded"), 0);
    ASSERT_TRUE(block.contains("work_scope"));
    EXPECT_EQ(block.at("work_scope"), "per_render_frame");
    const auto& totals = block.at("work_totals");
    ASSERT_EQ(totals.size(), kFarTierCount);
    EXPECT_EQ(totals.at(0).at("capture").at("dispatched"), 0);
    EXPECT_EQ(totals.at(1).at("tier"), 2);
    const auto& all = totals.at(1).at("capture");
    EXPECT_EQ(all.at("dispatched"), 3);
    EXPECT_EQ(all.at("completed"), 3);
    EXPECT_EQ(all.at("uploaded"), 2);
    EXPECT_EQ(all.at("rejected"), 1);
    EXPECT_EQ(all.at("upload_bytes"), 150);
    EXPECT_EQ(totals.at(1).at("measured"), block.at("frames").at(2).at("tiers").at(1).at("work"));
}

TEST(FarBudgetMeasurement, EpochChangeResetsFill) {
    using namespace Luminumbra::Client::Measurement;
    auto station = std::make_unique<Station>();
    auto& snapshot = station->Snapshot();
    FarBudgetMeasurement measurement(7);
    snapshot.frame = 1;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 10, 10));
    snapshot.frame = 2;
    ++snapshot.world_epoch;
    // New epoch with stale resources must open an incomplete epoch event.
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 20, 5));
    EXPECT_EQ(measurement.frames().back().kind, FarFillKind::Epoch);
    EXPECT_FALSE(measurement.frames().back().completed_ms);
    for (std::size_t i = 0; i < snapshot.tile_count; ++i) {
        snapshot.tiles[i].desired.world_epoch = snapshot.world_epoch;
        snapshot.tiles[i].built = snapshot.tiles[i].desired;
    }
    snapshot.frame = 3;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 30, 5));
    EXPECT_EQ(measurement.frames().back().origin_ms, 15);
    EXPECT_EQ(measurement.frames().back().accepted_ms, 30);
    EXPECT_EQ(measurement.frames().back().completed_ms, 30);
    snapshot.frame = 4;
    ++snapshot.bake_generation;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 40, 5));
    EXPECT_EQ(measurement.frames().back().kind, FarFillKind::EditBake);
    EXPECT_FALSE(measurement.frames().back().completed_ms);
    snapshot.frame = 5;
    for (std::size_t i = 0; i < snapshot.tile_count; ++i) {
        snapshot.tiles[i].desired.bake_generation = snapshot.bake_generation;
        snapshot.tiles[i].built = snapshot.tiles[i].desired;
    }
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 50, 5));
    snapshot.frame = 6;
    snapshot.tiles[0].coverage.current = false;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 60, 5));
    EXPECT_EQ(measurement.frames().back().kind, FarFillKind::Refill);
    snapshot.frame = 7;
    snapshot.tiles[0].coverage.current = true;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 70, 5));
    nlohmann::json report;
    add_far_budget_reporting(report, measurement, true);
    EXPECT_EQ(report["far_budget"]["fills"].size(), 4u);
    EXPECT_EQ(report["far_budget"]["fills"][0]["completed_ms"], 10);
    EXPECT_EQ(report["far_budget"]["fills"][3]["completed_ms"], 70);
}

TEST(FarBudgetMeasurement, UnavailableFramesCannotHideEpochChanges) {
    using namespace Luminumbra::Client::Measurement;
    auto station = std::make_unique<Station>();
    auto& snapshot = station->Snapshot();
    FarBudgetMeasurement measurement(4);
    snapshot.frame = 1;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 10, 10));
    FarBudgetObservation unavailable;
    unavailable.render_frame = 2;
    ASSERT_TRUE(measurement.record(unavailable, 20, 5));
    snapshot.frame = 3;
    ++snapshot.world_epoch;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 30, 5));
    EXPECT_EQ(measurement.frames().back().kind, FarFillKind::Epoch);
    EXPECT_FALSE(measurement.frames().back().accepted_ms);
    snapshot.frame = 4;
    for (std::size_t i = 0; i < snapshot.tile_count; ++i) {
        snapshot.tiles[i].desired.world_epoch = snapshot.world_epoch;
        snapshot.tiles[i].built = snapshot.tiles[i].desired;
    }
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 40, 5));
    EXPECT_EQ(measurement.frames().back().event, 2u);
    EXPECT_EQ(measurement.frames().back().origin_ms, 25);
    EXPECT_EQ(measurement.frames().back().completed_ms, 40);
}

TEST(FarBudgetMeasurement, SessionNeedsCurrentServingTargetAndKnownIdentity) {
    using namespace Luminumbra::Client::Measurement;
    auto station = std::make_unique<Station>();
    auto& snapshot = station->Snapshot();
    snapshot.authority_kind = FarWorldAuthorityKind::Session;
    snapshot.content_identity = 0;
    snapshot.target_serial = 4;
    snapshot.serving_serial = 3;
    snapshot.latest_target_ready = true;
    for (std::size_t i = 0; i < snapshot.tile_count; ++i)
        snapshot.tiles[i].accepted_content_identity = snapshot.tiles[i].desired.content_hash;
    const auto waiting = ProjectFarBudget(snapshot);
    EXPECT_TRUE(waiting.accepted);
    EXPECT_NE(waiting.content_identity, 0u);
    EXPECT_FALSE(waiting.current_coverage);
    snapshot.serving_serial = snapshot.target_serial;
    // Session coverage also needs the served committed generation to be current.
    snapshot.serving_committed_generation = snapshot.bake_generation + 1;
    EXPECT_FALSE(ProjectFarBudget(snapshot).current_coverage);
    snapshot.serving_committed_generation = snapshot.bake_generation;
    EXPECT_TRUE(ProjectFarBudget(snapshot).current_coverage);
    EXPECT_FALSE(ProjectFarBudget(snapshot, false).current_coverage);
    snapshot.tiles[0].accepted_content_identity = 0;
    EXPECT_FALSE(ProjectFarBudget(snapshot).accepted);
    snapshot.tiles[0].accepted_content_identity = snapshot.tiles[0].desired.content_hash;
    snapshot.target_serial = 0;
    EXPECT_FALSE(ProjectFarBudget(snapshot).accepted);
}

TEST(FarBudgetMeasurement, FrameStorageRefusesOverflow) {
    using namespace Luminumbra::Client::Measurement;
    EXPECT_THROW((FarBudgetMeasurement{0}), std::invalid_argument);
    EXPECT_THROW((FarBudgetMeasurement{FarBudgetMeasurement::kMaxObservations + 1}),
                 std::invalid_argument);
    EXPECT_THROW((FarBudgetMeasurement{std::numeric_limits<std::size_t>::max()}),
                 std::invalid_argument);
    FarBudgetMeasurement validation(4);
    FarBudgetObservation invalid;
    EXPECT_FALSE(validation.record(invalid, 10, 10));
    invalid.render_frame = 2;
    EXPECT_FALSE(validation.record(invalid, 10, 10));
    invalid.render_frame = 1;
    EXPECT_FALSE(validation.record(invalid, 10, 5));
    ASSERT_TRUE(validation.record(invalid, 10, 10));
    EXPECT_FALSE(validation.record(invalid, 20, 5));
    invalid.render_frame = 3;
    EXPECT_FALSE(validation.record(invalid, 20, 5));
    invalid.render_frame = 2;
    EXPECT_FALSE(validation.record(invalid, 9, 1));
    EXPECT_FALSE(validation.record(invalid, 20, 15));
    ASSERT_EQ(validation.frames().size(), 1u);
    ASSERT_TRUE(validation.record(invalid, 20, 5));
    FarBudgetMeasurement measurement(1);
    FarBudgetObservation observation;
    observation.render_frame = 1;
    EXPECT_FALSE(measurement.record(observation, -1, 0));
    EXPECT_FALSE(measurement.record(observation, 0, 1));
    EXPECT_FALSE(measurement.record(observation, std::numeric_limits<double>::infinity(), 0));
    EXPECT_TRUE(measurement.frames().empty());
    ASSERT_TRUE(measurement.record(observation, 10, 10));
    observation.render_frame = 2;
    EXPECT_FALSE(measurement.record(observation, 20, 10));
    ASSERT_EQ(measurement.frames().size(), 1u);
    EXPECT_EQ(measurement.frames()[0].observed.render_frame, 1u);
    nlohmann::json report;
    add_far_budget_reporting(report, measurement, false);
    EXPECT_EQ(report["far_budget"]["storage_complete"], false);
    EXPECT_EQ(report["far_budget"]["fills"][0]["status"], "incomplete");
}

TEST(FarBudgetMeasurement, DeadlineEmptyCohortAndRefillRemainDistinct) {
    using namespace Luminumbra::Client::Measurement;
    auto station = std::make_unique<Station>();
    auto& snapshot = station->Snapshot();
    FarBudgetMeasurement measurement(4);
    snapshot.frame = 1;
    snapshot.tiles[0].coverage.current = false;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 90000, 90000));
    EXPECT_FALSE(measurement.frames().back().timed_out);
    snapshot.frame = 2;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 90001, 1));
    EXPECT_TRUE(measurement.frames().back().timed_out);
    snapshot.frame = 3;
    snapshot.tiles[0].coverage.current = true;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 90002, 1));
    EXPECT_FALSE(measurement.frames().back().completed_ms);
    snapshot.frame = 4;
    ++snapshot.tiles[0].desired.span_generation;
    snapshot.tiles[0].built = snapshot.tiles[0].desired;
    ASSERT_TRUE(measurement.record(ProjectFarBudget(snapshot), 90003, 1));
    EXPECT_EQ(measurement.frames().back().kind, FarFillKind::Cohort);
    EXPECT_EQ(measurement.frames().back().completed_ms, 90003);
    EXPECT_FALSE(measurement.record(ProjectFarBudget(snapshot), 90004, 1));
    snapshot.tile_count = 0;
    EXPECT_FALSE(ProjectFarBudget(snapshot).accepted);
}

TEST(FarWorldDiagnostics, EmptyCoverageDoesNotRequireGpuStoresOrSubmission) {
    const Station station;
    ASSERT_TRUE(station.Ready(90));
    EXPECT_EQ(station.Snapshot().draws, 0u);
    EXPECT_FALSE(station.Snapshot().submission_occurred);
    EXPECT_EQ(station.Snapshot().tiers[0].resident.memory.bytes_gpu, 0u);
    EXPECT_FALSE(station.Ready(90.001));
    EXPECT_FALSE(station.Ready(-1));
    EXPECT_FALSE(station.Ready(std::numeric_limits<double>::quiet_NaN()));
}

TEST(FarWorldDiagnostics, ReportingRequiresCompleteCurrentSettledCoverageInEveryTier) {
    const Station station;
    EXPECT_TRUE(FarWorldReportState(station.Snapshot()).coverage_settled);
    for (int control = 0; control < 16; ++control) {
        auto snapshot = station.Snapshot();
        if (control == 0)
            snapshot.captured = false;
        if (control == 1)
            snapshot.complete = false;
        if (control == 2)
            snapshot.advanced = false;
        if (control == 3)
            snapshot.selection.effective = FarWorldMode::Legacy;
        if (control == 4)
            snapshot.upload.horizon_refused = true;
        if (control == 5)
            snapshot.ladder_water_available = false;
        if (control == 6)
            --snapshot.tiers.back().resident.settled;
        if (control == 7)
            --snapshot.tiers.back().resident.covering;
        if (control == 8)
            ++snapshot.tiers.back().resident.pending;
        if (control == 9)
            ++snapshot.tiers.back().resident.building;
        if (control == 10)
            ++snapshot.tiers.back().resident.ready;
        if (control == 11)
            ++snapshot.tiers.back().draw_refusals;
        if (control == 12)
            ++snapshot.tiers.back().resident.request_rejected;
        if (control == 13)
            ++snapshot.tiers.back().resident.budget_evicted;
        if (control == 14)
            --snapshot.tiers.back().resident.water_known_dry_tiles;
        if (control == 15)
            snapshot.tiers.back() = {};
        EXPECT_FALSE(FarWorldReportState(snapshot).coverage_settled) << control;
    }
    EXPECT_FALSE(FarWorldReportState(FarWorldDiagnosticSnapshot{}).coverage_settled);
}

TEST(FarWorldDiagnostics, WetFixtureRequiresCombinedWaterAndActualSubmittedIndices) {
    Station station;
    station.Snapshot().water_capability = FarWorldWaterCapability::Wet;
    EXPECT_FALSE(station.Ready());
    auto& tile = station.Snapshot().tiles[0];
    tile.coverage.state = FarTileState::Uploaded;
    tile.water_known_dry = false;
    tile.water_indices = 6;
    auto& tier = station.Snapshot().tiers[tile.desired.key.tier - 1];
    --tier.resident.empty_pairs;
    ++tier.resident.uploaded_pairs;
    --tier.resident.water_known_dry_tiles;
    ++tier.resident.water_wet_tiles;
    tier.resident.retained_water_indices = 6;
    tier.draws = station.Snapshot().draws = 1;
    tier.indices = station.Snapshot().indices = 6;
    station.Snapshot().submission_occurred = true;
    EXPECT_FALSE(station.Ready());
    tier.resident.submitted_water_indices = 6;
    ASSERT_TRUE(station.Ready());
    for (int control = 0; control < 4; ++control) {
        auto invalid = station;
        if (control == 0)
            invalid.Snapshot().tiles[0].water_complete = false;
        if (control == 1)
            invalid.Snapshot().water_capability = FarWorldWaterCapability::ExplicitlyDry;
        if (control == 2)
            invalid.Snapshot().tiles[0].coverage.state = FarTileState::Empty;
        if (control == 3)
            invalid.Snapshot().ladder_water_available = false;
        EXPECT_FALSE(invalid.Ready());
    }
    const auto on = FarWorldDiagnosticJson(station.Snapshot());
    EXPECT_EQ(on["tiers"][0]["submitted_water_indices"], 6);
    const auto off = FarWorldSubmissionOverride(station.Snapshot().selection, false);
    EXPECT_FALSE(off.submit);
    EXPECT_EQ(FarWorldDiagnosticJson(station.Snapshot()), on);
}

TEST(FarWorldDiagnostics, MissingInvalidOrMismatchedCavePoliciesRefuseStation) {
    Station station;
    station.Snapshot().requested_cave_policy.reset();
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::InvalidBinding);
    station.Snapshot().requested_cave_policy = FarCaveMode::BoxFiltered;
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::InvalidBinding);
    station.Snapshot().bound_cave_policy.reset();
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::InvalidBinding);
    station.Snapshot().requested_cave_policy = std::bit_cast<FarCaveMode>(std::uint8_t{2});
    station.Snapshot().bound_cave_policy = std::bit_cast<FarCaveMode>(std::uint8_t{2});
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::InvalidBinding);
    station.Snapshot().requested_cave_policy = FarCaveMode::BoxFiltered;
    station.Snapshot().bound_cave_policy = FarCaveMode::BoxFiltered;
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::StaleBinding);
    for (std::size_t i = 0; i < station.Snapshot().tile_count; ++i) {
        auto& tile = station.Snapshot().tiles[i];
        tile.desired.cave_policy = static_cast<std::uint8_t>(FarCaveMode::BoxFiltered);
        tile.built = tile.desired;
    }
    EXPECT_TRUE(station.Ready());
}

TEST(FarWorldDiagnostics, SerializerDistinguishesRequestedBoundAndAbsentCavePolicies) {
    FarWorldDiagnosticSnapshot snapshot{};
    const auto absent = FarWorldDiagnosticJson(snapshot);
    EXPECT_TRUE(absent["requested_cave_policy"].is_null());
    EXPECT_TRUE(absent["bound_cave_policy"].is_null());
    snapshot.requested_cave_policy = FarCaveMode::BoxFiltered;
    const auto unbound = FarWorldDiagnosticJson(snapshot);
    EXPECT_EQ(unbound["requested_cave_policy"], 1);
    EXPECT_TRUE(unbound["bound_cave_policy"].is_null());
    snapshot.bound_cave_policy = FarCaveMode::BandLimited;
    const auto bound = FarWorldDiagnosticJson(snapshot);
    EXPECT_EQ(bound["requested_cave_policy"], 1);
    EXPECT_EQ(bound["bound_cave_policy"], 0);
    snapshot.selection = FarWorldSubmissionOverride(snapshot.selection, false);
    const auto off = FarWorldDiagnosticJson(snapshot);
    EXPECT_EQ(off["requested_cave_policy"], bound["requested_cave_policy"]);
    EXPECT_EQ(off["bound_cave_policy"], bound["bound_cave_policy"]);
}

TEST(FarWorldDiagnostics, MixedCoverageRequiresActualSuccessfulSubmission) {
    Station station;
    auto& tile = station.Snapshot().tiles[0];
    tile.coverage.state = FarTileState::Uploaded;
    tile.terrain_indices = 6;
    auto& tier = station.Snapshot().tiers[tile.desired.key.tier - 1];
    --tier.resident.empty_pairs;
    ++tier.resident.uploaded_pairs;
    tier.resident.retained_gpu_bytes = 144;
    EXPECT_FALSE(station.Ready());
    station.Snapshot().draws = 1;
    station.Snapshot().indices = 6;
    station.Snapshot().submission_occurred = true;
    tier.draws = 1;
    tier.indices = 6;
    EXPECT_TRUE(station.Ready());
    tier.draw_refusals = 1;
    EXPECT_FALSE(station.Ready());
}

TEST(FarWorldDiagnostics, TooFewTriangleIndicesForDrawsRefusesStation) {
    Station station;
    const auto tier_number = station.Snapshot().tiles[0].desired.key.tier;
    std::size_t uploaded = 0;
    for (auto& tile : station.Snapshot().tiles) {
        if (uploaded == 3)
            break;
        if (tile.has_pair && tile.desired.key.tier == tier_number) {
            tile.coverage.state = FarTileState::Uploaded;
            tile.terrain_indices = 3;
            ++uploaded;
        }
    }
    ASSERT_EQ(uploaded, 3u);
    auto& tier = station.Snapshot().tiers[tier_number - 1];
    tier.resident.empty_pairs -= 3;
    tier.resident.uploaded_pairs = tier.draws = station.Snapshot().draws = 3;
    tier.indices = station.Snapshot().indices = 6;
    station.Snapshot().submission_occurred = true;
    EXPECT_EQ(CheckFarWorldStation(station.Snapshot(), station.Expected(), 1),
              FarWorldStationRefusal::TierCounters);
    tier.indices = station.Snapshot().indices = 9;
    EXPECT_TRUE(station.Ready());
}

TEST(FarWorldDiagnostics, WrongModeStaleGenerationSpanAndIncompleteStationRefuse) {
    using R = FarWorldStationRefusal;
    const std::array reasons{R::WrongMode,
                             R::RendererRefused,
                             R::StaleGeneration,
                             R::StaleBinding,
                             R::SpanRefused,
                             R::SpanRefused,
                             R::ExpectedSetMismatch,
                             R::RejectedTiles,
                             R::HorizonRefused,
                             R::IncompleteSnapshot,
                             R::WrongPlane};
    for (int fault = 0; fault < 11; ++fault) {
        Station station;
        auto& s = station.Snapshot();
        switch (fault) {
            case 0:
                s.selection.effective = FarWorldMode::Legacy;
                break;
            case 1:
                s.selection.refusal = FarWorldRefusal::ShaderProgramUnavailable;
                break;
            case 2:
                --s.tiles[0].built.span_generation;
                break;
            case 3:
                ++s.tiles[0].desired.world_epoch;
                s.tiles[0].built = s.tiles[0].desired;
                break;
            case 4:
                s.tiles[0].request.span.min_y = -128;
                break;
            case 5:
                s.tiles[0].coverage.span_ok = false;
                break;
            case 6:
                --s.tile_count;
                break;
            case 7:
                s.tiers[0].resident.request_rejected = 1;
                break;
            case 8:
                s.upload.horizon_refused = true;
                break;
            case 9:
                s.complete = false;
                break;
            case 10:
                s.far_plane = kLegacyFarPlaneMeters;
                break;
            default:
                FAIL() << "Unknown diagnostic fault: " << fault;
        }
        EXPECT_FALSE(station.Ready()) << fault;
        EXPECT_EQ(CheckFarWorldStation(s, station.Expected(), 1),
                  reasons[static_cast<std::size_t>(fault)])
            << fault;
    }
}

TEST(FarWorldDiagnostics, ExpectedSetDisagreementOrOmittedTierCannotSettle) {
    Station station;
    station.Expected()[0].tx += 100;
    EXPECT_FALSE(station.Ready());
    Station omitted;
    omitted.Snapshot().tiers[0].resident.covering = 0;
    EXPECT_FALSE(omitted.Ready());
}

TEST(FarWorldDiagnostics, PairedOverridePreservesModePlaneAndOnSnapshot) {
    Station const station;
    const auto on = FarWorldDiagnosticJson(station.Snapshot());
    const auto off = FarWorldSubmissionOverride(station.Snapshot().selection, false);
    EXPECT_EQ(off.effective, FarWorldMode::Ladder);
    EXPECT_EQ(off.requested, FarWorldMode::Ladder);
    EXPECT_EQ(off.refusal, FarWorldRefusal::None);
    EXPECT_EQ(FarWorldPlane(off.effective), station.Snapshot().far_plane);
    EXPECT_FALSE(off.advance);
    EXPECT_FALSE(off.submit);
    // A fake dispatch uses the same value snapshot and spends no allowance.
    bool advanced = false, submitted = false;
    AdvanceSelectedFarWorld(off, [&] { advanced = true; }, [&] { advanced = true; });
    const auto result = SubmitSelectedFarWorld(
        off,
        [&] {
            submitted = true;
            return FarWorldSubmitStats{};
        },
        [&](const auto&) {
            submitted = true;
            return FarWorldSubmitStats{};
        },
        [](const auto&) { return true; });
    EXPECT_FALSE(advanced);
    EXPECT_FALSE(submitted);
    EXPECT_EQ(result.draws, 0u);
    EXPECT_EQ(on, FarWorldDiagnosticJson(station.Snapshot()));
}

TEST(FarWorldDiagnostics, SerializerContainsBindingPoliciesCoverageCountersAndLogicalStoreLabels) {
    const Station station;
    const auto json = FarWorldDiagnosticJson(station.Snapshot());
    for (const char* field : {"requested_mode",
                              "effective_mode",
                              "refusal",
                              "suppression",
                              "selected",
                              "world_epoch",
                              "frame_id",
                              "content_identity",
                              "bake_generation",
                              "far_plane_m",
                              "requested_cave_policy",
                              "bound_cave_policy",
                              "numeric_policy",
                              "advancement_occurred",
                              "submission_occurred",
                              "camera",
                              "complete",
                              "captured",
                              "tiers",
                              "tiles",
                              "frame_upload",
                              "ladder_water_available"}) {
        EXPECT_TRUE(json.contains(field)) << field;
    }
    ASSERT_EQ(json["tiers"].size(), 5u);
    for (const auto& tier : json["tiers"]) {
        for (const char* field : {"wanted",
                                  "pending",
                                  "building",
                                  "ready",
                                  "uploaded_pairs",
                                  "empty_pairs",
                                  "current_covering",
                                  "rejected",
                                  "budget_evicted",
                                  "evicted_range_total",
                                  "evicted_budget_total",
                                  "stale_rebuilds_total",
                                  "pool_cpu_bytes",
                                  "pool_gpu_logical_store_bytes",
                                  "retained_ready_cpu_bytes",
                                  "retained_gpu_logical_store_bytes",
                                  "draws",
                                  "indices",
                                  "draw_refusals",
                                  "water_known_dry_tiles",
                                  "water_wet_tiles",
                                  "retained_water_indices",
                                  "submitted_water_indices"}) {
            EXPECT_TRUE(tier.contains(field)) << field;
        }
    }
    EXPECT_EQ(json["tiles"].size(), station.Expected().size());
    EXPECT_EQ(json["tiles"][0]["built"], json["tiles"][0]["desired"]);
    EXPECT_EQ(json["tiles"][0]["desired"]["cave_policy"], json["bound_cave_policy"]);
    EXPECT_EQ(json["gpu_bytes_kind"], "logical_stores");
    EXPECT_EQ(json["memory_sampling"], "asynchronous_diagnostic_not_atomic_admission");
    EXPECT_TRUE(json["ladder_water_available"].get<bool>());
    EXPECT_EQ(json["water_capability"], 1);
    const auto bytes = json.dump();
    EXPECT_THROW(
        {
            const auto parsed = nlohmann::json::parse(bytes.substr(0, bytes.size() - 1));
            (void)parsed;
        },
        nlohmann::json::parse_error);
    EXPECT_THROW(
        {
            const auto parsed = nlohmann::json::parse("{broken");
            (void)parsed;
        },
        nlohmann::json::parse_error);
}

TEST(FarWorldDiagnostics, CavePolicyRefusalsKeepTheirNamesInSerializedDiagnostics) {
    Station station;
    for (const auto refusal :
         {FarWorldRefusal::InvalidCavePolicy, FarWorldRefusal::CavePolicyMismatch}) {
        station.Snapshot().selection.refusal = refusal;
        const auto expected = refusal == FarWorldRefusal::InvalidCavePolicy ? "InvalidCavePolicy"
                                                                            : "CavePolicyMismatch";
        EXPECT_STREQ(FarWorldRefusalName(refusal), expected);
        EXPECT_EQ(FarWorldDiagnosticJson(station.Snapshot())["refusal"], expected);
        EXPECT_FALSE(station.Ready());
    }
}
} // namespace

TEST(FarWorldHandoffDiagnostics, ResetClearsAllSlotsAndReleasesOwnedValuesInPlace) {
    auto snapshot = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    auto water = std::make_shared<const FarWorldConstantWaterObservation>(42, false, 0);
    std::weak_ptr<const FarWorldWaterObservation> const weak = water;
    snapshot->captured = true;
    snapshot->complete = false;
    snapshot->frame = 7;
    snapshot->state.target_serial = 4;
    snapshot->upload.upload_attempts = 3;
    snapshot->submission.draws = 2;
    snapshot->memory.back().bytes_total = 1;
    snapshot->tile_count = snapshot->tiles.size();
    snapshot->draw_count = snapshot->draws.size();
    for (auto& tile : snapshot->tiles) {
        tile.key = {5, -1, -2};
        tile.observation.target.emplace().water = water;
        tile.serving_arrival = tile.target_arrival = true;
    }
    for (auto& draw : snapshot->draws) {
        draw.submitted = draw.arrival.eligible = true;
        draw.child_identities.back().content_hash = 42;
    }
    water.reset();
    snapshot->Reset();
    EXPECT_TRUE(weak.expired());
    const auto empty = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    EXPECT_EQ(FarWorldHandoffDiagnosticJson(*snapshot), FarWorldHandoffDiagnosticJson(*empty));
    for (const auto& tile : snapshot->tiles) {
        EXPECT_FALSE(tile.observation.target);
        EXPECT_EQ(tile.key, FarTileKey{});
        EXPECT_FALSE(tile.serving_arrival);
        EXPECT_FALSE(tile.target_arrival);
    }
    for (const auto& draw : snapshot->draws) {
        EXPECT_FALSE(draw.submitted);
        EXPECT_FALSE(draw.arrival.eligible);
        EXPECT_EQ(draw.child_identities.back().content_hash, 0u);
    }
    snapshot->Reset();
    EXPECT_EQ(snapshot->tile_count, 0u);
    EXPECT_EQ(snapshot->draw_count, 0u);
}

TEST(FarWorldDiagnostics, ResetRestoresDefaultsIncludingUnusedTileSlots) {
    auto snapshot = std::make_unique<FarWorldDiagnosticSnapshot>();
    snapshot->captured = snapshot->advanced = true;
    snapshot->complete = false;
    snapshot->world_epoch = 5;
    snapshot->far_plane = 1;
    snapshot->bound_cave_policy = FarCaveMode::BandLimited;
    snapshot->tiles.back().desired.content_hash = 42;
    snapshot->tiles.back().water_complete = true;
    snapshot->tiers.back().indices = 7;
    snapshot->Reset();
    const auto empty = std::make_unique<FarWorldDiagnosticSnapshot>();
    EXPECT_EQ(FarWorldDiagnosticJson(*snapshot), FarWorldDiagnosticJson(*empty));
    EXPECT_FALSE(snapshot->tiles.back().water_complete);
    EXPECT_EQ(snapshot->tiles.back().desired.content_hash, 0u);
    EXPECT_EQ(snapshot->tiers.back().indices, 0u);
}

TEST(FarWorldHandoffDiagnostics, ServingContinuityCannotQualifyLatestTarget) {
    FarWorldHandoffDiagnosticSnapshot snapshot;
    snapshot.captured = true;
    snapshot.state.world_epoch = 1;
    snapshot.state.serving_serial = 4;
    snapshot.state.target_serial = 5;
    snapshot.state.committed_generation = 9;
    snapshot.state.awaiting_replacement_fallback = true;
    snapshot.tile_count = 1;
    auto& tile = snapshot.tiles[0];
    tile.key = {5, -1, 0};
    auto& value = tile.observation;
    auto& serving = value.serving.emplace();
    auto& target = value.target.emplace();
    serving.identity = {1, 42, 0, tile.key, 4, 1};
    target.identity = {1, 43, 0, tile.key, 5, 2};
    serving.intent.extra_span = FarVolumeCoverageSpan{-256, 64};
    target.intent.extra_span = FarVolumeCoverageSpan{-512, 128};
    value.serving_built.span = {-256, 256};
    value.target_built.span = {-512, 256};
    value.serving_coverage = {FarTileState::Uploaded, true, true};
    value.serving_water_complete = true;
    value.target_eligibility = FarVolumeEligibility::RequestRejected;
    EXPECT_FALSE(FarWorldHandoffTargetReady(snapshot));
    const auto json = FarWorldHandoffDiagnosticJson(snapshot);
    EXPECT_EQ(json["schema"], "luminumbra.far_handoff.v1");
    EXPECT_EQ(json["serving_serial"], 4u);
    EXPECT_EQ(json["target_serial"], 5u);
    EXPECT_TRUE(json["tiles"][0]["serving_covering"].get<bool>());
    EXPECT_FALSE(json["tiles"][0]["target_covering"].get<bool>());
    EXPECT_TRUE(json["tiles"][0]["serving_older_than_target"].get<bool>());
    EXPECT_EQ(json["tiles"][0]["serving"]["content_hash"], 42u);
    EXPECT_EQ(json["tiles"][0]["target"]["content_hash"], 43u);
    value.target_coverage = {FarTileState::Empty, true, true};
    value.target_water_complete = true;
    EXPECT_TRUE(FarWorldHandoffTargetReady(snapshot));
    value.target_water_complete = false;
    EXPECT_FALSE(FarWorldHandoffTargetReady(snapshot));
    value.target_water_complete = true;
    snapshot.complete = false;
    EXPECT_FALSE(FarWorldHandoffTargetReady(snapshot));
}

TEST(FarWorldHandoffDiagnostics, DrawArtifactKeepsServingChildIdentitiesAndAttemptBytes) {
    FarWorldHandoffDiagnosticSnapshot snapshot;
    snapshot.captured = true;
    snapshot.state.serving_serial = 1;
    snapshot.state.target_serial = 2;
    snapshot.upload.upload_attempts = 1;
    snapshot.upload.upload_bytes = 640;
    snapshot.upload.successful_upload_bytes = 0;
    snapshot.draw_count = 1;
    auto& draw = snapshot.draws[0];
    draw.identity = {7, 42, 0, {5, -1, -1}, 1, 3};
    draw.arrival.eligible = true;
    draw.submitted = true;
    snapshot.submission.draws = 1;
    for (std::size_t i = 0; i < 4; ++i) {
        draw.child_identities[i] = {
            7, 50 + i, 0, {4, -2 + std::int64_t(i % 2), -2 + std::int64_t(i / 2)}, 1, 3};
        draw.arrival.children[i] = {-256, 128 + std::int64_t(i) * 128};
    }
    const auto json = FarWorldHandoffDiagnosticJson(snapshot);
    EXPECT_EQ(json["upload_attempts"], 1u);
    EXPECT_EQ(json["attempted_upload_bytes"], 640u);
    EXPECT_EQ(json["successful_upload_bytes"], 0u);
    EXPECT_EQ(json["submitted_draws"], 1u);
    EXPECT_TRUE(json["draws"][0]["submitted"].get<bool>());
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(json["draws"][0]["children"][i]["bake_generation"], 1u);
        EXPECT_EQ(json["draws"][0]["children"][i]["content_hash"], 50 + i);
        EXPECT_EQ(json["draws"][0]["children"][i]["built_span"][1], 128 + i * 128);
    }
}

TEST(FarWorldHandoffDiagnostics, EqualIdentityStaleServingFlagSerializesAndResets) {
    auto snapshot = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    snapshot->captured = true;
    snapshot->state.world_epoch = 1;
    snapshot->state.serving_serial = 1;
    snapshot->state.target_serial = 2;
    snapshot->tile_count = 1;
    auto& tile = snapshot->tiles[0];
    tile.key = {5, 0, 0};
    auto& value = tile.observation;
    auto& serving = value.serving.emplace();
    auto& target = value.target.emplace();
    serving.identity = target.identity = {1, 42, 0, tile.key, 1, 1};
    value.serving_older_than_target = true;
    EXPECT_TRUE(FarWorldHandoffDiagnosticJson(*snapshot)["tiles"][0]["serving_older_than_target"]
                    .get<bool>());
    // Clearing the stale flag after promotion restores current-serving diagnostics.
    value.serving_older_than_target = false;
    EXPECT_FALSE(FarWorldHandoffDiagnosticJson(*snapshot)["tiles"][0]["serving_older_than_target"]
                     .get<bool>());
    // Stale flag cannot report true without both serving and target present.
    value.serving_older_than_target = true;
    value.target.reset();
    EXPECT_FALSE(FarWorldHandoffDiagnosticJson(*snapshot)["tiles"][0]["serving_older_than_target"]
                     .get<bool>());
    snapshot->Reset();
    EXPECT_FALSE(snapshot->tiles[0].observation.serving_older_than_target);
}
