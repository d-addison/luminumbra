#include "../BalancedBodies.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "ServerDiscovery.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// REAL networked multiplayer over actual TCP sockets (TcpTransport). Same
// authoritative-server replication stack as --replicate, but server and client
// run as SEPARATE PROCESSES over the wire instead of an in-process loopback.
// Proves the ILockstepTransport seam end-to-end off-loopback; optional GNS
// transport uses the same interface. Run: one process --net-host --port
// P, another --net-join --host H --port P.
// ---------------------------------------------------------------------------
int RunNetHostServerMode(const ServerCliOptions& options) {
    const std::uint32_t expected_clients = ExpectedNetworkClients(options);
    RuntimeTcpHost host;
    if (!host.Listen(options, expected_clients))
        return 1;

    Luminumbra::Server::ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.world_id.clear();
    config.world_name = options.discovery.world_name.empty() ? "Net Host Server Mode"
                                                             : options.discovery.world_name;
    config.autosave_interval_ticks = 0;
    const int required_avatars = static_cast<int>(expected_clients) + 1;
    if (config.avatar_count < required_avatars) {
        config.avatar_count = required_avatars;
    }
    LUMINUMBRA_CORE_INFO("Net HOST server-mode: preset={} seed={} avatars={} ticks={} "
                         "client_slots={} -- listening on TCP port {}",
                         options.preset,
                         options.seed,
                         config.avatar_count,
                         options.ticks,
                         expected_clients,
                         host.port());

    if (!Luminumbra::Server::UseBalancedBodies(config)) {
        LUMINUMBRA_CORE_ERROR("net-host: the body policy was refused");
        return 1;
    }
    Luminumbra::Server::ServerWorldRunner runner(std::move(config));
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("net-host server-mode: session failed to boot");
        return 1;
    }

    host.SetBodyIdentity(*runner.BodyIdentity());
    auto& server = runner.Replication();
    auto expected_hello = RuntimeHelloFrom(options);
    auto& slots = host.slots();
    for (auto& slot : slots) {
        if (slot.client_id < runner.Avatars().size())
            slot.initial_x = runner.Avatars()[slot.client_id].position.x;
    }

    server.SetAoiChunkRadius(/*chunk_radius=*/3, /*chunk_size_mm=*/Luminumbra::CHUNK_SIZE_X * 1000);

    Luminumbra::Net::DiscoveryHost discovery;
    if (!StartServerDiscovery(
            options, runner.Session()->GetMetadata().name, host.port(), discovery))
        return 1;

    std::uint64_t executed = 0;
    // Refusals share the requested tick budget; permanent pressure reaches the stall path.
    const std::uint64_t max_preparation_retries = options.ticks;
    std::uint64_t preparation_retries = 0;
    std::uint32_t accept_events = 0;
    std::uint32_t leave_events = 0;
    const auto stop = [&](std::uint32_t id) {
        runner.StopAvatarMove(id);
    };
    auto next_tick_time = std::chrono::steady_clock::now();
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
        PollServerDiscovery(discovery, host.Population(), expected_hello);
        for (const auto& slot : slots) {
            if (slot.transport && !runner.SetAvatarMove(slot.client_id))
                return 1;
        }

        const auto step = runner.RunFixedTicks(1);
        executed += step.ticks_executed;
        if (step.ticks_executed == 0 && !step.region_fault &&
            preparation_retries < max_preparation_retries) {
            ++preparation_retries;
            // Temporary collider pressure leaves connections and inputs intact.
            next_tick_time = std::chrono::steady_clock::now() + std::chrono::milliseconds(33);
            std::this_thread::sleep_until(next_tick_time);
            continue;
        }
        if (step.region_fault || step.ticks_executed == 0) {
            LUMINUMBRA_CORE_ERROR("net-host server-mode: tick {} did not advance", executed + 1);
            for (RuntimeTcpClientSlot& slot : slots) {
                server.RemoveClient(slot.client_id);
                CloseRuntimeTcpSlot(slot);
            }
            return 1;
        }

        if (!runner.BroadcastBodies())
            return 1;
        next_tick_time += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(next_tick_time);
    }

    server.PumpInbound();
    leave_events += host.Prune(server, executed, stop);
    std::uint32_t connected_at_shutdown = 0;
    nlohmann::json clients = nlohmann::json::array();
    for (const auto& slot : slots) {
        const bool connected_now = slot.transport && slot.transport->IsPeerConnected();
        if (connected_now) {
            connected_at_shutdown += 1;
        }
        const auto ack = slot.transport ? server.AckedSnapshotSeq(slot.client_id) : slot.last_ack;
        const float final_x = slot.client_id < runner.Avatars().size()
                                  ? runner.Avatars()[slot.client_id].position.x
                                  : 0.0f;
        LUMINUMBRA_CORE_INFO("net-host server-mode: client {} accepted={} connected={} "
                             "joined_tick={} left_tick={} acked_seq={} avatar_dx={:.2f} m",
                             slot.client_id,
                             slot.accepted,
                             connected_now,
                             slot.joined_tick,
                             slot.left_tick,
                             ack,
                             final_x - slot.initial_x);
        clients.push_back({
            {"client_id", slot.client_id},
            {"accept_port", host.port()},
            {"accepted", slot.accepted},
            {"connected_at_shutdown", connected_now},
            {"joined_tick", slot.joined_tick},
            {"left_tick", slot.left_tick},
            {"acked_snapshot_seq", ack},
            {"avatar_dx_m", final_x - slot.initial_x},
        });
    }

    if (!options.artifact_path.empty()) {
        nlohmann::json artifact{
            {"schema", "luminumbra.net_host_server_mode.v1"},
            {"generated_by", "luminumbra_server_app --net-host --server-mode"},
            {"preset", options.preset},
            {"seed", options.seed},
            {"ticks_requested", options.ticks},
            {"ticks_executed", executed},
            {"expected_clients", expected_clients},
            {"endpoint", host.Endpoint()},
            {"listen_port", host.port()},
            {"accepted_clients", accept_events},
            {"left_clients", leave_events},
            {"connected_at_shutdown", connected_at_shutdown},
            {"base_port", host.port()},
            {"last_accept_port", host.port()},
            {"clients", clients},
            {"passed", executed == options.ticks},
        };
        const fs::path artifact_path(options.artifact_path);
        std::error_code ec;
        if (artifact_path.has_parent_path()) {
            fs::create_directories(artifact_path.parent_path(), ec);
        }
        std::ofstream out(artifact_path);
        if (!Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
            return 1;
        }
        LUMINUMBRA_CORE_INFO("net-host server-mode artifact written: {}", options.artifact_path);
    }

    LUMINUMBRA_CORE_INFO(
        "net-host server-mode: ran {} ticks with {} accepted, {} left, {} connected at shutdown.",
        executed,
        accept_events,
        leave_events,
        connected_at_shutdown);
    return executed == options.ticks ? 0 : 1;
}
