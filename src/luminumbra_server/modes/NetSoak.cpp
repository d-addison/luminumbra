#include "../BalancedBodies.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
//   (-C1): MULTIPROCESS 32-client SOAK harness over real TCP.
//
// One authoritative server process + up to --clients driving avatar client
// processes (luminumbra_server_app --net-soak-client). The server accepts each
// peer on one TCP listener, ticks the world at 30 Hz for --ticks, and checks:
//   * sustained tick-rate -- measured wall-clock vs the expected 33 ms * ticks
//     budget (a silent overrun under sleep_until would otherwise pass);
//   * per-connection backpressure  (QueueDepthP95  <= budget);
//   * per-connection snapshot-aging (SnapshotAgeP95 <= budget);
//   * per-client bandwidth          (max snapshot bytes <= budget).
// A peer that cleanly LEAVES is pruned and its accept slot RE-ARMS, so the same
// client can RECONNECT under load -- the server never shared-fate-stalls on it.
// A budget breach makes the run FAIL (non-zero exit) so this is a real gate, not
// a logger. The deterministic in-process equivalent is ReplicationScale (ctest);
// this path is the over-the-wire validation run at a modest N locally.
// ---------------------------------------------------------------------------
int RunNetSoak(const ServerCliOptions& options) {
    const std::uint32_t expected_clients = ExpectedNetworkClients(options);
    if (expected_clients > RuntimeTcpHost::kMaxClients)
        return 2;
    RuntimeTcpHost host;

    // Per-connection soak budgets. Over real TCP the kernel send
    // buffer can transiently hold frames, so these are looser than the loopback ctest's,
    // but a sustained breach still fails the run.
    constexpr std::uint32_t kQueueDepthP95Budget = 16;
    constexpr std::uint32_t kSnapshotAgeP95Budget = 30; // ~1 s of un-acked snapshots
    constexpr std::size_t kMaxClientBytesBudget = 64u * 1024u;
    constexpr double kTickRateToleranceFactor = 1.40; // allow 40% wall-clock overrun

    Luminumbra::Server::ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.world_id.clear();
    config.world_name = "Net Soak";
    config.autosave_interval_ticks = 0;
    const int required_avatars = static_cast<int>(expected_clients) + 1;
    if (config.avatar_count < required_avatars) {
        config.avatar_count = required_avatars;
    }
    LUMINUMBRA_CORE_INFO("Net SOAK: preset={} seed={} avatars={} ticks={} client_slots={}",
                         options.preset,
                         options.seed,
                         config.avatar_count,
                         options.ticks,
                         expected_clients);

    if (!Luminumbra::Server::UseBalancedBodies(config)) {
        LUMINUMBRA_CORE_ERROR("net-soak: the body policy was refused");
        return 1;
    }
    Luminumbra::Server::ServerWorldRunner runner(std::move(config));
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("net-soak: session failed to boot");
        return 1;
    }

    // Soak clients start their measured cycles on connect, after world generation.
    if (!host.Listen(options, expected_clients))
        return 1;
    host.SetBodyIdentity(*runner.BodyIdentity());
    auto& server = runner.Replication();
    auto expected_hello = RuntimeHelloFrom(options);
    server.SetAoiChunkRadius(/*chunk_radius=*/3, /*chunk_size_mm=*/Luminumbra::CHUNK_SIZE_X * 1000);

    auto& slots = host.slots();
    for (auto& slot : slots) {
        if (slot.client_id < runner.Avatars().size())
            slot.initial_x = runner.Avatars()[slot.client_id].position.x;
    }

    std::uint64_t executed = 0;
    // Refusals share the requested tick budget; permanent pressure reaches the stall path.
    const std::uint64_t max_preparation_retries = options.ticks;
    std::uint64_t preparation_retries = 0;
    std::uint32_t accept_events = 0; // total accepts (>= joins, counts reconnects)
    std::uint32_t leave_events = 0;  // total clean leaves observed
    std::uint32_t peak_connected = 0;
    std::uint32_t worst_queue_p95 = 0;
    std::uint32_t worst_age_p95 = 0;
    std::size_t worst_client_bytes = 0;

    const auto wall_start = std::chrono::steady_clock::now();
    const auto stop = [&](std::uint32_t id) {
        runner.StopAvatarMove(id);
    };
    auto next_tick_time = wall_start;
    while (executed < options.ticks) {
        expected_hello.system_config_identity = runner.Session()->SystemConfigIdentity();
        expected_hello.preset_content_hash = runner.Session()->PresetContentHash();
        server.PumpInbound();
        leave_events += host.Prune(server, executed, stop);
        for (auto* slot : host.Poll(expected_hello, executed)) {
            if (!runner.AttachClient(slot->client_id, slot->link())) {
                if (slot->transport->IsPeerConnected())
                    return 1;
                CloseRuntimeTcpSlot(*slot); // It left while the setup was on its way.
                continue;
            }
            ++accept_events;
            LUMINUMBRA_CORE_INFO("net-host: client {} joined on port {} at host tick {}",
                                 slot->client_id,
                                 host.port(),
                                 executed);
        }
        for (const auto& slot : slots) {
            if (slot.transport && !runner.SetAvatarMove(slot.client_id))
                return 1;
        }
        peak_connected = std::max(peak_connected, accept_events - leave_events);

        const auto step = runner.RunFixedTicks(1);
        executed += step.ticks_executed;
        if (step.ticks_executed == 0 && !step.region_fault &&
            preparation_retries < max_preparation_retries) {
            ++preparation_retries;
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            next_tick_time = std::chrono::steady_clock::now();
            continue;
        }
        if (step.region_fault || step.ticks_executed == 0) {
            LUMINUMBRA_CORE_ERROR("net-soak: tick {} did not advance", executed + 1);
            for (RuntimeTcpClientSlot& slot : slots) {
                server.RemoveClient(slot.client_id);
                CloseRuntimeTcpSlot(slot);
            }
            return 1;
        }

        if (!runner.BroadcastBodies())
            return 1;

        // Sample + hold the worst per-connection metric this tick.
        worst_queue_p95 = std::max(worst_queue_p95, server.QueueDepthP95());
        worst_age_p95 = std::max(worst_age_p95, server.SnapshotAgeP95());
        worst_client_bytes = std::max(worst_client_bytes, server.last_broadcast_max_client_bytes());

        next_tick_time += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(next_tick_time);
    }
    const auto wall_end = std::chrono::steady_clock::now();
    server.PumpInbound();
    leave_events += host.Prune(server, executed, stop);

    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(wall_end - wall_start).count();
    const double expected_ms = static_cast<double>(options.ticks) * 33.0;
    const bool ticks_ok = executed == options.ticks;
    const bool rate_ok = elapsed_ms <= expected_ms * kTickRateToleranceFactor;
    const bool queue_ok = worst_queue_p95 <= kQueueDepthP95Budget;
    const bool age_ok = worst_age_p95 <= kSnapshotAgeP95Budget;
    const bool bytes_ok = worst_client_bytes <= kMaxClientBytesBudget;
    const bool passed = ticks_ok && rate_ok && queue_ok && age_ok && bytes_ok;

    nlohmann::json clients = nlohmann::json::array();
    for (const auto& slot : slots) {
        const bool connected_now = slot.transport && slot.transport->IsPeerConnected();
        const auto ack = slot.transport ? server.AckedSnapshotSeq(slot.client_id) : slot.last_ack;
        const float final_x = slot.client_id < runner.Avatars().size()
                                  ? runner.Avatars()[slot.client_id].position.x
                                  : 0.0f;
        clients.push_back({
            {"client_id", slot.client_id},
            {"accept_port", host.port()},
            {"connected_at_shutdown", connected_now},
            {"queue_depth", server.OutboundQueueDepth(slot.client_id)},
            {"snapshot_age", server.SnapshotAge(slot.client_id)},
            {"peak_queue_depth", server.PeakOutboundQueueDepth(slot.client_id)},
            {"dropped_frames", server.DroppedFrames(slot.client_id)},
            {"acked_snapshot_seq", ack},
            {"avatar_dx_m", final_x - slot.initial_x},
        });
    }

    if (!options.artifact_path.empty()) {
        nlohmann::json artifact{
            {"schema", "luminumbra.net_soak.v1"},
            {"generated_by", "luminumbra_server_app --net-soak"},
            {"preset", options.preset},
            {"seed", options.seed},
            {"ticks_requested", options.ticks},
            {"ticks_executed", executed},
            {"expected_clients", expected_clients},
            {"endpoint", host.Endpoint()},
            {"listen_port", host.port()},
            {"accept_events", accept_events},
            {"leave_events", leave_events},
            {"peak_connected", peak_connected},
            {"elapsed_ms", elapsed_ms},
            {"expected_ms", expected_ms},
            {"worst_queue_depth_p95", worst_queue_p95},
            {"worst_snapshot_age_p95", worst_age_p95},
            {"worst_client_snapshot_bytes", worst_client_bytes},
            {"budget_queue_depth_p95", kQueueDepthP95Budget},
            {"budget_snapshot_age_p95", kSnapshotAgeP95Budget},
            {"budget_client_bytes", kMaxClientBytesBudget},
            {"ticks_ok", ticks_ok},
            {"rate_ok", rate_ok},
            {"queue_ok", queue_ok},
            {"age_ok", age_ok},
            {"bytes_ok", bytes_ok},
            {"clients", clients},
            {"passed", passed},
        };
        const fs::path artifact_path(options.artifact_path);
        std::error_code ec;
        if (artifact_path.has_parent_path())
            fs::create_directories(artifact_path.parent_path(), ec);
        std::ofstream out(artifact_path);
        if (!Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
            return 1;
        }
        LUMINUMBRA_CORE_INFO("net-soak artifact written: {}", options.artifact_path);
    }

    LUMINUMBRA_CORE_INFO(
        "net-soak: ran {}/{} ticks in {:.0f} ms (budget {:.0f} ms), peak_connected={}, "
        "accepts={}, leaves={}; worst q-p95={} (<= {}), age-p95={} (<= {}), client_bytes={} (<= "
        "{}) -> {}",
        executed,
        options.ticks,
        elapsed_ms,
        expected_ms * kTickRateToleranceFactor,
        peak_connected,
        accept_events,
        leave_events,
        worst_queue_p95,
        kQueueDepthP95Budget,
        worst_age_p95,
        kSnapshotAgeP95Budget,
        worst_client_bytes,
        kMaxClientBytesBudget,
        passed ? "PASS" : "FAIL");
    return passed ? 0 : 1;
}

// the driving avatar client for --net-soak. Connects to the shared
// port, streams +X usercmds while mirroring the host, then DISCONNECTS and RECONNECTS
// --soak-cycles times -- exercising the server's reconnect-under-load re-arm path over
// real TCP. Each cycle runs roughly ticks/cycles host ticks worth of input.
int RunNetSoakClient(const ServerCliOptions& options) {
    const std::uint32_t player_id = LocalNetworkPlayerId(options);
    const std::uint16_t connect_port = options.port;

    const int cycles = std::max(1, options.soak_cycles);
    const std::uint64_t ticks_per_cycle =
        std::max<std::uint64_t>(1, options.ticks / static_cast<std::uint64_t>(cycles));
    std::uint32_t total_snapshots = 0;
    int connected_cycles = 0;
    std::optional<Luminumbra::Containers::ItemTraitsTable> traits;
    const auto identity = RuntimeBodyIdentityFrom(options, traits);

    for (int cycle = 0; cycle < cycles; ++cycle) {
        // The driving processes may start before the host binds its listener.
        Luminumbra::Net::TcpTransport transport;
        bool connected = false;
        const auto connect_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < connect_deadline) {
            if (transport.Connect(options.host, connect_port, /*timeout_ms=*/2000)) {
                connected = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // brief backoff, retry
        }
        if (!connected) {
            LUMINUMBRA_CORE_WARN(
                "net-soak-client: player {} cycle {} could not connect to {}:{} within deadline",
                player_id,
                cycle,
                options.host,
                connect_port);
            continue;
        }
        const auto hello = RuntimeHelloFrom(options);
        if (!transport.SendFrame(Luminumbra::Net::EncodeHello(hello))) {
            transport.Close();
            continue;
        }
        Luminumbra::Net::AdmittedReplicationTransport gate(
            transport, Luminumbra::Net::ReplicationAdmissionRole::Joiner, hello, 0);
        gate.AllowHostLoading();
        if (!AwaitBodyAdmission(gate, identity, [] {})) {
            transport.Close();
            continue;
        }
        connected_cycles += 1;
        Luminumbra::Net::ReplicationClient client(player_id, &gate, traits ? &*traits : nullptr);
        client.EnableBody();
        Luminumbra::Server::ServerMovementSender movement;
        LUMINUMBRA_CORE_INFO("net-soak-client: player {} connected (cycle {}/{}) on port {}",
                             player_id,
                             cycle + 1,
                             cycles,
                             connect_port);

        std::uint32_t last_seq = 0;
        for (std::uint64_t i = 0; i < ticks_per_cycle; ++i) {
            Luminumbra::Net::UsercmdMsg cmd;
            cmd.tick = last_seq + 1;
            cmd.player_id = player_id;
            cmd.move_x = 32767; // +1.0
            const bool sent = movement.Send(client, cmd, gate.admission().body_command_lead());
            client.PumpInbound();
            last_seq = client.body_replication().snapshot_seq();
            if (!transport.IsPeerConnected())
                break;
            if (!sent)
                return 1;
            std::this_thread::sleep_for(std::chrono::milliseconds(33)); // ~30 Hz input
        }
        total_snapshots = std::max(total_snapshots, last_seq);
        // Clean disconnect; the server prunes us and re-arms the slot for the next cycle.
        transport.Close();
        LUMINUMBRA_CORE_INFO(
            "net-soak-client: player {} cycle {} done (last seq {}); disconnecting",
            player_id,
            cycle + 1,
            last_seq);
        std::this_thread::sleep_for(
            std::chrono::milliseconds(250)); // let the server prune + re-arm
    }

    const bool ok = connected_cycles > 0 && total_snapshots > 0;
    LUMINUMBRA_CORE_INFO(
        "net-soak-client: player {} finished {} connected cycle(s), {} snapshots mirrored -> {}",
        player_id,
        connected_cycles,
        total_snapshots,
        ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}
