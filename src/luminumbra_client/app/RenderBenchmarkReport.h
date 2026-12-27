#pragma once

#include "FarBudgetMeasurement.h"
#include "RenderMeasurement.h"
#include "RenderWorkload.h"
#include "luminumbra_client/rendering/FarWorldDiagnostics.h"
#include "luminumbra_common/core/Environment.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <ostream>

namespace Luminumbra::Client::Measurement {

inline void add_far_ladder_binding(nlohmann::json& report,
                                   const Rendering::FarLadderBindingReport& binding,
                                   bool diagnostics) {
    const auto encode = [](const Rendering::FarLadderBindingReport& value) {
        return nlohmann::json{{"enabled", value.enabled},
                              {"attempted", value.attempted},
                              {"attached", value.attached},
                              {"refused", value.refused},
                              {"refusal", Rendering::FarWorldRefusalName(value.refusal)},
                              {"error", value.error},
                              {"epoch", value.epoch}};
    };
    auto& block = report["far_world"];
    block["diagnostics_binding"] = diagnostics ? encode(binding) : encode({});
    if (!diagnostics && binding.enabled)
        block["session_binding"] = encode(binding);
}

inline nlohmann::json optional_value(const std::optional<double>& value) {
    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

// Constant-size capture shared by every benchmark schema; no JSON or tile copies.
inline void capture_far_world_authority(FarFrameSample& sample,
                                        const Rendering::FarWorldDiagnosticSnapshot& snapshot,
                                        bool admission_pending) {
    sample.content_identity = snapshot.content_identity;
    sample.authority_kind = snapshot.authority_kind == Rendering::FarWorldAuthorityKind::Session
                                ? "session"
                                : "fixture";
    sample.world_epoch = snapshot.world_epoch;
    sample.committed_generation = snapshot.bake_generation;
    sample.serving_committed_generation = snapshot.serving_committed_generation;
    sample.serving_serial = snapshot.serving_serial;
    sample.target_serial = snapshot.target_serial;
    sample.manifest_fingerprint = snapshot.manifest_fingerprint;
    sample.latest_target_ready = snapshot.latest_target_ready;
    sample.captured = snapshot.captured;
    sample.complete = snapshot.complete;
    sample.advancement_occurred = snapshot.advanced;
    sample.ladder_water_available = snapshot.ladder_water_available;
    sample.horizon_refused = snapshot.upload.horizon_refused;
    static_assert(std::tuple_size_v<decltype(sample.tiers)> == World::kFarTierCount);
    for (std::size_t i = 0; i < sample.tiers.size(); ++i) {
        const auto& tier = snapshot.tiers[i];
        const auto& resident = tier.resident;
        const auto& work = snapshot.upload.tiers[i];
        sample.tiers[i] = {.wanted = resident.wanted,
                           .settled = resident.settled,
                           .covering = resident.covering,
                           .building = resident.building,
                           .stuck_building = tier.stuck_building,
                           .oldest_building_age_frames = tier.oldest_building_age_frames,
                           .water_known_dry_tiles = resident.water_known_dry_tiles,
                           .water_wet_tiles = resident.water_wet_tiles,
                           .request_rejected = resident.request_rejected,
                           .budget_evicted = resident.budget_evicted,
                           .dispatched = work.dispatched,
                           .completed = work.completed,
                           .uploaded = work.uploaded,
                           .rejected = work.rejected};
    }
    // A newer candidate remains private during admission. The old admitted target
    // may still cover, but cannot stand in for the pending refresh in a baseline.
    if (snapshot.authority_kind == Rendering::FarWorldAuthorityKind::Session && admission_pending) {
        sample.latest_target_ready = false;
        sample.coverage_settled = false;
    }
    sample.source_error = static_cast<int>(snapshot.source_failure.source);
    sample.capture_error = static_cast<int>(snapshot.source_failure.capture);
    sample.refresh_work.reset();
    if (snapshot.refresh_work) {
        const auto& work = *snapshot.refresh_work;
        sample.refresh_work = FarFrameSample::RefreshWork{work.source_read_bytes,
                                                          work.source_copied_bytes,
                                                          work.source_decode_work,
                                                          work.capture_work,
                                                          work.admission_work,
                                                          work.admission_height_observations,
                                                          work.source_ms,
                                                          work.admission_records};
    }
}

inline nlohmann::json refresh_work_json(const std::optional<FarFrameSample::RefreshWork>& work) {
    if (!work)
        return nullptr;
    return {{"source_read_bytes", work->source_read_bytes},
            {"source_copied_bytes", work->source_copied_bytes},
            {"source_decode_work", work->source_decode_work},
            {"capture_work", work->capture_work},
            {"admission_work", work->admission_work},
            {"admission_records", work->admission_records},
            {"admission_height_observations", work->admission_height_observations},
            {"source_ms", work->source_ms}};
}

inline void add_far_budget_reporting(nlohmann::json& report,
                                     const FarBudgetMeasurement& measurement,
                                     bool storage_complete) {
    const auto kind_name = [](FarFillKind kind) {
        switch (kind) {
            case FarFillKind::Cold:
                return "cold";
            case FarFillKind::Epoch:
                return "epoch";
            case FarFillKind::EditBake:
                return "edit_bake";
            case FarFillKind::Cohort:
                return "cohort";
            case FarFillKind::Refill:
                return "refill";
        }
        return "unknown";
    };
    // Keep per-render deltas for consumers which sum their own windows.
    // Include warmup in the capture totals even when all measured rows are idle.
    using Work = Rendering::FarVolumeTierWork;
    std::array<Work, World::kFarTierCount> capture{}, measured{};
    const auto accumulate = [](Work& total, const Work& frame) {
        total.build_attempts += frame.build_attempts;
        total.dispatched += frame.dispatched;
        total.completed += frame.completed;
        total.upload_attempts += frame.upload_attempts;
        total.uploaded += frame.uploaded;
        total.upload_bytes += frame.upload_bytes;
        total.successful_upload_bytes += frame.successful_upload_bytes;
        total.rejected += frame.rejected;
        total.evicted += frame.evicted;
    };
    const auto encode_work = [](const Work& work) {
        return nlohmann::json{{"build_attempts", work.build_attempts},
                              {"dispatched", work.dispatched},
                              {"completed", work.completed},
                              {"upload_attempts", work.upload_attempts},
                              {"uploaded", work.uploaded},
                              {"upload_bytes", work.upload_bytes},
                              {"successful_upload_bytes", work.successful_upload_bytes},
                              {"rejected", work.rejected},
                              {"evicted", work.evicted}};
    };
    nlohmann::json block = {{"schema", "luminumbra.far_budget.v1"},
                            {"origin", "before_first_advancement"},
                            {"work_scope", "per_render_frame"},
                            {"work_totals", nlohmann::json::array()},
                            {"origin_ms", 0},
                            {"deadline_ms", 90000},
                            {"storage_complete", storage_complete},
                            {"frames", nlohmann::json::array()},
                            {"fills", nlohmann::json::array()}};
    for (const auto& frame : measurement.frames()) {
        const auto& observed = frame.observed;
        nlohmann::json row = {
            {"render_frame", observed.render_frame},
            {"timing_frame",
             frame.timing_frame ? nlohmann::json(*frame.timing_frame) : nlohmann::json(nullptr)},
            {"phase", frame.timing_frame ? "measured" : "cold_or_settling"},
            {"elapsed_ms", frame.elapsed_ms},
            {"render_wall_ms", frame.render_wall_ms},
            {"event", frame.event},
            {"world_epoch", observed.world_epoch},
            {"target_serial", observed.target_serial},
            {"target_cohort", std::to_string(observed.target_cohort)},
            {"content_identity", std::to_string(observed.content_identity)},
            {"bake_generation", observed.bake_generation},
            {"accepted", observed.accepted},
            {"current_coverage", observed.current_coverage},
            {"tiers", nlohmann::json::array()}};
        for (std::size_t i = 0; i < observed.tiers.size(); ++i) {
            const auto& tier = observed.tiers[i];
            const auto& resident = tier.observation.resident;
            const auto& memory = resident.memory;
            const auto& work = tier.work;
            accumulate(capture[i], work);
            if (frame.timing_frame)
                accumulate(measured[i], work);
            row["tiers"].push_back({{"tier", i + 1},
                                    {"current_coverage", tier.current_coverage},
                                    {"wanted", resident.wanted},
                                    {"covering", resident.covering},
                                    {"settled", resident.settled},
                                    {"pending", resident.pending},
                                    {"building", resident.building},
                                    {"ready", resident.ready},
                                    {"draws", tier.observation.draws},
                                    {"indices", tier.observation.indices},
                                    {"draw_refusals", tier.observation.draw_refusals},
                                    {"memory",
                                     {{"limit", memory.limit},
                                      {"cpu_bytes", memory.bytes_cpu},
                                      {"gpu_bytes", memory.bytes_gpu},
                                      {"total_bytes", memory.bytes_total},
                                      {"peak_bytes", memory.peak_total},
                                      {"admission_refusals", memory.admission_refusals}}},
                                    {"work", encode_work(work)}});
        }
        block["frames"].push_back(std::move(row));
        nlohmann::json fill = {{"event", frame.event},
                               {"kind", kind_name(frame.kind)},
                               {"origin_ms", frame.origin_ms},
                               {"accepted_ms", optional_value(frame.accepted_ms)},
                               {"completed_ms", optional_value(frame.completed_ms)},
                               {"status",
                                frame.timed_out      ? "timeout"
                                : frame.completed_ms ? "complete"
                                                     : "incomplete"},
                               {"tier_completed_ms", nlohmann::json::array()}};
        for (const auto& completed : frame.tier_completed_ms)
            fill["tier_completed_ms"].push_back(optional_value(completed));
        if (block["fills"].size() == frame.event)
            block["fills"].push_back(std::move(fill));
        else
            block["fills"].back() = std::move(fill);
    }
    for (std::size_t i = 0; i < capture.size(); ++i)
        block["work_totals"].push_back({{"tier", i + 1},
                                        {"capture", encode_work(capture[i])},
                                        {"measured", encode_work(measured[i])}});
    report["far_budget"] = std::move(block);
}

// Emit the same fields in per-frame v3/v4 rows and in all-schema averages.
inline void add_far_render_metrics(nlohmann::json& row, const FarRenderSample& sample) {
    row["cpu_far_session_ms"] = sample.session_ms;
    row["cpu_far_wait_ms"] = sample.wait_ms;
    row["cpu_far_pump_ms"] = sample.pump_ms;
    row["cpu_far_submit_ms"] = sample.submit_ms;
    row["far_mdi_commands"] = sample.mdi_commands;
    row["far_mdi_indices"] = sample.mdi_indices;
}

inline void add_far_world_reporting(nlohmann::json& report, SampleRing& ring) {
    auto& block = report["far_world"];
    block["frames"] = nlohmann::json::array();
    nlohmann::json summary = {{"requested_mode", nlohmann::json::object()},
                              {"effective_mode", nlohmann::json::object()},
                              {"refusal", nlohmann::json::object()},
                              {"submission_refusal", nlohmann::json::object()},
                              {"suppressed_frames", 0},
                              {"unsettled_frames", 0}};
    FarRenderSample totals;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto& sample = ring.at(ring.first() + i);
        totals.session_ms += sample.far_render.session_ms;
        totals.wait_ms += sample.far_render.wait_ms;
        totals.pump_ms += sample.far_render.pump_ms;
        totals.submit_ms += sample.far_render.submit_ms;
        totals.mdi_commands += sample.far_render.mdi_commands;
        totals.mdi_indices += sample.far_render.mdi_indices;
        const auto& far_state = sample.far_world;
        auto tiers = nlohmann::json::array();
        for (std::size_t index = 0; index < far_state.tiers.size(); ++index) {
            const auto& t = far_state.tiers[index];
            tiers.push_back({{"tier", index + 1},
                             {"wanted", t.wanted},
                             {"settled", t.settled},
                             {"covering", t.covering},
                             {"building", t.building},
                             {"stuck_building", t.stuck_building},
                             {"oldest_building_age_frames", t.oldest_building_age_frames},
                             {"water_known_dry_tiles", t.water_known_dry_tiles},
                             {"water_wet_tiles", t.water_wet_tiles},
                             {"request_rejected", t.request_rejected},
                             {"budget_evicted", t.budget_evicted},
                             {"dispatched", t.dispatched},
                             {"completed", t.completed},
                             {"uploaded", t.uploaded},
                             {"rejected", t.rejected}});
        }
        block["frames"].push_back(
            {{"frame", sample.frame},
             {"requested_mode", far_state.requested_mode},
             {"effective_mode", far_state.effective_mode},
             {"refusal", far_state.refusal},
             {"submission_refusal", far_state.submission_refusal},
             {"suppressed", far_state.suppressed},
             {"coverage_settled", far_state.coverage_settled},
             {"streaming",
              {{"generation_pending", far_state.generation_pending},
               {"meshing_pending", far_state.meshing_pending},
               {"generation_outstanding", far_state.generation_outstanding},
               {"meshing_outstanding", far_state.meshing_outstanding},
               {"terrain_uploads_pending", far_state.terrain_uploads_pending}}},
             {"content_identity", std::to_string(far_state.content_identity)},
             {"authority_kind", far_state.authority_kind},
             {"world_epoch", far_state.world_epoch},
             {"committed_generation", far_state.committed_generation},
             {"serving_committed_generation", far_state.serving_committed_generation},
             {"serving_serial", far_state.serving_serial},
             {"target_serial", far_state.target_serial},
             {"manifest_fingerprint", std::to_string(far_state.manifest_fingerprint)},
             {"latest_target_ready", far_state.latest_target_ready},
             {"captured", far_state.captured},
             {"complete", far_state.complete},
             {"advancement_occurred", far_state.advancement_occurred},
             {"ladder_water_available", far_state.ladder_water_available},
             {"frame_upload", {{"horizon_refused", far_state.horizon_refused}}},
             {"tiers", std::move(tiers)},
             {"source_error", far_state.source_error},
             {"capture_error", far_state.capture_error},
             {"refresh_work", refresh_work_json(far_state.refresh_work)},
             {"settings",
              {{"gns_compiled", far_state.gns_compiled},
               {"active_regions", far_state.active_regions},
               {"water_cells_per_side", far_state.water_cells_per_side},
               {"grass_density_scale",
                far_state.grass_density_scale ? nlohmann::json(*far_state.grass_density_scale)
                                              : nlohmann::json(nullptr)}}}});
        for (const auto& [field, value] :
             {std::pair{"requested_mode", far_state.requested_mode},
              std::pair{"effective_mode", far_state.effective_mode},
              std::pair{"refusal", far_state.refusal},
              std::pair{"submission_refusal", far_state.submission_refusal}}) {
            auto& count = summary[field][value];
            count = count.is_null() ? 1 : count.get<std::size_t>() + 1;
        }
        summary["suppressed_frames"] =
            summary["suppressed_frames"].get<std::size_t>() + far_state.suppressed;
        summary["unsettled_frames"] =
            summary["unsettled_frames"].get<std::size_t>() + !far_frame_settled(far_state);
    }
    block["summary"] = std::move(summary);
    if (ring.size()) {
        nlohmann::json metrics;
        add_far_render_metrics(metrics, totals);
        for (const auto& [key, value] : metrics.items())
            report["avg"][key] = value.get<double>() / static_cast<double>(ring.size());
    }
}

inline void add_distributions(nlohmann::json& report, SampleRing& ring) {
    const std::array<const char*, 5> names = {
        "frame_wall_ms", "cpu_submit_ms", "present_ms", "gpu_frame_ms", "gpu_pass_sum_ms"};
    std::array<std::vector<double>, 5> metrics;
    std::array<std::vector<double>, kPassCount> passes;
    report["frame_samples"] = nlohmann::json::array();
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const auto& sample = ring.at(ring.first() + i);
        nlohmann::json row = {{"frame", sample.frame}, {"gpu_frame", sample.frame}};
        const std::array<std::optional<double>, 5> values = {
            sample.wall, sample.cpu, sample.present, sample.gpu, sample.passSum};
        for (std::size_t metric = 0; metric < names.size(); ++metric) {
            row[names[metric]] = optional_value(values[metric]);
            const auto& value = values[metric];
            if (value)
                metrics[metric].push_back(*value);
        }
        add_far_render_metrics(row, sample.far_render);
        const auto& stats = sample.instances;
        row["cpu_static_prop_ms"] = sample.prop_submit_ms;
        row["instance_candidates"] = stats.candidates;
        row["instance_indirect_calls"] = stats.indirect_calls;
        row["instance_direct_calls"] = stats.direct_calls;
        row["instance_culling"] = nullptr;
        if (stats.has_readback) {
            row["instance_culling"] = {{"source_frame", stats.source_frame},
                                       {"visible", stats.completed.visible},
                                       {"frustum_rejected", stats.completed.frustum},
                                       {"hiz_tested", stats.completed.tested},
                                       {"hiz_rejected", stats.completed.occluded}};
        }
        row["gpu_timer_unavailable"] = nlohmann::json::object();
        if (!sample.gpu)
            row["gpu_timer_unavailable"]["frame"] = sample.gpu_unavailable;
        for (std::size_t pass = 0; pass < kPassCount; ++pass) {
            if (sample.issued[pass] && !sample.passes[pass])
                row["gpu_timer_unavailable"][kPassNames[pass]] = sample.pass_unavailable[pass]
                                                                     ? sample.pass_unavailable[pass]
                                                                     : "unsupported_or_unresolved";
            row["passes"][kPassNames[pass]] = {{"issued", sample.issued[pass]},
                                               {"ms", optional_value(sample.passes[pass])}};
            const auto& value = sample.passes[pass];
            if (value)
                passes[pass].push_back(*value);
            else if (!sample.issued[pass] && sample.gpu)
                passes[pass].push_back(0.0); // known no dispatch, not an unavailable query
        }
        report["frame_samples"].push_back(std::move(row));
    }
    const auto mean = [&](const std::vector<double>& values) -> nlohmann::json {
        if (values.size() != ring.size() || values.empty())
            return nullptr;
        double sum = 0.0;
        for (const double value : values)
            sum += value;
        return sum / static_cast<double>(values.size());
    };
    for (std::size_t metric = 0; metric < names.size(); ++metric) {
        auto& block = report["distribution"][names[metric]];
        block = {{"unit", "ms"},
                 {"sample_count", metrics[metric].size()},
                 {"unavailable_count", ring.size() - metrics[metric].size()}};
        const std::array<const char*, 5> statistics = {"p50", "p95", "p99", "max", "mad"};
        if (metrics[metric].empty()) {
            for (const char* name : statistics)
                block[name] = nullptr;
        } else {
            const auto stats = summarize(metrics[metric]);
            for (std::size_t stat = 0; stat < statistics.size(); ++stat)
                block[statistics[stat]] = stats[stat];
        }
        report["avg"][names[metric]] = mean(metrics[metric]);
    }
    for (std::size_t pass = 0; pass < kPassCount; ++pass)
        report["avg_ms"][kPassNames[pass]] = mean(passes[pass]);
    report["avg_ms"]["total"] = report["avg"]["gpu_pass_sum_ms"];
    report["avg_ms"]["ssao_total"] =
        report["avg_ms"]["ssao"].is_number() && report["avg_ms"]["ssao_blur"].is_number()
            ? nlohmann::json(report["avg_ms"]["ssao"].get<double>() +
                             report["avg_ms"]["ssao_blur"].get<double>())
            : nlohmann::json(nullptr);
}

// Report-boundary serialization only: no JSON allocation during measured frames.
inline nlohmann::json workload_observation_json(const WorkloadObservation& record,
                                                const TransitionRecords& transitions) {
    nlohmann::json result = {{"tick", record.tick},
                             {"presentation_seconds", record.presentation_seconds},
                             {"frame", record.frame},
                             {"state", record.state},
                             {"ui_document", record.ui_document},
                             {"paused", record.paused},
                             {"region", record.region},
                             {"far_requested", record.far_requested},
                             {"far_effective", record.far_effective},
                             {"far_refusal", record.far_refusal},
                             {"underground", record.underground},
                             {"camera_in_air", record.camera_in_air},
                             {"foliage_build_generation", record.foliage_build_generation},
                             {"terrain_uploads", record.terrain_uploads},
                             {"stream_queue_depth", record.stream_queue_depth},
                             {"stream_generation_batches", record.stream_generation_batches},
                             {"stream_meshing_batches", record.stream_meshing_batches},
                             {"stream_pending_lod_chunks", record.stream_pending_lod_chunks},
                             {"stream_promotion_pending", record.stream_promotion_pending},
                             {"region_scheduler_fault", record.region_scheduler_fault},
                             {"terrain_upload_candidates", record.terrain_upload_candidates},
                             {"water_upload_candidates", record.water_upload_candidates},
                             {"foliage_pending", record.foliage_pending},
                             {"world_ready", record.world_ready},
                             {"settled", record.settled}};
    result["cave_requested"] =
        record.cave_requested ? nlohmann::json(*record.cave_requested) : nlohmann::json(nullptr);
    result["cave_effective"] =
        record.cave_effective ? nlohmann::json(*record.cave_effective) : nlohmann::json(nullptr);
    result["transitions"] = nlohmann::json::array();
    for (auto index = record.transitions_begin; index < record.transitions_end; ++index) {
        const auto& transition = transitions.at(index);
        result["transitions"].push_back(
            {{"region", transition.region}, {"from", transition.from}, {"to", transition.to}});
    }
    return result;
}

// Flush explicitly so buffered/partial output failures are visible to all three schemas.
inline bool write_render_benchmark(std::ostream& output, const nlohmann::json& report) {
    // Pretty-printing 18,000 five-tier rows can exceed the bounded capture reader.
    const bool long_traversal =
        report.contains("frame_samples") && report.at("frame_samples").size() == kMaxFrames;
    output << report.dump(long_traversal ? -1 : 2);
    output.flush();
    return static_cast<bool>(output);
}

inline bool write_render_benchmark(const std::filesystem::path& path,
                                   const nlohmann::json& report,
                                   bool binary) {
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
            return false;
    }
    std::ofstream output(path, binary ? std::ios::binary : std::ios::out);
    const bool written = write_render_benchmark(output, report);
    output.close();
    return written && static_cast<bool>(output);
}

inline nlohmann::json render_overrides(int argc, char** argv) {
    nlohmann::json result = nlohmann::json::object();
    // CLI options outside workload and window controls require an exact declaration.
    // Roots select file locations; --systems-config still requires a declaration.
    const std::vector<std::string> flags = {"--no-audio",
                                            "--auto-create-world",
                                            "--auto-enter-world",
                                            "--no-menu-backdrop",
                                            "--allow-software-renderer"};
    // Window visibility does not change benchmark pixels: --capture-size pins
    // and verifies the framebuffer independently. Like --window-mode below,
    // these controls belong to window metadata, not render overrides.
    constexpr std::array<std::string_view, 1> window_control_flags = {"--hidden-window"};
    const std::vector<std::string> options = {"--render-benchmark",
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
                                              "--window-mode"};
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto assignment = arg.find('=');
        const auto name = arg.substr(0, assignment);
        if (assignment == std::string::npos &&
            (std::find(flags.begin(), flags.end(), name) != flags.end() ||
             std::find(window_control_flags.begin(), window_control_flags.end(), name) !=
                 window_control_flags.end()))
            continue;
        const bool hasValue = assignment == std::string::npos && i + 1 < argc &&
                              std::string_view(argv[i + 1]).rfind("--", 0) != 0;
        if (std::find(options.begin(), options.end(), name) != options.end()) {
            if (hasValue)
                ++i;
            continue;
        }
        result["cli:" + name] = assignment != std::string::npos ? arg.substr(assignment + 1)
                                : hasValue                      ? std::string(argv[++i])
                                                                : "true";
    }
    for (const char* name : {"LUMIN_GL_DEBUG",
                             "LUMIN_RENDER_SCALE",
                             "LUMIN_TREE_IMPOSTORS",
                             "LUMIN_ATMOS",
                             "LUMIN_MOON",
                             "LUMIN_CLOUD_QUALITY",
                             "LUMIN_SSAO_QUALITY",
                             "LUMIN_MOON_WRAP_FLOOR",
                             "LUMIN_GRADE",
                             "LUMIN_CAVE_AO",
                             "LUMIN_SCENT_DECAL",
                             "LUMIN_TRACE_FIELDS",
                             "LUMIN_PERF_LEVERS_OFF",
                             "LUMIN_RHI",
                             "LUMIN_FRAME_SCAN_SETTLE",
                             "LUMINUMBRA_VISUAL_SWEEP",
                             "LUMINUMBRA_VISUAL_SWEEP_WINTER",
                             "LUMINUMBRA_ATMOS_MOTION_CAPTURE",
                             "LUMINUMBRA_JOB_THROTTLE"}) {
        if (const auto value = Core::ReadEnvironment(name))
            result[std::string("env:") + name] = *value;
    }
    return result;
}
} // namespace Luminumbra::Client::Measurement
