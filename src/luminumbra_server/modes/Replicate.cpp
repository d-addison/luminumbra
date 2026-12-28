#include "../BalancedBodies.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"

#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/simulation/SimulationIdentity.h"

namespace fs = std::filesystem;

namespace {
// What the client holds for a replicated entity, looked up by its network id.
const Luminumbra::Net::BodyRecord* ClientRecord(const Luminumbra::Net::ReplicationServer& server,
                                                const Luminumbra::Net::ReplicationClient& client,
                                                std::uint32_t entity_id) {
    const auto* out = server.BodyOut(client.player_id());
    const auto ident = out ? out->ids().Find(std::uint64_t{entity_id} + 1) : std::nullopt;
    if (!ident)
        return nullptr;
    for (const auto& record : client.body_replication().records()) {
        if (record.net_id == ident->net_id && record.generation == ident->generation)
            return &record;
    }
    return nullptr;
}

double PositionError(const Luminumbra::Net::BodyRecord& record, const Luminumbra::Vec3& at) {
    using Luminumbra::Net::ReplDequantPos;
    return std::max({std::abs(static_cast<double>(ReplDequantPos(record.px_mm) - at.x)),
                     std::abs(static_cast<double>(ReplDequantPos(record.py_mm) - at.y)),
                     std::abs(static_cast<double>(ReplDequantPos(record.pz_mm) - at.z))});
}

// Admits both loopback ends to the same body rules.
bool AdmitLoopback(Luminumbra::Net::AdmittedReplicationTransport& host,
                   Luminumbra::Net::AdmittedReplicationTransport& join,
                   const Luminumbra::Net::BodyWireIdentity& identity) {
    host.EnableBody(identity);
    join.EnableBody(identity);
    host.Begin(0);
    join.Begin(0);
    for (int i = 0; i < 2; ++i) {
        host.PumpAdmission(0);
        join.PumpAdmission(0);
    }
    return host.admission().body_ready() && join.admission().body_ready();
}
} // namespace

// ---------------------------------------------------------------------------
//  live replication smoke. Boots the authoritative server with N
// avatars, wires an in-process ReplicationServer + a loopback ReplicationClient,
// and each tick broadcasts the avatar states + pumps the client/acks. Asserts the
// client mirrors the server's avatars (within mm) and that an ack flowed back --
// the end-to-end server->client replication loop with the REAL runner (physics-
// settled avatar positions), in the gate harness. RENDER/transport-side only:
// world_hash is untouched (this reads the avatar list, never writes the sim).
// ---------------------------------------------------------------------------
int RunReplicate(const ServerCliOptions& options) {
    Luminumbra::Server::ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.world_id.clear();
    config.world_name = "Replication Smoke";
    config.autosave_interval_ticks = 0;
    if (config.avatar_count <= 0) {
        config.avatar_count = 3; // replication needs avatars to replicate
    }
    // Client 1 controls avatar 1.
    config.avatar_count = std::max(config.avatar_count, 2);
    if (!Luminumbra::Server::UseBalancedBodies(config)) {
        LUMINUMBRA_CORE_ERROR("replicate: the body policy was refused");
        return 1;
    }

    LUMINUMBRA_CORE_INFO("Headless server REPLICATE smoke: preset={} seed={} ticks={} avatars={}",
                         options.preset,
                         options.seed,
                         options.ticks,
                         config.avatar_count);

    Luminumbra::Server::ThrowawaySaveDirGuard save_cleanup;
    Luminumbra::Server::ServerWorldRunner runner(std::move(config));
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("replicate: session failed to boot");
        return 1;
    }
    save_cleanup.Arm(runner.Session()->GetWorldSaveDir());

    auto pair = Luminumbra::Net::MakeLoopbackPair();
    auto& server = runner.Replication();
    auto host_hello = RuntimeHelloFrom(options);
    host_hello.client_id = 0;
    auto join_hello = host_hello;
    join_hello.client_id = 1;
    using Luminumbra::Net::ReplicationAdmissionRole;
    Luminumbra::Net::AdmittedReplicationTransport host_gate(
        *pair.first, ReplicationAdmissionRole::Host, host_hello, /*peer_client_id=*/1);
    Luminumbra::Net::AdmittedReplicationTransport join_gate(
        *pair.second, ReplicationAdmissionRole::Joiner, join_hello, /*peer_client_id=*/0);
    if (!AdmitLoopback(host_gate, join_gate, *runner.BodyIdentity())) {
        LUMINUMBRA_CORE_ERROR("replicate: body admission failed: {}",
                              host_gate.admission().reason());
        return 1;
    }
    if (!runner.AttachClient(/*client_id=*/1, &host_gate))
        return 1;
    Luminumbra::Net::ReplicationClient client(
        /*player_id=*/1, &join_gate, runner.Session()->ItemContainerTraits());
    client.EnableBody();
    client.PumpInbound(); // the reliable control setup
    Luminumbra::Server::ServerMovementSender movement;
    //  polish: CHUNK-INDEX area of interest. Scope each client's snapshot to the
    // chunk neighbourhood around its own avatar (the grid the world streams on), the
    // scalable interest-management path for a 20+ player persistent server. Radius 3
    // chunks (48 m) comfortably covers the spawn-clustered avatars + NPCs here, so
    // the mirror stays complete while the bucketed-AOI path is exercised in the gate.
    server.SetAoiChunkRadius(/*chunk_radius=*/3, /*chunk_size_mm=*/Luminumbra::CHUNK_SIZE_X * 1000);

    // the loopback client CONTROLS one avatar -- it sends a constant +X
    // move usercmd each tick; the server applies it so that avatar walks. We then
    // assert the avatar actually moved (network input -> server movement loop).
    const std::uint32_t controlled = runner.Avatars().size() > 1 ? 1u : 0u;
    const float initial_x =
        runner.Avatars().empty() ? 0.0f : runner.Avatars()[controlled].position.x;

    // spawn server-side replicated NPC entities (type_id 1 = "animal") in the
    // GameSession registry, tagged ReplicatedComponent. They wander deterministically
    // each tick and replicate through BuildEntityReplStates alongside the avatars --
    // proving heterogeneous entities (NPCs/animals) flow through the same pipeline.
    auto& registry = runner.Session()->GetRegistry();
    auto* world_sys = runner.Session()->GetWorldSystem();
    const Luminumbra::Vec3 npc_origin = runner.Session()->GetMetadata().spawnPoint;
    // each NPC is a body like the avatars (gravity + terrain collision).  polish: instead of a
    // meaningless circle-wander, each NPC is a GOAP agent that PLANS toward a water
    // opportunity and the InstinctLocomotionSystem steers it there (seek + arrival).
    //
    // The water "opportunity" is a positioned entity the planner ranks and the
    // locomotion executor steers toward. Placed a short walk from the NPC line so
    // the animals visibly converge on it. Engine-generic: the action string is
    // game data; the executor only follows the planned target's transform.
    entt::entity water_opportunity = entt::null;
    if (options.npcs > 0) {
        const float wx = npc_origin.x + 2.0f;
        const float wz = npc_origin.z + 14.0f; // ahead of the NPC line
        const float wy = world_sys ? world_sys->GetTerrainHeightAt(wx, wz) : npc_origin.y;
        water_opportunity = Luminumbra::simulation::CreateSimulationParticipant(registry);
        auto& otf = registry.emplace<Luminumbra::Components::TransformComponent>(water_opportunity);
        otf.position = Luminumbra::Vec3(wx, wy, wz);
        auto& opp =
            registry.emplace<Luminumbra::Components::OpportunityComponent>(water_opportunity);
        opp.id = "water-hole";
        opp.action = "drink";
        opp.target = "water-hole";
        opp.need = "thirst";
        opp.satisfaction = 1.0f;
        opp.urgency = 1.0f;
        opp.radius = 0.0f; // unbounded: always a candidate
    }

    constexpr std::uint32_t kNpcNetId = 1000u;
    struct NpcRec {
        entt::entity e;
        Luminumbra::Vec3 start;
    };
    std::vector<NpcRec> npc_recs;
    for (int i = 0; i < options.npcs; ++i) {
        const float bx = npc_origin.x + 6.0f + static_cast<float>(i) * 2.0f;
        const float bz = npc_origin.z - 4.0f;
        const float by = (world_sys ? world_sys->GetTerrainHeightAt(bx, bz) : npc_origin.y) + 1.5f;
        auto e = Luminumbra::simulation::CreateSimulationParticipant(registry);
        auto& tf = registry.emplace<Luminumbra::Components::TransformComponent>(e);
        tf.position = Luminumbra::Vec3(bx, by, bz);
        auto& rep = registry.emplace<Luminumbra::Components::ReplicatedComponent>(e);
        rep.network_id = kNpcNetId + static_cast<std::uint32_t>(i); // distinct from avatar ids
        rep.type_id = 1u; // "animal" archetype (client picks the mesh)
        // GOAP agent: needs drive planning; the planner (GameSession tick slot 2)
        // writes the winning action into ActionPlanComponent each replan.
        auto& agent = registry.emplace<Luminumbra::Components::InstinctAgentComponent>(e);
        agent.actor_id = "npc-" + std::to_string(i);
        agent.archetype = "animal";
        agent.replan_interval_ticks = 10;
        auto& needs = registry.emplace<Luminumbra::Components::NeedsComponent>(e);
        needs.needs = {Luminumbra::Components::Need{"thirst", 0.8f, 0.005f}};
        auto& loco = registry.emplace<Luminumbra::Components::LocomotionProfile>(e);
        loco.move_speed = 2.0f;
        loco.arrival_radius = 1.5f;
        loco.slow_radius = 4.0f;
        if (!runner.AttachNpc(
                e, {luminumbra::body::BodyKind::Creature, static_cast<std::uint64_t>(i), 1})) {
            registry.destroy(e);
            return 1;
        }
        npc_recs.push_back({e, Luminumbra::Vec3(bx, by, bz)});
    }

    //  one server-authoritative ballistic ARROW (type_id 2). Fired at tick 10,
    // integrated under gravity, despawned (reliable removed_id) on ground-hit/timeout.
    constexpr std::uint32_t kArrowNetId = 2000u;
    constexpr std::uint64_t kArrowFireTick = 10;
    auto* physics = runner.Session()->GetPhysicsSystem();
    entt::entity arrow_entity = entt::null;
    JPH::BodyID arrow_body; //  real Jolt dynamic body
    bool arrow_active = false;
    bool arrow_seen_by_client = false;
    bool arrow_despawn_signalled = false;

    std::uint64_t executed = 0;
    // Refusals share the requested tick budget; permanent pressure reaches the stall path.
    const std::uint64_t max_preparation_retries = options.ticks;
    std::uint64_t preparation_retries = 0;
    while (executed < options.ticks) {
        // Client -> server: full +X movement input for its avatar this tick.
        Luminumbra::Net::UsercmdMsg cmd;
        cmd.tick = executed + 1;
        cmd.player_id = controlled;
        cmd.move_x = 32767; // normalized +1.0
        cmd.move_z = 0;
        if (!movement.Send(client, cmd))
            return 1;
        server.PumpInbound();
        if (!runner.SetAvatarMove(1))
            return 1;
        //  polish: GOAP-driven NPC locomotion. The planner ran inside the
        // PREVIOUS RunFixedTicks (GameSession tick slot 2) and wrote each NPC's
        // ActionPlanComponent; the locomotion executor turns that plan into a wish
        // velocity toward the planned target (seek + arrival). One-tick coupling
        // (plan from  steers N) -- the same pattern the avatar usercmd uses --
        // and fully deterministic (pure function of registry state).
        {
            luminumbra::ai::RunInstinctLocomotionOnTick(registry);
            for (std::size_t i = 0; i < npc_recs.size(); ++i) {
                glm::vec2 wish(0.0f);
                if (const auto* intent =
                        registry.try_get<Luminumbra::Components::LocomotionIntentComponent>(
                            npc_recs[i].e)) {
                    wish = intent->wish_xz;
                }
                if (!runner.SetNpcMove(
                        npc_recs[i].e, Luminumbra::Systems::PhysicsSystem::kInvalidAvatar, wish))
                    return 1;
            }
        }

        const auto step = runner.RunFixedTicks(1);
        executed += step.ticks_executed;
        if (step.ticks_executed == 0 && !step.region_fault &&
            preparation_retries < max_preparation_retries) {
            ++preparation_retries;
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            continue;
        }
        if (step.region_fault || step.ticks_executed == 0) {
            LUMINUMBRA_CORE_ERROR("replicate: tick {} did not advance", executed + 1);
            return 1;
        }
        // arrow lifecycle with REAL JOLT PHYSICS. Fire once -> a dynamic
        // sphere body that arcs under gravity and COLLIDES with the terrain; its
        // body position drives the replicated transform; despawn (reliable removed_id)
        // when the body comes to rest (sleeps) or times out.
        std::vector<std::uint32_t> tick_removed;
        if (options.arrow && !arrow_active && arrow_entity == entt::null &&
            executed == kArrowFireTick && physics) {
            const Luminumbra::Vec3 from =
                runner.Avatars().empty() ? npc_origin : runner.Avatars()[controlled].position;
            const Luminumbra::Vec3 spawn_pos(from.x, from.y + 1.2f, from.z);
            arrow_body = physics->create_dynamic_sphere(
                spawn_pos, Luminumbra::Vec3(10.0f, 6.0f, 0.0f), 0.12f);
            if (arrow_body.IsInvalid()) {
                LUMINUMBRA_CORE_ERROR("replicate: arrow body admission refused");
                return 1;
            }
            arrow_entity = registry.create();
            auto& tf = registry.emplace<Luminumbra::Components::TransformComponent>(arrow_entity);
            tf.position = spawn_pos;
            auto& rep = registry.emplace<Luminumbra::Components::ReplicatedComponent>(arrow_entity);
            rep.network_id = kArrowNetId;
            rep.type_id = 2u; // "arrow"
            arrow_active = true;
        }
        if (arrow_active && physics && registry.valid(arrow_entity)) {
            // Jolt stepped the body in RunFixedTicks above; mirror its position.
            const Luminumbra::Vec3 apos = physics->get_body_position(arrow_body);
            registry.patch<Luminumbra::Components::TransformComponent>(
                arrow_entity, [&](auto& transform) { transform.position = apos; });
            // Despawn when the body comes to REST on the terrain (Jolt slept it), or it
            // fell below the world (no collision under it), or it times out -- whichever
            // first. Reliable removed_id that snapshot either way.
            const bool rested =
                executed > kArrowFireTick + 5 && !physics->body_is_active(arrow_body);
            const bool fell_through = apos.y < npc_origin.y - 30.0f;
            const bool expired = executed > kArrowFireTick + 60; // 2 s @30 Hz
            if (rested || fell_through || expired) {
                physics->destroy_body(arrow_body);
                arrow_body = JPH::BodyID();
                registry.destroy(arrow_entity);
                arrow_entity = entt::null;
                arrow_active = false;
                tick_removed.push_back(kArrowNetId); // reliable despawn this snapshot
            }
        }

        if (!runner.BroadcastBodies())
            return 1;
        client.PumpInbound(); // apply snapshot (most-recent-wins) + ack
        server.PumpInbound(); // drain the ack

        //  observe: did the client see the typed arrow + its reliable despawn?
        if (ClientRecord(server, client, kArrowNetId))
            arrow_seen_by_client = true;
        else if (arrow_seen_by_client && !arrow_active)
            arrow_despawn_signalled = true;
    }

    // Verify the client mirrors the server's authoritative avatars.
    const auto& avatars = runner.Avatars();
    const float final_x = avatars.empty() ? 0.0f : avatars[controlled].position.x;
    // The controlled avatar walked +X under network input (>= ~0.5 m over the run).
    const bool moved = (final_x - initial_x) > 0.5f;
    // Client mirrors avatars + the N replicated NPCs.
    const std::size_t expected_entities = avatars.size() + static_cast<std::size_t>(options.npcs);
    const auto& records = client.body_replication().records();
    const bool size_ok = records.size() == expected_entities;
    // Every NPC reached the client under its own network id.
    std::size_t npc_seen = 0;
    for (int i = 0; i < options.npcs; ++i) {
        if (ClientRecord(server, client, kNpcNetId + static_cast<std::uint32_t>(i)))
            ++npc_seen;
    }
    const bool npcs_ok = npc_seen == static_cast<std::size_t>(options.npcs);
    //  polish: verify the GOAP locomotion actually STEERED the NPCs -- every
    // NPC must have ended meaningfully CLOSER to the water hole it planned toward
    // (not just replicated). This is the behavioural assert for action->locomotion.
    bool npcs_approached_water = true;
    double min_npc_approach_m = 1e9;
    if (options.npcs > 0 && water_opportunity != entt::null && registry.valid(water_opportunity)) {
        const Luminumbra::Vec3 w =
            registry.get<Luminumbra::Components::TransformComponent>(water_opportunity).position;
        auto dist_xz = [&](const Luminumbra::Vec3& p) {
            const float dx = p.x - w.x, dz = p.z - w.z;
            return std::sqrt(dx * dx + dz * dz);
        };
        for (const NpcRec& n : npc_recs) {
            if (!registry.valid(n.e)) {
                npcs_approached_water = false;
                continue;
            }
            const Luminumbra::Vec3 end =
                registry.get<Luminumbra::Components::TransformComponent>(n.e).position;
            const double approached = static_cast<double>(dist_xz(n.start) - dist_xz(end));
            min_npc_approach_m = std::min(min_npc_approach_m, approached);
            if (approached < 2.0)
                npcs_approached_water = false; // >= 2 m closer
        }
    } else {
        min_npc_approach_m = 0.0;
    }
    //  if an arrow was fired, the client must have SEEN it (typed) in flight AND
    // received its reliable despawn.
    const bool arrow_ok = !options.arrow || (arrow_seen_by_client && arrow_despawn_signalled);
    double max_pos_err = 0.0;
    bool ids_ok = size_ok;
    for (const auto& avatar : avatars) {
        if (const auto* record = ClientRecord(server, client, avatar.player_id))
            max_pos_err = std::max(max_pos_err, PositionError(*record, avatar.position));
        else
            ids_ok = false;
    }
    const auto acked_seq = server.AckedSnapshotSeq(1);
    const bool acked = acked_seq > 0;
    // bandwidth: MEASURED per-client snapshot bytes (vs the research estimate).
    // est kbps per client = bytes * a realistic 20 Hz snapshot rate * 8 / 1000.
    const std::size_t snapshot_bytes = server.last_broadcast_max_client_bytes();
    const double est_kbps_per_client = static_cast<double>(snapshot_bytes) * 20.0 * 8.0 / 1000.0;
    const bool passed = size_ok && ids_ok && npcs_ok && npcs_approached_water && arrow_ok &&
                        max_pos_err < 0.01 && acked && moved && executed == options.ticks;

    nlohmann::json artifact{
        {"schema", "luminumbra.replication_smoke.v1"},
        {"generated_by", "luminumbra_server_app --replicate ( )"},
        {"preset", options.preset},
        {"seed", options.seed},
        {"ticks", options.ticks},
        {"avatar_count", avatars.size()},
        {"client_has_snapshot", !records.empty()},
        {"client_entity_count", records.size()},
        {"final_snapshot_seq", client.body_replication().snapshot_seq()},
        {"acked_snapshot_seq", acked_seq},
        {"max_position_error_m", max_pos_err},
        {"controlled_avatar", controlled},
        {"controlled_dx_m", final_x - initial_x},
        {"snapshot_bytes_per_client", snapshot_bytes},
        {"est_kbps_per_client_at_20hz", est_kbps_per_client},
        {"npc_count", options.npcs},
        {"npcs_replicated", npc_seen},
        {"npcs_ok", npcs_ok},
        {"npcs_approached_water", npcs_approached_water},
        {"min_npc_approach_m", min_npc_approach_m},
        {"arrow_fired", options.arrow},
        {"arrow_seen_by_client", arrow_seen_by_client},
        {"arrow_despawn_signalled", arrow_despawn_signalled},
        {"arrow_ok", arrow_ok},
        {"size_ok", size_ok},
        {"ids_ok", ids_ok},
        {"ack_flowed", acked},
        {"input_moved_avatar", moved},
        {"passed", passed},
    };

    const fs::path save_dir = runner.Session() ? runner.Session()->GetWorldSaveDir() : fs::path();
    runner.Shutdown();
    if (!save_dir.empty()) {
        std::error_code ec;
        fs::remove_all(save_dir, ec);
    }

    if (!options.artifact_path.empty()) {
        const fs::path artifact_path(options.artifact_path);
        std::error_code ec;
        if (artifact_path.has_parent_path())
            fs::create_directories(artifact_path.parent_path(), ec);
        std::ofstream out(artifact_path);
        if (!Luminumbra::Server::WriteJsonArtifact(out, artifact, options.artifact_path)) {
            return 1;
        }
        LUMINUMBRA_CORE_INFO("Replicate artifact written: {}", options.artifact_path);
    }

    if (!passed) {
        LUMINUMBRA_CORE_ERROR(
            "Replicate smoke FAILED: size_ok={} ids_ok={} npcs_ok={} npcs_approached_water={} (min "
            "{:.2f} m) "
            "arrow_ok={} max_pos_err={:.4f} acked={} moved={} (dx={:.2f}) ticks={}/{}",
            size_ok,
            ids_ok,
            npcs_ok,
            npcs_approached_water,
            min_npc_approach_m,
            arrow_ok,
            max_pos_err,
            acked,
            moved,
            final_x - initial_x,
            executed,
            options.ticks);
        return 1;
    }
    LUMINUMBRA_CORE_INFO("Replicate smoke passed: {} avatars mirrored to client (seq={}, "
                         "acked_seq={}, max_pos_err={:.4f} m); "
                         "network input walked avatar {} +{:.2f} m in X; {} GOAP NPCs approached "
                         "water (min {:.2f} m closer); "
                         "bandwidth {} B/snapshot/client (~{:.1f} kbps @20Hz)",
                         avatars.size(),
                         client.body_replication().snapshot_seq(),
                         acked_seq,
                         max_pos_err,
                         controlled,
                         final_x - initial_x,
                         options.npcs,
                         min_npc_approach_m,
                         snapshot_bytes,
                         est_kbps_per_client);
    return 0;
}

// Explicit headless body fixture. No CLI path selects this overload. The
// caller owns the NetworkSim and the roster so loss, retries and changes of
// storage order do not reconstruct the connection or restart its clock.
bool RunReplicate(Luminumbra::Net::NetworkSim& network,
                  Luminumbra::Net::ReplicationServer& server,
                  Luminumbra::Net::ReplicationClient& client,
                  luminumbra::body::BodyRegistry& group,
                  const Luminumbra::Net::BodyPredictionProxy& proxy,
                  std::uint32_t profile_epoch,
                  const std::vector<Luminumbra::Net::BodyInterestCandidate>& visible) {
    namespace body = luminumbra::body;
    namespace net = Luminumbra::Net;
    network.Tick();
    server.PumpInbound();
    const auto id = client.player_id();
    const auto* inbox = server.BodyInbox(id);
    if (!inbox || group.empty() || group.size() > net::kMaxBodyPageRecords ||
        proxy.candidates.size() > body::kSweepCandidateBudget)
        return false;
    // The A1 ledger includes a diagnostic log. This fixture only copies a
    // bounded log, and leaves it with the inbox after extracting new results.
    constexpr auto max_receipts =
        net::kBodyHistoryTicks * (2 * body::kMaxNewEdgesPerCommand + body::kMaxQueuedEdges);
    if (inbox->ledger().history().size() > max_receipts)
        return false;
    auto scratch = group;
    auto* owner = scratch.Find(inbox->ledger().state().key);
    if (!owner || owner->ledger.state().tick != inbox->consumed_tick())
        return false;
    // Resolve once, in the stage-major pipeline. Commit exactly its settled
    // state and new receipts to the transport ledger only after group success.
    owner->ledger = inbox->ledger();
    const auto first = owner->ledger.history().size();
    const auto tick = owner->ledger.next_tick();
    body::StepHooks hooks;
    hooks.candidates = [&](const body::BodyKey&,
                           const body::BodyState& state,
                           body::CandidateSet& set,
                           body::WorkBudget& budget) {
        return proxy.Gather(state, set, budget);
    };
    const auto step = body::StepBodies(scratch, tick, hooks);
    if (step.status != body::StepStatus::Published || step.published.size() != group.size())
        return false;
    const auto bytes = net::EncodeBodyCorrection(scratch, profile_epoch, proxy.revision);
    if (bytes.empty())
        return false;
    body::ResolvedTick committed;
    committed.tick = tick;
    committed.next = owner->ledger.state();
    const auto& receipts = owner->ledger.history();
    committed.receipts.assign(receipts.begin() + static_cast<std::ptrdiff_t>(first),
                              receipts.end());
    committed.resync_requested = owner->ledger.resync_requested();
    if (!server.CommitBodyTick(id, std::move(committed)))
        return false;
    owner->ledger = body::IntentLedger(owner->ledger.state(), owner->ledger.verb_support());
    group = std::move(scratch);
    if (server.SendBodyState(id, bytes, tick) != net::ReplicationServer::BodySend::Sent ||
        server.BroadcastBodySnapshots(tick, visible, 48000).sent == 0)
        return false;
    client.PumpInbound();
    server.PumpInbound();
    return true;
}
