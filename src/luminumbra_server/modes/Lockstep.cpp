#include "../BalancedBodies.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

#include <algorithm>
#include <array>

namespace fs = std::filesystem;

namespace {
// ---------------------------------------------------------------------------
//  lockstep transport: in-process loopback drive of BOTH peers (the gate
// path -- no sockets/ports). Each peer owns a ServerWorldRunner stepping the same
// world (same seed/preset => identical hashes); the host is the sim authority and
// both exchange world_hash + sub-hashes at the 30-tick cadence (the LREC1 checkpoint
// cadence). The adaptive horizon is HASH-NEUTRAL: it only decides WHEN a tick runs,
// never WHAT it computes, so the canonical 90-tick hash 0eac465289e7c88b is unchanged
// by lockstep ( hash revision: was 2fa007951a21e140 pre-wind-slot).
//
// Fault injection (LockstepFaultInjection gate):
//  - delay_input N: peer 1 withholds its (empty) input for the first N agreed ticks,
//    a DELAYED+DROPPED-then-released input; the horizon must ABSORB it (no desync).
//  - corrupt_tick T: peer 1's captured hashes corrupt from tick T (a real STATE
//    divergence); the oracle must HALT + dump the LREC1 at exactly T.
// ---------------------------------------------------------------------------

// Per-peer context the LockstepHooks' void* user points at. Owns the runner and the
// fault-injection state for THIS peer.
struct LockstepPeerContext {
    Luminumbra::Server::ServerWorldRunner* runner = nullptr;
    std::uint32_t client_id = 0;
    // Fault injection (peer 1 only): withhold inputs for the first `delay_input_ticks`
    // ticks, and corrupt captured hashes from `corrupt_from_tick` (0 = never).
    std::uint64_t corrupt_from_tick = 0;
    const Luminumbra::Replay::BodyRecording* bodies = nullptr;
    std::uint64_t final_tick = 0;
};

std::vector<std::uint8_t> LockstepCollectInput(std::uint64_t tick, void* user) {
    const auto& ctx = *static_cast<LockstepPeerContext*>(user);
    // Lockstep may pre-schedule beyond the finite fixture workload.
    if (!ctx.bodies || tick > ctx.final_tick)
        return {};
    const auto* boot = Luminumbra::Replay::BodyBootOf(*ctx.runner->Session());
    const auto source = Luminumbra::Net::LockstepBodySource(*boot, ctx.client_id == 0);
    auto contribution = ctx.bodies->input(tick);
    std::erase_if(contribution.sources,
                  [source](const auto& input) { return input.source != source; });
    if (contribution.sources.size() != 1 || contribution.tick != tick)
        return {};
    auto& input = contribution.sources.front();
    // Prediction has no authority over gap duration or late-edge outcomes.
    input.gap_run = input.commands.empty() || input.commands.back().tick < tick ? 1 : 0;
    return Luminumbra::Replay::EncodeBodyTick(contribution);
}

bool LockstepApplyStep(Luminumbra::Replay::BodyTickRecord& record, void* user) {
    auto& runner = *static_cast<LockstepPeerContext*>(user)->runner;
    std::string error;
    const auto status = Luminumbra::Replay::ConsumeBodyTick(
        *runner.Session(),
        record,
        [&] {
            const auto step = runner.RunFixedTicks(1);
            return step.ticks_executed == 1 && !step.region_fault;
        },
        error);
    return status == Luminumbra::Replay::BodyTickStatus::Consumed;
}

const std::string* LockstepRegionScheduleDigest(void* user) {
    const auto* ctx = static_cast<LockstepPeerContext*>(user);
    const auto* session = ctx->runner->Session();
    return session->ActiveRegionsEnabled() ? &session->GetRegionSchedule().digest : nullptr;
}

bool LockstepApplyStep(std::uint64_t /*tick*/,
                       const std::vector<std::uint8_t>& /*merged*/,
                       void* user) {
    auto* ctx = static_cast<LockstepPeerContext*>(user);
    const auto step = ctx->runner->RunFixedTicks(1);
    return step.ticks_executed == 1 && !step.region_fault;
}

void LockstepCaptureHashes(std::uint64_t tick, Luminumbra::Net::HashMsg& out, void* user) {
    auto* ctx = static_cast<LockstepPeerContext*>(user);
    Luminumbra::Persistence::WorldStreamingStateSubHashes sub;
    ctx->runner->ComputeWorldHashAndSubHashes(out.world_hash, sub);
    out.terrain = sub.terrain;
    out.water = sub.water;
    out.entities = sub.entities;
    // Fault injection: deliberately corrupt this peer's authoritative hashes from
    // corrupt_from_tick so the oracle MUST detect a divergence (prove it is not vacuous).
    if (ctx->corrupt_from_tick != 0 && tick >= ctx->corrupt_from_tick) {
        out.terrain = "dead" + out.terrain.substr(4);
        out.world_hash = "dead" + out.world_hash.substr(4);
    }
    out.tick = tick;
}

} // namespace

int RunLockstepLoopback(const ServerCliOptions& options,
                        const Luminumbra::Replay::BodyRecording* bodies) {
    LUMINUMBRA_CORE_INFO("Headless server LOCKSTEP loopback: preset={} seed={} ticks={} "
                         "delay_input={} corrupt_tick={}",
                         options.preset,
                         options.seed,
                         options.ticks,
                         options.lockstep_delay_input,
                         options.lockstep_corrupt_tick);

    if (const auto refusal = ScheduledWorkloadRefusal(options); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("lockstep: {}", refusal);
        return 1;
    }

    if (options.avatars < 0 ||
        options.avatars >
            static_cast<int>(Luminumbra::world::AuthorityBootDescriptor::kMaxAvatars)) {
        LUMINUMBRA_CORE_ERROR("lockstep: avatar roster exceeds replay boot bound");
        return 1;
    }

    std::optional<Luminumbra::Replay::BodyReplayBoot> boot;
    if (bodies) {
        if (!bodies->input || options.weather_schedule || !options.ticks || options.seed.empty() ||
            options.ticks > Luminumbra::Replay::ReplayReadLimits{}.records ||
            bodies->roster.size() > Luminumbra::Replay::kBodyReplayOwners)
            return 1;
        const auto base =
            Luminumbra::Server::ServerWorldRunner::DescribeReplayBoot(RunnerConfigFrom(options));
        boot =
            Luminumbra::Replay::MakeBodyReplayBoot(base.authority_rules_revision, bodies->roster);
        if (Luminumbra::Replay::EncodeBodyBoot(*boot).empty() ||
            !Luminumbra::Net::LockstepBodySource(*boot, true) ||
            base.avatar_count != 0) // One recording holds one body roster.
            return 1;
    }

    // Two runners: host (client 0) + the one remote (client 1). Same seed/preset => the
    // two worlds tick identically and their hashes agree at every cadence.
    auto make_runner =
        [&](const char* name) -> std::unique_ptr<Luminumbra::Server::ServerWorldRunner> {
        Luminumbra::Server::ServerWorldRunnerConfig cfg = RunnerConfigFrom(options);
        cfg.world_id.clear();
        cfg.world_name = name;
        cfg.autosave_interval_ticks = 0;
        if (!Luminumbra::Server::UseDurableBodies(cfg))
            return nullptr;
        return std::make_unique<Luminumbra::Server::ServerWorldRunner>(
            std::move(cfg),
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation =
                                                            !options.weather_schedule});
    };
    Luminumbra::Server::ThrowawaySaveDirGuard host_cleanup;
    Luminumbra::Server::ThrowawaySaveDirGuard peer_cleanup;
    auto host_runner = make_runner("Lockstep Host");
    auto peer_runner = make_runner("Lockstep Peer");
    if (!host_runner || !host_runner->Boot()) {
        LUMINUMBRA_CORE_ERROR("lockstep: a peer session failed to boot");
        return 1;
    }
    host_cleanup.Arm(host_runner->Session()->GetWorldSaveDir());
    if (!peer_runner || !peer_runner->Boot()) {
        LUMINUMBRA_CORE_ERROR("lockstep: a peer session failed to boot");
        return 1;
    }
    peer_cleanup.Arm(peer_runner->Session()->GetWorldSaveDir());

    if (boot && (!Luminumbra::Replay::InstallBodyReplay(*host_runner->Session(), *boot) ||
                 !Luminumbra::Replay::InstallBodyReplay(*peer_runner->Session(), *boot, true)))
        return 1;
    const std::uint64_t seed_num = host_runner->Session()->GetMetadata().resolvedSeed;

    LockstepPeerContext host_ctx{host_runner.get(), 0, 0, bodies, options.ticks};
    LockstepPeerContext peer_ctx{
        peer_runner.get(), 1, options.lockstep_corrupt_tick, bodies, options.ticks};

    Luminumbra::Net::LockstepHooks hooks_template;
    hooks_template.collect_local_input = &LockstepCollectInput;
    if (bodies)
        hooks_template.apply_body_step = &LockstepApplyStep;
    else
        hooks_template.apply_and_step = &LockstepApplyStep;
    hooks_template.capture_hashes = &LockstepCaptureHashes;
    hooks_template.region_schedule_digest = &LockstepRegionScheduleDigest;

    auto [host_transport, peer_transport] = Luminumbra::Net::MakeLoopbackPair();

    auto host_cfg = [&] {
        Luminumbra::Net::LockstepConfig c;
        c.seed = seed_num;
        c.preset = options.preset;
        c.tick_rate_hz = 30;
        c.local_client_id = 0;
        c.peer_client_id = 1;
        c.system_config_identity = host_runner->Session()->SystemConfigIdentity();
        c.preset_content_hash = host_runner->Session()->PresetContentHash();
        c.protocol.rock_kit = host_runner->Session()->RockKitDigest();
        c.protocol.packages = host_runner->Session()->PackageIdentities();
        return c;
    }();
    host_cfg.reconnect = options.lockstep_drops > 0;
    auto peer_cfg = host_cfg;
    peer_cfg.local_client_id = 1;
    peer_cfg.peer_client_id = 0;
    peer_cfg.system_config_identity = peer_runner->Session()->SystemConfigIdentity();
    peer_cfg.preset_content_hash = peer_runner->Session()->PresetContentHash();
    host_cfg.replay_header = std::make_shared<const Luminumbra::Replay::ReplayHeader>(
        host_runner->CaptureReplayHeader());
    peer_cfg.replay_header = std::make_shared<const Luminumbra::Replay::ReplayHeader>(
        peer_runner->CaptureReplayHeader());

    Luminumbra::Net::LockstepHooks host_hooks = hooks_template;
    host_hooks.user = &host_ctx;
    Luminumbra::Net::LockstepHooks peer_hooks = hooks_template;
    peer_hooks.user = &peer_ctx;

    Luminumbra::Net::LockstepSession host(host_cfg, host_transport.get(), host_hooks);
    Luminumbra::Net::LockstepSession peer(peer_cfg, peer_transport.get(), peer_hooks);

    const std::string dump_path =
        options.lockstep_dump_path.empty()
            ? (fs::temp_directory_path() / "lockstep-desync.lrec1").string()
            : options.lockstep_dump_path;
    host.SetDumpPath(dump_path);
    peer.SetDumpPath(dump_path + ".peer");
    // Both sessions automatically stream bounded diagnostic recordings beside
    // these destinations and finalize the existing status.dump_path on desync.

    // Handshake: send each Hello, then complete both (single-process driver order).
    // peer's Hello must be queued before host.Handshake looks for it -- peer.Handshake
    // sends peer's Hello into peer->host queue, then host.Handshake consumes it; host's
    // Hello (sent by host.Handshake) is then consumed by a second peer drain inside its
    // own PumpTick drain. To keep it simple+robust we send both Hellos first.
    {
        const auto ph = Luminumbra::Net::MakeLockstepHello(peer_cfg);
        if (!peer_transport->SendFrame(Luminumbra::Net::EncodeHello(ph))) {
            LUMINUMBRA_CORE_ERROR("lockstep: handshake send failed");
            return 1;
        }
        const auto hh = Luminumbra::Net::MakeLockstepHello(host_cfg);
        if (!host_transport->SendFrame(Luminumbra::Net::EncodeHello(hh))) {
            LUMINUMBRA_CORE_ERROR("lockstep: handshake send failed");
            return 1;
        }
    }
    if (!host.Handshake() || !peer.Handshake()) {
        LUMINUMBRA_CORE_ERROR("lockstep: handshake failed");
        return 1;
    }

    // Drive both peers to the tick budget. delay_input is modeled by NOT pumping peer 1
    // for the first `delay_input` rounds (its inputs lag, forcing the host's horizon to
    // grow and absorb the jitter), then resuming both.
    const std::uint64_t budget = options.ticks;
    std::uint64_t delay_remaining = options.lockstep_delay_input;

    auto fatal = [](Luminumbra::Net::TickOutcome o) {
        return o == Luminumbra::Net::TickOutcome::Desync ||
               o == Luminumbra::Net::TickOutcome::PeerDisconnected;
    };
    Luminumbra::Net::TickResult hr, pr;
    hr.outcome = Luminumbra::Net::TickOutcome::WaitingForPeer;
    pr.outcome = Luminumbra::Net::TickOutcome::WaitingForPeer;
    const int max_pumps = static_cast<int>(budget) * 50 + 100000;
    int pumps = 0;
    bool diverged = false;
    std::uint64_t reconnects = 0;
    // The ticks after which the link is lost, spread evenly over the run.
    const auto next_drop = [&] {
        return reconnects < options.lockstep_drops
                   ? budget * (reconnects + 1) / (options.lockstep_drops + 1)
                   : std::numeric_limits<std::uint64_t>::max();
    };
    for (; pumps < max_pumps; ++pumps) {
        // Prepare both peers before either PumpTick schedules or consumes input.
        // A retry leaves both input sets and agreed ticks available for replay.
        using Luminumbra::world::GameSession;
        const GameSession::PlantCollisionScope host_entry(*host_runner->Session());
        const GameSession::PlantCollisionScope peer_entry(*peer_runner->Session());
        bool retry = false;
        bool terminal = false;
        for (auto* runner : {host_runner.get(), peer_runner.get()}) {
            auto* session = runner->Session();
            if (session->GetRegionSchedulerFault()) {
                terminal = true;
                break;
            }
            if (session->GetSimulationTickCount() >= budget) {
                continue;
            }
            if (session->SimulationHostIntegrationEnabled() && !runner->Avatars().empty()) {
                // Boot bounds the roster to the collision owner budget. Match the
                // runner's next-tick publication before caching either peer's horizon.
                std::array<Luminumbra::Vec3,
                           Luminumbra::Systems::PhysicsSystem::kSimulationOwnerBudget>
                    anchors{};
                std::size_t count = 0;
                for (const auto& avatar : runner->Avatars()) {
                    anchors[count++] = avatar.position;
                }
                if (!session->SetHostSimulationAnchors({anchors.data(), count})) {
                    terminal = true;
                    break;
                }
            }
            if (!session->PrepareSimulationCollisions(session->GetSimulationTickCount() + 1)) {
                terminal = session->GetRegionSchedulerFault().has_value();
                if (!terminal) {
                    retry = true;
                    continue; // Still inspect the other peer for terminal faults.
                }
                break;
            }
        }
        if (terminal) {
            LUMINUMBRA_CORE_ERROR("lockstep: terminal region preparation fault");
            return 1;
        }
        if (retry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            continue;
        }
        hr = host.PumpTick(budget);
        if (delay_remaining > 0) {
            // Peer is stalled this round (delayed input). Decrement once the host has
            // actually waited (so the host horizon grows), else just hold the peer.
            --delay_remaining;
        } else {
            pr = peer.PumpTick(budget);
        }
        // If the peer detected our mismatch first, its own final hash is
        // already in flight. Drain it so the host can publish its local dump.
        if (bodies && pr.outcome == Luminumbra::Net::TickOutcome::Desync && !fatal(hr.outcome) &&
            host.Status().agreed_tick == peer.Status().desync_tick)
            hr = host.PumpTick(budget);
        if (fatal(hr.outcome) || fatal(pr.outcome)) {
            diverged = true;
            break;
        }
        if (host.Status().agreed_tick >= next_drop()) {
            host_transport->Close();
            peer_transport->Close();
        }
        // A session stays suspended, and keeps its new link, until its reconnection ends.
        const auto needs_link = [](const Luminumbra::Net::LockstepStatus& status) {
            return status.suspended && !status.reconnecting;
        };
        if (needs_link(host.Status()) && needs_link(peer.Status())) {
            std::tie(host_transport, peer_transport) = Luminumbra::Net::MakeLoopbackPair();
            if (!host.Reconnect(host_transport.get()) || !peer.Reconnect(peer_transport.get())) {
                LUMINUMBRA_CORE_ERROR("lockstep: reconnect refused: {} {}",
                                      host.Status().reconnect_error,
                                      peer.Status().reconnect_error);
                return 1;
            }
            ++reconnects;
            continue;
        }
        if (hr.outcome == Luminumbra::Net::TickOutcome::Finished &&
            pr.outcome == Luminumbra::Net::TickOutcome::Finished) {
            break;
        }
    }

    const auto host_status = host.Status();
    const auto peer_status = peer.Status();
    const bool desynced = host_status.desynced || peer_status.desynced;
    const std::uint64_t desync_tick =
        host_status.desynced ? host_status.desync_tick : peer_status.desync_tick;
    const std::string desync_section =
        host_status.desynced ? host_status.desync_section : peer_status.desync_section;
    const std::string emitted_dump =
        host_status.desynced ? host_status.dump_path : peer_status.dump_path;

    // Final hashes from BOTH worlds (settled), for the gate's identical-end-hash assert.
    const std::string host_hash = host_runner->ComputeWorldHash();
    const std::string peer_hash = peer_runner->ComputeWorldHash();

    const fs::path host_save = host_runner->Session()->GetWorldSaveDir();
    const fs::path peer_save = peer_runner->Session()->GetWorldSaveDir();
    host_runner->Shutdown();
    peer_runner->Shutdown();
    for (const fs::path& d : {host_save, peer_save}) {
        if (!d.empty()) {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    }

    // Scenario classification: corrupt => expect a halt+dump; otherwise expect in-sync.
    const bool expect_desync = options.lockstep_corrupt_tick != 0;
    bool passed = false;
    if (expect_desync) {
        passed = desynced && desync_tick == options.lockstep_corrupt_tick &&
                 !emitted_dump.empty() && fs::exists(emitted_dump);
    } else {
        passed = !desynced && host_status.agreed_tick == budget &&
                 peer_status.agreed_tick == budget && host_hash == peer_hash &&
                 !host_hash.empty() && reconnects == options.lockstep_drops;
    }

    nlohmann::json artifact{
        {"schema", "luminumbra.lockstep_loopback.v1"},
        {"generated_by", "luminumbra_server_app --lockstep-loopback ()"},
        {"preset", options.preset},
        {"seed", options.seed},
        {"tick_rate_hz", 30.0},
        {"ticks_requested", budget},
        {"hash_cadence_ticks", 30},
        {"delay_input_ticks", options.lockstep_delay_input},
        {"corrupt_tick", options.lockstep_corrupt_tick},
        {"reconnects", reconnects},
        {"expect_desync", expect_desync},
        {"desynced", desynced},
        {"desync_tick", desync_tick},
        {"desync_section", desync_section},
        {"dump_path", emitted_dump},
        {"dump_present", !emitted_dump.empty() && fs::exists(emitted_dump)},
        {"host",
         {
             {"agreed_tick", host_status.agreed_tick},
             {"final_horizon", host_status.horizon},
             {"max_horizon_reached", host_status.max_horizon_reached},
             {"late_input_events", host_status.late_input_events},
             {"world_hash", host_hash},
         }},
        {"peer",
         {
             {"agreed_tick", peer_status.agreed_tick},
             {"final_horizon", peer_status.horizon},
             {"max_horizon_reached", peer_status.max_horizon_reached},
             {"late_input_events", peer_status.late_input_events},
             {"world_hash", peer_hash},
         }},
        {"end_hashes_equal", host_hash == peer_hash},
        {"horizon_absorbed_jitter",
         options.lockstep_delay_input > 0 && !desynced && host_status.max_horizon_reached > 3},
        {"passed", passed},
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
        LUMINUMBRA_CORE_INFO("lockstep artifact written: {}", options.artifact_path);
    }

    if (!passed) {
        LUMINUMBRA_CORE_ERROR(
            "lockstep loopback FAILED: expect_desync={} desynced={} desync_tick={} "
            "host_tick={} peer_tick={} host_hash={} peer_hash={}",
            expect_desync,
            desynced,
            desync_tick,
            host_status.agreed_tick,
            peer_status.agreed_tick,
            host_hash,
            peer_hash);
        return 1;
    }

    if (expect_desync) {
        LUMINUMBRA_CORE_INFO(
            "lockstep loopback passed: oracle HALTED at tick {} (section={}), LREC1 dump -> {}",
            desync_tick,
            desync_section,
            emitted_dump);
    } else {
        LUMINUMBRA_CORE_INFO(
            "lockstep loopback passed: {} ticks in sync, end_hash={} (host==peer), "
            "max_horizon={} late_inputs={}",
            budget,
            host_hash,
            host_status.max_horizon_reached,
            host_status.late_input_events);
    }
    (void)diverged;
    return 0;
}

int RunLockstepLoopback(const ServerCliOptions& options) try {
    return RunLockstepLoopback(options, nullptr);
} catch (const Luminumbra::Persistence::AuthorityCaptureRefused& error) {
    LUMINUMBRA_CORE_ERROR("lockstep: authority hash capture refused (status={}); aborted",
                          static_cast<int>(error.status()));
    return 1;
}
