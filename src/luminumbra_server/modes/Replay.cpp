#include "../BalancedBodies.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "luminumbra_common/persistence/ReplacementOutputFile.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/replay/RegionScheduleTrace.h"
#include "luminumbra_common/systems/WeatherSystem.h"

#include <algorithm>
#include <optional>
#include <vector>

namespace fs = std::filesystem;

namespace {
// ---------------------------------------------------------------------------
//  session replay (LREC1). Recording is the desync-repro tool: a stream
// is (boot parameters + per-tick inputs + 30-tick world_hash checkpoints).
// Replay reboots from the header, feeds the recorded inputs, and verifies the
// live hashes against the recorded checkpoints -- the first mismatch localizes a
// desync to a tick and sub-hash. The ordinary headless mode keeps its empty
// records. Only the explicit body fixture selects the consumed input family.
//
// Determinism: recording must NOT perturb the simulation. The ReplayWriter
// buffers all records in memory and flushes to disk only at Finalize, so no
// IO sits on the tick path. Checkpoint hashing reuses ComputeWorldHash /
// ComputeWorldSubHashes (the same quiesce-then-snapshot the smoke does), which
// reads state without mutating it. Proof: the ReplayRoundtrip gate asserts the
// recorded run reaches the SAME 0eac465289e7c88b as the smoke (
// hash revision: was 2fa007951a21e140 before the `wind` sub-hash slot landed).
// ---------------------------------------------------------------------------

constexpr auto kCheckpointIntervalTicks =
    Luminumbra::Replay::kBodyCheckpointInterval; // one second at 30 Hz

const char* ReplayRefusalMessage(Luminumbra::Replay::ConfigurationRefusal reason) {
    if (reason == Luminumbra::Replay::ConfigurationRefusal::SimulationContentIdentityMismatch)
        return "simulation content identity mismatch";
    return "invalid preset or incompatible configuration identity";
}

// A failed automatic publication may retain an older complete generation.
// Presence (including an invalid/unreadable entry) is a refusal, never a clean miss.
bool ReplayFinalizationIncomplete(const std::string& path) {
    std::error_code error;
    const auto marker = fs::symlink_status(path + ".incomplete", error);
    return (error && error != std::errc::no_such_file_or_directory) ||
           marker.type() != fs::file_type::not_found;
}

// Captures a checkpoint record at the given tick from a booted runner. Uses the
// single-snapshot combined hash path (one settled-state read per checkpoint).
std::optional<Luminumbra::Replay::CheckpointRecord>
CaptureCheckpoint(std::uint64_t tick, Luminumbra::Server::ServerWorldRunner& runner) {
    Luminumbra::Replay::CheckpointRecord cp;
    cp.tick = tick;
    Luminumbra::Persistence::WorldStreamingStateSubHashes sub;
    try {
        runner.ComputeWorldHashAndSubHashes(cp.world_hash, sub);
    } catch (const Luminumbra::Persistence::AuthorityCaptureRefused& error) {
        LUMINUMBRA_CORE_ERROR("replay: authority hash capture refused at tick {} (status={})",
                              tick,
                              static_cast<int>(error.status()));
        return std::nullopt;
    }
    cp.terrain = sub.terrain;
    cp.water = sub.water;
    cp.entities = sub.entities;
    return cp;
}

std::optional<std::string> CaptureWorldHash(std::uint64_t tick,
                                            Luminumbra::Server::ServerWorldRunner& runner) {
    try {
        return runner.ComputeWorldHash();
    } catch (const Luminumbra::Persistence::AuthorityCaptureRefused& error) {
        LUMINUMBRA_CORE_ERROR("replay: authority hash capture refused at tick {} (status={})",
                              tick,
                              static_cast<int>(error.status()));
        return std::nullopt;
    }
}

// This adapter is also used during playback. The step may retry, but only
// the original sealed inputs are presented again.
bool AdvanceReplayTick(Luminumbra::Server::ServerWorldRunner& runner,
                       Luminumbra::Replay::BodyTickRecord* input,
                       Luminumbra::Server::ServerTickReport& report) {
    const auto run = [&] {
        report = runner.RunFixedTicks(1);
        return report.ticks_executed == 1 && !report.region_fault;
    };
    if (!input) {
        run();
        return true;
    }
    std::string error;
    if (Luminumbra::Replay::ConsumeBodyTick(*runner.Session(), *input, run, error) ==
        Luminumbra::Replay::BodyTickStatus::Refused) {
        LUMINUMBRA_CORE_ERROR("replay: refused tick {} at {}", input->tick, error);
        return false;
    }
    return true;
}

void WriteBodyInput(Luminumbra::Replay::ReplayWriter& writer,
                    const Luminumbra::Replay::BodyTickRecord& consumed) {
    writer.RecordInput(consumed.tick, Luminumbra::Replay::EncodeBodyTick(consumed));
}

} // namespace

int RunRecord(const ServerCliOptions& options, const Luminumbra::Replay::BodyRecording* bodies) {
    LUMINUMBRA_CORE_INFO("Headless server RECORD (LREC1): preset={} seed={} ticks={} -> {}",
                         options.preset,
                         options.seed,
                         options.ticks,
                         options.record_path);

    if (const auto refusal = ScheduledWorkloadRefusal(options); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("record: {}", refusal);
        return 1;
    }

    // Do not clear another recorder's failure marker or silently supersede it.
    if (ReplayFinalizationIncomplete(options.record_path)) {
        LUMINUMBRA_CORE_ERROR("record: destination has an incomplete recording");
        return 1;
    }

    // Keep CLI recording/finalization within the reader's one-million-record
    // admission budget. Empty inputs and fixed-size hashes also bound the buffer
    // and optional region trace; reject before boot or any output allocation.
    const auto record_limit = Luminumbra::Replay::ReplayReadLimits{}.records;
    const auto checkpoints = options.ticks / kCheckpointIntervalTicks +
                             (options.ticks % kCheckpointIntervalTicks != 0 ? 1u : 0u);
    if (options.ticks > record_limit || checkpoints > record_limit - options.ticks ||
        options.avatars < 0 ||
        options.avatars >
            static_cast<int>(Luminumbra::world::AuthorityBootDescriptor::kMaxAvatars)) {
        LUMINUMBRA_CORE_ERROR("record: requested workload exceeds replay admission budget");
        return 1;
    }

    Luminumbra::Server::ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.world_id.clear();
    config.world_name = "Replay Record";
    config.autosave_interval_ticks = 0; // no autosave noise during recording
    if (!Luminumbra::Server::UseDurableBodies(config))
        return 1;

    std::optional<Luminumbra::Replay::BodyReplayBoot> body_boot;
    if (bodies) {
        if (options.weather_schedule || !options.ticks || options.seed.empty() || !bodies->input ||
            bodies->roster.size() > Luminumbra::Replay::kBodyReplayOwners ||
            options.ticks > Luminumbra::Replay::ReplayReadLimits{}.field_bytes /
                                (Luminumbra::Replay::kMaxBodyTickBytes + 1024))
            return 1;
        const auto base = Luminumbra::Server::ServerWorldRunner::DescribeReplayBoot(config);
        body_boot =
            Luminumbra::Replay::MakeBodyReplayBoot(base.authority_rules_revision, bodies->roster);
        if (Luminumbra::Replay::EncodeBodyBoot(*body_boot).empty() ||
            base.avatar_count != 0) // One recording holds one body roster.
            return 1;
    }

    Luminumbra::Server::ThrowawaySaveDirGuard save_cleanup;
    const bool owner_continuation = !config.weather_schedule;
    Luminumbra::Server::ServerWorldRunner runner(std::move(config),
                                                 {.owner_continuation = owner_continuation});
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("record: session failed to boot");
        return 1;
    }
    save_cleanup.Arm(runner.Session()->GetWorldSaveDir());

    if (bodies &&
        (!body_boot.has_value() || !Luminumbra::Replay::InstallBodyReplay(
                                       *runner.Session(), *body_boot, bodies->reverse_storage)))
        return 1;
    auto header = runner.CaptureReplayHeader();
    const auto start_hash = CaptureWorldHash(0, runner);
    if (!start_hash) {
        return 1;
    }
    header.start_world_hash = *start_hash;
    Luminumbra::Replay::RegionScheduleTrace schedule_trace;
    Luminumbra::Replay::ReplayWriter writer;
    if (!writer.Open(options.record_path, header)) {
        LUMINUMBRA_CORE_ERROR("record: cannot open replay stream '{}'", options.record_path);
        return 1;
    }

    std::optional<Luminumbra::Replay::BodyTickRecord> sealed;
    const std::vector<std::uint8_t> empty_inputs;
    std::uint64_t executed = 0;
    // At most one retry per requested input, across the whole run.
    const std::uint64_t max_preparation_retries = options.ticks;
    std::uint64_t preparation_retries = 0;
    while (executed < options.ticks) {
        if (bodies && !sealed)
            sealed = bodies->input(executed + 1);
        Luminumbra::Server::ServerTickReport step;
        if (!AdvanceReplayTick(runner, sealed ? &*sealed : nullptr, step))
            return 1;
        executed += step.ticks_executed;
        if (step.region_fault) {
            LUMINUMBRA_CORE_ERROR(
                "record: region scheduler fault at tick {}: {}; recording aborted",
                executed,
                step.region_fault_message);
            return 1;
        }
        if (step.ticks_executed == 0 && !step.region_fault &&
            preparation_retries < max_preparation_retries) {
            ++preparation_retries;
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            continue;
        }
        if (step.ticks_executed == 0) {
            LUMINUMBRA_CORE_ERROR("record: tick {} did not advance", executed + 1);
            return 1;
        }
        // Publish this input once, only after the simulation consumed its tick.
        if (sealed) {
            WriteBodyInput(writer, *sealed);
            sealed.reset();
        } else {
            writer.RecordInput(executed, empty_inputs);
        }
        if (runner.Session()->ActiveRegionsEnabled())
            schedule_trace.emplace_back(executed, runner.Session()->GetRegionSchedule().digest);
        if ((executed % kCheckpointIntervalTicks) == 0) {
            const auto checkpoint = CaptureCheckpoint(executed, runner);
            if (!checkpoint) {
                return 1;
            }
            writer.RecordCheckpoint(*checkpoint);
        }
    }

    // Authenticate positive off-cadence runs without changing the bytes
    // or checkpoint cadence of existing 30/90-tick recordings.
    if (executed != 0 && (executed % kCheckpointIntervalTicks) != 0) {
        const auto checkpoint = CaptureCheckpoint(executed, runner);
        if (!checkpoint) {
            return 1;
        }
        writer.RecordCheckpoint(*checkpoint);
    }

    const auto final_hash = CaptureWorldHash(executed, runner);
    if (!final_hash) {
        return 1;
    }
    const auto* trace = runner.Session()->ActiveRegionsEnabled() ? &schedule_trace : nullptr;
    Luminumbra::Replay::ReplayFinalization publication(
        options.record_path, "Incomplete replay: CLI finalization failed\n");
    if (!publication.ready() || !writer.Finalize(executed, trace) || !publication.Complete()) {
        LUMINUMBRA_CORE_ERROR("record: failed to finalize replay pair '{}': {}",
                              options.record_path,
                              trace
                                  ? "cannot publish replay or region schedule trace"
                                  : "cannot remove stale region schedule trace or publish replay");
        return 1;
    }

    const fs::path save_dir = runner.Session()->GetWorldSaveDir();
    runner.Shutdown();
    if (!save_dir.empty()) {
        std::error_code ec;
        fs::remove_all(save_dir, ec);
    }

    LUMINUMBRA_CORE_INFO(
        "record: wrote {} ({} ticks, {} input records, {} checkpoints, end_hash={})",
        options.record_path,
        executed,
        writer.InputRecordCount(),
        writer.CheckpointRecordCount(),
        *final_hash);
    return 0;
}

int RunRecord(const ServerCliOptions& options) {
    return RunRecord(options, nullptr);
}

int RunReplay(const ServerCliOptions& options) {
    LUMINUMBRA_CORE_INFO("Headless server REPLAY (LREC1): {}", options.replay_path);

    auto pair_guard =
        std::make_unique<Luminumbra::Persistence::ReplayPairReadGuard>(options.replay_path);
    if (!pair_guard->is_open()) {
        LUMINUMBRA_CORE_ERROR("replay: cannot recover replay pair '{}'", options.replay_path);
        return 1;
    }
    if (ReplayFinalizationIncomplete(options.replay_path)) {
        LUMINUMBRA_CORE_ERROR("replay: recording finalization is incomplete");
        return 1;
    }
    auto contents = Luminumbra::Replay::ReadReplay(options.replay_path);
    if (!contents.has_value()) {
        LUMINUMBRA_CORE_ERROR("replay: '{}' is invalid or has an unsupported LREC1 version; "
                              "requires v3 resolved preset identity",
                              options.replay_path);
        return 1;
    }
    if (contents->truncated || !contents->trailer_present) {
        LUMINUMBRA_CORE_ERROR("replay: stream '{}' is truncated (no valid trailer)",
                              options.replay_path);
        return 1;
    }
    if (Luminumbra::Replay::ElidedVersion(contents->header.version) ||
        contents->elided_through_tick != 0) {
        LUMINUMBRA_CORE_ERROR("replay: '{}' is a diagnostic suffix; inputs through tick {} "
                              "were elided (prefix digest={:016x}); cannot replay from seed",
                              options.replay_path,
                              contents->elided_through_tick,
                              contents->elided_prefix_digest);
        return 1;
    }

    const Luminumbra::Replay::ReplayHeader& header = contents->header;
    // Refuse a version / engine mismatch loudly (Factorio replays break silently
    // across versions; we refuse instead -- research Area 2 takeaway 8).
    const std::string engine_now(luminumbra::core::GetEngineVersionString());
    if (!Luminumbra::Replay::PlaybackVersion(header.version)) {
        LUMINUMBRA_CORE_ERROR("replay: unsupported LREC version {}", header.version);
        return 1;
    }

    // Mode admission precedes configuration resolution and session startup.
    // The generic stream still accepts foreign engines and opaque/sparse inputs.
    if (header.engine_version != engine_now) {
        LUMINUMBRA_CORE_ERROR("replay: engine mismatch: recorded='{}' running='{}'",
                              header.engine_version,
                              engine_now);
        return 1;
    }
    const bool body_replay = header.version == Luminumbra::Replay::kLrec1BodyVersion;
    if (contents->inputs.size() != contents->tick_count) {
        LUMINUMBRA_CORE_ERROR("replay: expected exactly one empty input per tick");
        return 1;
    }
    // Bounded by the parsed input count, not an untrusted trailer tick count.
    // Validate once in O(inputs); the empty-input tick path needs no lookup.
    std::uint64_t admitted_inputs = 0;
    for (const auto& input : contents->inputs) {
        if (body_replay) {
            // ReadReplay validated every grant, gap and decision against the pinned roster.
            ++admitted_inputs;
            continue;
        }
        if (input.tick != admitted_inputs + 1 || !input.inputs.empty()) {
            LUMINUMBRA_CORE_ERROR("replay: unsupported input at tick {}: expected empty tick {}",
                                  input.tick,
                                  admitted_inputs + 1);
            return 1;
        }
        ++admitted_inputs;
    }
    const auto* terminal =
        contents->tick_count == 0
            ? nullptr
            : Luminumbra::Replay::FindCheckpoint(*contents, contents->tick_count);
    if (contents->tick_count != 0 && terminal == nullptr) {
        LUMINUMBRA_CORE_ERROR("replay: missing authenticated terminal checkpoint at tick {}; "
                              "older positive recordings without one cannot be replayed",
                              contents->tick_count);
        return 1;
    }

    // Boot the session from the header parameters (mirror ServerWorldRunnerConfig).
    if (const auto refusal = ScheduledWorkloadRefusal(options, header); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("replay: {}", refusal);
        return 1;
    }
    if (const auto refusal = ReplayPackageRefusal(options, header); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("replay: {}", refusal);
        return 1;
    }
    Luminumbra::Replay::ConfigurationRefusal refusal{};
    // The shared runner resolver owns the frozen v1 world fields. Its exact
    // comparison still applies after independent admission of the v2 extension.
    auto world_header = header;
    const auto* bodies = header.BodyBoot();
    if (body_replay) {
        // One recording holds one body roster: sealed bodies or a host's avatars.
        if (!bodies || !world_header.authority_boot.has_value() ||
            world_header.authority_boot->avatar_count != 0)
            return 1;
        world_header.version = Luminumbra::Replay::kLrec1BootVersion;
        world_header.authority_boot->bodies.reset();
    }
    auto config = ReplayRunnerConfigFrom(options, world_header, &refusal);
    if (!config) {
        LUMINUMBRA_CORE_ERROR("replay: {}", ReplayRefusalMessage(refusal));
        return 1;
    }
    if (!Luminumbra::Server::UseDurableBodies(*config))
        return 1;
    Luminumbra::Replay::RegionScheduleTrace schedule_trace;
    const auto admit_trace = [&](bool enabled) {
        if (enabled) {
            std::string error;
            if (!Luminumbra::Replay::ReadRegionScheduleTrace(
                    options.replay_path, contents->tick_count, schedule_trace, error)) {
                LUMINUMBRA_CORE_ERROR("replay: {}", error);
                return false;
            }
        } else if (fs::exists(options.replay_path + ".regions.json")) {
            LUMINUMBRA_CORE_ERROR(
                "replay: incompatible configuration: region trace requires sim.active_regions");
            return false;
        }
        return true;
    };
    constexpr auto regions = static_cast<std::size_t>(luminumbra::core::SysKey::SimActiveRegions);
    if (body_replay && (!header.authority_boot.has_value() ||
                        !admit_trace(header.authority_boot->system_gates[regions] != 0)))
        return 1;
    Luminumbra::Server::ThrowawaySaveDirGuard save_cleanup;
    Luminumbra::Server::ServerWorldRunner runner(
        std::move(*config), {.owner_continuation = header.authority_boot.has_value()});
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("replay: session failed to boot from header: {}",
                              runner.GetBootError());
        return 1;
    }
    save_cleanup.Arm(runner.Session()->GetWorldSaveDir());
    if (const auto changed = RecordedContentRefusal(*runner.Session(), header); !changed.empty()) {
        LUMINUMBRA_CORE_ERROR("replay: {}", changed);
        return 1;
    }

    if (bodies && !Luminumbra::Replay::InstallBodyReplay(*runner.Session(), *bodies))
        return 1;

    if (!Luminumbra::Replay::ConfigurationMatches(header,
                                                  runner.Session()->SystemConfigIdentity(),
                                                  runner.Session()->PresetContentHash(),
                                                  &refusal)) {
        LUMINUMBRA_CORE_ERROR("replay: {}", ReplayRefusalMessage(refusal));
        return 1;
    }

    if (!body_replay && !admit_trace(runner.Session()->ActiveRegionsEnabled()))
        return 1;
    if (body_replay && runner.CaptureReplayHeader().authority_boot != header.authority_boot)
        return 1;

    pair_guard.reset(); // Both inputs are owned before releasing publication.

    // The post-boot hash must match the recorded start_world_hash, else the boot
    // parameters or worldgen drifted before tick 1 (a tick-0 divergence).
    const auto start_hash = CaptureWorldHash(0, runner);
    if (!start_hash) {
        return 1;
    }
    const std::string live_start = *start_hash;
    const bool start_match = (live_start == header.start_world_hash);

    // Drive the recorded ticks. At each checkpoint, compare live vs recorded.
    bool diverged = false;
    std::uint64_t divergence_tick = 0;
    std::string divergence_section;
    std::optional<Luminumbra::Replay::CheckpointRecord> observed;
    std::optional<Luminumbra::Replay::BodySourceTick> ai_mismatch;
    std::string expected_hash;
    std::string actual_hash;
    std::uint64_t checkpoints_verified = 0;

    std::uint64_t executed = 0;
    // Bound retries by admitted inputs, never an unauthenticated trailer.
    const std::uint64_t max_preparation_retries = admitted_inputs;
    std::uint64_t preparation_retries = 0;
    // Recordings keep checkpoints in recorded order. A stable tick index keeps
    // the first recorded checkpoint for a tick and visits each one at most once.
    std::vector<const Luminumbra::Replay::CheckpointRecord*> checkpoint_order;
    checkpoint_order.reserve(contents->checkpoints.size());
    for (const auto& record : contents->checkpoints) {
        checkpoint_order.push_back(&record);
    }
    std::stable_sort(checkpoint_order.begin(),
                     checkpoint_order.end(),
                     [](const auto* lhs, const auto* rhs) { return lhs->tick < rhs->tick; });
    auto checkpoint = checkpoint_order.cbegin();
    if (!start_match) {
        diverged = true;
        divergence_tick = 0;
        divergence_section = "world_hash";
        expected_hash = header.start_world_hash;
        actual_hash = live_start;
    }

    while (!diverged && executed < contents->tick_count) {
        const std::uint64_t next_tick = executed + 1;
        Luminumbra::Replay::BodyTickRecord body_input;
        const auto& input = contents->inputs[static_cast<std::size_t>(executed)];
        if (body_replay && !Luminumbra::Replay::DecodeBodyTick(input.inputs, body_input))
            return 1;
        Luminumbra::Server::ServerTickReport step;
        if (!AdvanceReplayTick(runner, body_replay ? &body_input : nullptr, step))
            return 1;
        executed += step.ticks_executed;
        if (step.region_fault) {
            LUMINUMBRA_CORE_ERROR("replay: region scheduler fault at tick {}: {}",
                                  executed,
                                  step.region_fault_message);
            runner.Shutdown();
            return 1;
        }
        if (step.ticks_executed == 0 && !step.region_fault &&
            preparation_retries < max_preparation_retries) {
            ++preparation_retries;
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            continue;
        }
        if (step.ticks_executed == 0) {
            LUMINUMBRA_CORE_ERROR("replay: tick {} did not advance", next_tick);
            runner.Shutdown();
            return 1;
        }

        if (body_replay && Luminumbra::Replay::EncodeBodyTick(body_input) != input.inputs) {
            Luminumbra::Replay::BodyTickRecord expected;
            if (!Luminumbra::Replay::DecodeBodyTick(input.inputs, expected))
                return 1;
            diverged = true;
            divergence_tick = executed;
            divergence_section = "body_input";
            for (std::size_t i = 0; i < expected.sources.size(); ++i) {
                const auto& source = expected.sources[i];
                if (source.ai_digest != body_input.sources[i].ai_digest) {
                    divergence_section = "ai_digest";
                    ai_mismatch = source;
                    expected_hash = std::to_string(source.ai_digest);
                    actual_hash = std::to_string(body_input.sources[i].ai_digest);
                    LUMINUMBRA_CORE_ERROR("replay: AI mismatch at tick {} source {} body {}",
                                          executed,
                                          source.source,
                                          source.key.id);
                    break;
                }
            }
            break;
        }

        if (runner.Session()->ActiveRegionsEnabled() &&
            runner.Session()->GetRegionSchedule().digest !=
                schedule_trace.at(static_cast<std::size_t>(executed - 1)).second) {
            diverged = true;
            divergence_tick = executed;
            divergence_section = "region_schedule";
            expected_hash = schedule_trace.at(static_cast<std::size_t>(executed - 1)).second;
            actual_hash = runner.Session()->GetRegionSchedule().digest;
            break;
        }

        if ((executed % kCheckpointIntervalTicks) == 0 || executed == contents->tick_count) {
            while (checkpoint != checkpoint_order.cend() && (*checkpoint)->tick < executed) {
                ++checkpoint;
            }
            const auto* recorded =
                checkpoint != checkpoint_order.cend() && (*checkpoint)->tick == executed
                    ? *checkpoint
                    : nullptr;
            if (recorded == nullptr) {
                LUMINUMBRA_CORE_ERROR("replay: missing recorded checkpoint at tick {}", executed);
                runner.Shutdown();
                return 1;
            }
            const auto live = CaptureCheckpoint(executed, runner);
            if (!live) {
                return 1;
            }
            // Compare top-level hash, then localize via authoritative sub-hashes.
            if (live->world_hash != recorded->world_hash || live->terrain != recorded->terrain ||
                live->water != recorded->water || live->entities != recorded->entities) {
                diverged = true;
                divergence_tick = executed;
                if (body_replay)
                    observed = *live;
                expected_hash = recorded->world_hash;
                actual_hash = live->world_hash;
                if (live->terrain != recorded->terrain) {
                    divergence_section = "terrain";
                } else if (live->water != recorded->water) {
                    divergence_section =
                        Luminumbra::WaterHashDifferenceSection(live->water, recorded->water);
                } else if (live->entities != recorded->entities) {
                    divergence_section = "entities";
                } else {
                    // Authoritative sub-hashes all match but the top-level hash
                    // differs -> the divergence is in the mesh (derived render
                    // artifact) or another non-authoritative component.
                    divergence_section = "world_hash";
                }
                break;
            }
            ++checkpoints_verified;
        }
    }

    const auto end_hash =
        diverged ? std::optional<std::string>(actual_hash) : CaptureWorldHash(executed, runner);
    if (!end_hash) {
        return 1;
    }
    const std::string live_end = *end_hash;
    // Zero ticks are authenticated by the existing boot hash; positive
    // runs must have verified the terminal checkpoint, including off cadence.
    const bool end_hash_match =
        !diverged && live_end == (terminal ? terminal->world_hash : header.start_world_hash);

    const fs::path save_dir = runner.Session()->GetWorldSaveDir();
    runner.Shutdown();
    if (!save_dir.empty()) {
        std::error_code ec;
        fs::remove_all(save_dir, ec);
    }

    if (diverged) {
        // Write the divergence artifact (JSON: tick, expected/actual per section).
        const Luminumbra::Replay::CheckpointRecord* recorded =
            Luminumbra::Replay::FindCheckpoint(*contents, divergence_tick);
        nlohmann::json artifact{
            {"schema", "luminumbra.replay_divergence.v1"},
            {"generated_by", "luminumbra_server_app --replay ()"},
            {"replay_path", options.replay_path},
            {"diverged", true},
            {"divergence_tick", divergence_tick},
            {"divergence_section", divergence_section},
            {"expected_world_hash", expected_hash},
            {"actual_world_hash", actual_hash},
            {"checkpoints_verified_before_divergence", checkpoints_verified},
            {"tick_count", contents->tick_count},
        };
        if (ai_mismatch) {
            artifact["source"] = ai_mismatch->source;
            artifact["body"] = {{"kind", static_cast<unsigned>(ai_mismatch->key.kind)},
                                {"id", ai_mismatch->key.id},
                                {"generation", ai_mismatch->key.generation}};
            artifact["ai_digest"] = {{"expected", expected_hash}, {"actual", actual_hash}};
        } else if (recorded != nullptr) {
            artifact["sections"] = {
                {"world_hash", {{"expected", recorded->world_hash}, {"actual", actual_hash}}},
                {"terrain", {{"expected", recorded->terrain}}},
                {"water", {{"expected", recorded->water}}},
                {"entities", {{"expected", recorded->entities}}},
            };
            if (observed) {
                artifact["sections"]["terrain"]["actual"] = observed->terrain;
                artifact["sections"]["water"]["actual"] = observed->water;
                artifact["sections"]["entities"]["actual"] = observed->entities;
            }
        }
        if (!options.artifact_path.empty()) {
            const fs::path artifact_path(options.artifact_path);
            std::error_code ec;
            if (artifact_path.has_parent_path()) {
                fs::create_directories(artifact_path.parent_path(), ec);
            }
            std::ofstream out(artifact_path);
            // The divergence still returns 1 below; a failed write must not hide its log line.
            if (Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
                LUMINUMBRA_CORE_INFO("replay divergence artifact written: {}",
                                     options.artifact_path);
            }
        }
        LUMINUMBRA_CORE_ERROR(
            "replay DIVERGED at tick {} (section={}): expected world_hash={} actual={} "
            "({} checkpoints verified before divergence)",
            divergence_tick,
            divergence_section,
            expected_hash,
            actual_hash,
            checkpoints_verified);
        return 1;
    }

    // Clean completion: write the replay (success) artifact.
    nlohmann::json artifact{
        {"schema", "luminumbra.replay_roundtrip.v1"},
        {"generated_by", "luminumbra_server_app --replay ()"},
        {"replay_path", options.replay_path},
        {"diverged", false},
        {"engine_version", header.engine_version},
        {"replayed_engine_version", engine_now},
        {"preset", header.preset},
        {"seed", header.seed_string},
        {"tick_rate_hz", header.tick_rate_hz},
        {"start_world_hash", header.start_world_hash},
        {"start_world_hash_match", start_match},
        {"ticks_replayed", executed},
        {"tick_count", contents->tick_count},
        {"checkpoints_verified", checkpoints_verified},
        {"input_records", contents->inputs.size()},
        {"end_world_hash", live_end},
        {"end_hash_match", end_hash_match},
        {"passed", start_match && end_hash_match && executed == contents->tick_count},
    };

    if (!options.artifact_path.empty()) {
        const fs::path artifact_path(options.artifact_path);
        std::error_code ec;
        if (artifact_path.has_parent_path()) {
            fs::create_directories(artifact_path.parent_path(), ec);
        }
        std::ofstream out(artifact_path);
        if (!Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
            return 1;
        }
        LUMINUMBRA_CORE_INFO("replay roundtrip artifact written: {}", options.artifact_path);
    }

    const bool passed = start_match && end_hash_match && executed == contents->tick_count;
    if (!passed) {
        LUMINUMBRA_CORE_ERROR("replay FAILED: start_match={} end_match={} ticks={}/{}",
                              start_match,
                              end_hash_match,
                              executed,
                              contents->tick_count);
        return 1;
    }
    LUMINUMBRA_CORE_INFO(
        "replay passed: {} ticks, {} checkpoints verified, end_hash={} matches recording",
        executed,
        checkpoints_verified,
        live_end);
    return 0;
}

//  ReplayDivergence gate fixture: read an LREC1 stream and rewrite it
// with ONE checkpoint's world_hash + authoritative sub-hashes corrupted, so a
// replay of the mutated stream MUST diverge at exactly that checkpoint. This is
// the least-hacky mutation: it parses the real stream (no fragile byte-offset
// math) and re-emits it with one record altered, proving the oracle is not
// vacuous -- a tampered stream is caught at the FIRST checkpoint after the edit.
int RunMutateReplayFixture(const ServerCliOptions& options) {
    LUMINUMBRA_CORE_INFO("Replay fixture mutation: {} -> (corrupt one checkpoint)",
                         options.mutate_replay_fixture);

    Luminumbra::Replay::ReplayWriter writer;
    auto contents = writer.OpenForReplacement(options.mutate_replay_fixture);
    if (!contents.has_value()) {
        LUMINUMBRA_CORE_ERROR("mutate: '{}' is not a valid LREC1 stream",
                              options.mutate_replay_fixture);
        return 1;
    }
    if (contents->truncated || !contents->trailer_present) {
        LUMINUMBRA_CORE_ERROR("mutate: stream '{}' is truncated (no valid trailer)",
                              options.mutate_replay_fixture);
        return 1;
    }
    if (contents->elided_through_tick != 0) {
        LUMINUMBRA_CORE_ERROR("mutate: diagnostic suffix cannot be rewritten as a full replay");
        return 1;
    }
    if (contents->checkpoints.empty()) {
        LUMINUMBRA_CORE_ERROR("mutate: stream has no checkpoints to corrupt");
        return 1;
    }

    // Re-emit the stream with the FIRST checkpoint's hashes flipped to a value
    // that cannot occur (prefix "dead"), guaranteeing a mismatch there.
    for (const auto& input : contents->inputs) {
        writer.RecordInput(input.tick, input.inputs);
    }
    const std::uint64_t target_tick = contents->checkpoints.front().tick;
    for (auto cp : contents->checkpoints) {
        if (cp.tick == target_tick) {
            cp.world_hash = "dead" + cp.world_hash.substr(4);
            cp.terrain = "dead" + cp.terrain.substr(4);
        }
        writer.RecordCheckpoint(cp);
    }
    if (!writer.Finalize(contents->tick_count)) {
        LUMINUMBRA_CORE_ERROR("mutate: failed to finalize mutated stream");
        return 1;
    }
    LUMINUMBRA_CORE_INFO("mutate: corrupted checkpoint at tick {} in {}",
                         target_tick,
                         options.mutate_replay_fixture);
    return 0;
}
