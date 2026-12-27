#pragma once

// Authoritative-server replication endpoints. Wires the wire protocol
// (Usercmd / Snapshot / Ack) and reliability layer
// (SnapshotReceiver / UsercmdReceiver) onto the engine's ILockstepTransport seam
// (LoopbackTransport for tests and socket transports in production). This is
// the server<->client message loop, independent of the sim:
//
//   ReplicationServer  — one per dedicated server. Holds a per-client link
//     (transport + inbound UsercmdReceiver + outbound snapshot seq). Builds and
//     broadcasts a SnapshotMsg from an authoritative entity-state set the sim
//     supplies, and drains inbound Usercmd/Ack (most-recent-wins per client).
//
//   ReplicationClient  — one per connected player. Sends its per-tick Usercmd
//     upstream and applies inbound snapshots most-recent-wins (SnapshotReceiver),
//     auto-acking the newest. Exposes the current authoritative snapshot for the
//     renderer to interpolate remote avatars.
//
// Engine-generic + world_hash-neutral: this is render/transport-side glue; the
// authoritative sim state is supplied to BroadcastSnapshot and consumed from
// LatestUsercmd by the caller (the server tick / the client input+render).
//
// SCALE PATH: server-authoritative delta replication here -- NOT
// lockstep -- is THE 20-32+ player session path. Delta-vs-acked (default at scale) +
// chunk-AOI bound per-client egress by local density, not headcount; one slow/leaving
// client never shared-fate-stalls the others. Architecture: docs/networking-scale-
// architecture.md. Lockstep (LockstepSession.h) is the determinism oracle / small co-op.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "../containers/ContainerReplication.h"
#include "../fields/TraceFieldReplication.h"
#include "../persistence/DestructionPersistence.h"
#include "BodyCommands.h" // body command envelope, inbox, sender
#include "ComponentReplication.h"
#include "LockstepSession.h"  // ILockstepTransport
#include "ReplicationDelta.h" // MakeSnapshotDelta / ApplySnapshotDelta
#include "ReplicationProtocol.h"
#include "luminumbra/core/Types.h"

namespace Luminumbra::Net {

class BodyPrediction;
class BodySnapshotInterpolator;

class ReplicationServer {
public:
    // Registers a connected client on its transport. client_id is the player id.
    void AddClient(std::uint32_t client_id, ILockstepTransport* transport);
    void RemoveClient(std::uint32_t client_id);
    [[nodiscard]] std::size_t client_count() const {
        return m_clients.size();
    }
    [[nodiscard]] bool has_client(std::uint32_t client_id) const {
        return m_clients.count(client_id) != 0;
    }

    //  persistent-server lifecycle. Removes any client whose transport peer
    // has cleanly disconnected (IsPeerConnected==false) and returns the removed
    // client ids, so the caller can despawn those players' avatars. Call after
    // PumpInbound (so a peer's queued frames are drained before it's pruned).
    // Surviving clients are untouched. Drain-then-prune = a clean leave, not a desync.
    std::vector<std::uint32_t> PruneDisconnectedClients();

    //  area-of-interest radius (mm). When > 0, each client's snapshot is
    // SCOPED to entities within this radius of THAT client's own avatar (the entity
    // whose id == client_id), so a 20-player world does not send everyone to
    // everyone (research mp-interest-management.md). 0 (default) = disabled = full
    // set. The client's own avatar is ALWAYS included.
    void SetAoiRadiusMm(std::int64_t radius_mm) {
        m_aoi_radius_mm = radius_mm;
    }
    [[nodiscard]] std::int64_t aoi_radius_mm() const {
        return m_aoi_radius_mm;
    }

    //  polish: CHUNK-INDEX area of interest (research mp-interest-management.md
    // "AOI reuses the existing chunk index"). Buckets entities by their horizontal
    // (X/Z) streaming chunk ONCE per broadcast, then sends each client only the
    // entities within `chunk_radius` chunks (Chebyshev) of its OWN avatar's chunk --
    // aligned with the grid the world actually streams on. Scales as
    // O(E + clients * (2r+1)^2) instead of the mm-radius path's O(clients * E), so a
    // 20+ player world with many entities stays cheap. Takes PRECEDENCE over the mm
    // radius when enabled. Intentionally defaults to radius 3 chunks (previously disabled)
    // to bound entity fanout and bandwidth. SetAoiChunkRadius(-1, CHUNK_SIZE_X * 1000)
    // disables chunk AOI; any chunk_radius < 0 does so. With the default mm radius 0,
    // this restores the full entity set; SetAoiRadiusMm(0) also clears a custom mm radius.
    void SetAoiChunkRadius(int chunk_radius, std::int64_t chunk_size_mm) {
        m_aoi_chunk_radius = chunk_radius;
        m_aoi_chunk_size_mm = chunk_size_mm;
    }
    [[nodiscard]] int aoi_chunk_radius() const {
        return m_aoi_chunk_radius;
    }

    //  ack-driven DELTA-vs-acked snapshot compression (the bandwidth win
    // that makes 20-32+ players affordable). Intentionally enabled by default (previously off)
    // to reduce snapshot bandwidth. SetDeltaCompression(false) restores full snapshots.
    // When ON, each client is sent only what CHANGED since the snapshot it last ACKed
    // (MakeSnapshotDelta), tagged with that baseline's seq (delta_from_seq); the client
    // reconstructs the full set (ApplySnapshotDelta). Loss-tolerant by construction: the server
    // keeps deltaing against the last-ACKED baseline until a newer ack arrives, so a dropped delta
    // is recovered by the next one (no stranded client). Validate over NetworkSim (injected
    // loss/jitter) -- the single-PC unblocker for this slice.
    void SetDeltaCompression(bool on) {
        m_delta = on;
    }
    [[nodiscard]] bool delta_compression() const {
        return m_delta;
    }

    // OUTBOUND BACKPRESSURE POLICY. Default-OFF:
    // while off, BroadcastSnapshot is byte-identical to the pre-policy send path (the canonical
    // baselines + every existing backpressure/soak test hold, and ThrottledFrames stays 0).
    // When ON, a client whose per-client outbound queue crosses the high-water mark is
    // ESCALATED rather than piled onto:
    //   (1) THROTTLE  -- stop producing new snapshots for it (space the cadence), bumping
    //       ThrottledFrames, while still draining whatever is already queued;
    //   (2) KEYFRAME  -- if it stays behind, drop its piled delta backlog and resync it with a
    //       single FULL snapshot (delta_from_seq==0) it can apply standalone, not more deltas;
    //   (3) DISCONNECT -- if it never drains past the deadline, kick it (Close + remove from the
    //       client set) and enqueue its avatar despawn so surviving clients are unaffected.
    // The 20-32 player session ENABLES this on the server send path (docs/networking-scale-
    // architecture.md), exactly as it enables delta compression. Thresholds are named + tunable
    // (kThrottleHighWaterMark etc.); their exact values await  soak calibration.
    void SetBackpressurePolicy(bool on) {
        m_backpressure_policy = on;
    }
    [[nodiscard]] bool backpressure_policy() const {
        return m_backpressure_policy;
    }

    // Builds a SnapshotMsg from the authoritative entity set and sends it to every
    // connected client (each its own monotonically increasing seq + acked_usercmd_
    // tick). When AOI is enabled the per-client `entities` is filtered to that
    // client's area of interest. (Delta-vs-acked compression is a later step.)
    void BroadcastSnapshot(std::uint64_t server_tick,
                           const std::vector<ReplEntityState>& entities,
                           const std::vector<std::uint32_t>& removed_ids = {});

    // Borrow a sized entity source for a synchronous broadcast. Each reader result
    // must remain valid until the call returns, including during AOI gathering.
    void BroadcastSnapshot(std::uint64_t server_tick,
                           std::size_t entity_count,
                           const std::function<const ReplEntityState&(std::size_t)>& read_entity,
                           const std::vector<std::uint32_t>& removed_ids = {});

    // Shares at most 1024 receive polls and a 256 KiB payload threshold across
    // all clients and nested drains per call (plus one frame, at most 64 MiB).
    // Saturation retains messages and closing links for later calls. Usercmd
    // is newest-wins and Ack is monotonic. Non-blocking.
    void PumpInbound();

    // Per-peer reliable stream. The byte limit includes framing and bounds even
    // the first mandatory record of the destruction codec.
    std::size_t
    BroadcastDestruction(const entt::registry& registry,
                         std::size_t budget = Persistence::kDefaultReplicationBudgetBytes);

    // Prop container replication (separate frame kinds; the entity snapshot path is untouched).
    // For every connected client, sends the containers whose revision differs from what that
    // client has acked, within `budgets`, restricted to what `interest_for(client_id)` admits
    // (no filter: everything). Containers beyond the budget go out on later calls once earlier
    // ones are acked. The lock code is never part of the payload. Frames are unreliable and
    // best effort: a refused send is simply retried on the next call because the delta is
    // computed against acked state. Returns the number of frames queued to transports.
    using ContainerInterestFactory = std::function<Containers::InterestFilter(std::uint32_t)>;
    std::size_t BroadcastContainerDeltas(std::uint64_t server_tick,
                                         const entt::registry& registry,
                                         const Containers::ContainerReplBudgets& budgets = {},
                                         const ContainerInterestFactory& interest_for = {});
    // Revisions this client has acknowledged (empty for an unknown client).
    [[nodiscard]] const Containers::AckedRevisions* ContainerAcked(std::uint32_t client_id) const;

    // Simulated ground trace field replication (separate TraceDelta/TraceAck frame kinds;
    // entity Snapshot/Ack wire bytes are untouched). Sends compact cell summaries changed
    // or removed since each client's acked revisions so live clients and late joiners converge
    // to the server's trace field state under bounded per-frame record/byte budgets.
    using TraceInterestFactory = std::function<world::TraceInterestFilter(std::uint32_t)>;
    std::size_t BroadcastTraceDeltas(std::uint64_t server_tick,
                                     const world::SimulatedTraceField& field,
                                     const world::TraceReplBudgets& budgets = {},
                                     const TraceInterestFactory& interest_for = {});
    [[nodiscard]] const world::TraceAckedRevisions* TraceAcked(std::uint32_t client_id) const;

    // Sends each client at most one reliable frame, within `budget` bytes, towards the
    // current required module components. A client that joins late gets all of them.
    // Returns the number of frames sent; without registered components that is none.
    // `error` says why the state could not be encoded, and then nothing is sent.
    std::size_t BroadcastComponents(std::uint64_t server_tick,
                                    const ComponentRegistry& components,
                                    const entt::registry& registry,
                                    std::string& error,
                                    std::size_t budget = kDefaultComponentBudgetBytes);

    // ---- Body command traffic (opt-in; fresh tags only; see BodyCommands.h) ----
    // Registers a connected client as a body client once its transport completed the
    // positive body handshake. Body frames from any other client are dropped. False
    // when the client is unknown or already registered.
    bool AddBodyClient(std::uint32_t client_id, const BodyInboxConfig& config);
    // The client's inbox, or null when it is not a body client.
    [[nodiscard]] BodyCommandInbox* BodyInbox(std::uint32_t client_id);
    // Commits the next tick of a body client, then sends the consumption acknowledgement
    // (unreliable) and any new terminal edge results (reliable). False, with nothing
    // sent, when the client is not a body client or the tick is not the next one.
    bool CommitBodyTick(std::uint32_t client_id, body::ResolvedTick&& resolved);

    // ---- Body baselines ----
    enum class BodySend : std::uint8_t {
        Sent,
        NotBodyClient, // unknown client, or not registered for body traffic
        NoControl,     // no setup was sent yet, so there is no controlled body
        Refused,       // the content breaks a bound; nothing was sent, nothing truncated
        TransportBusy, // the transport did not take the frame
    };
    struct BodyBroadcastStats {
        std::uint32_t sent = 0;
        std::uint32_t refused = 0;
        std::uint32_t skipped = 0;
    };
    // Reliable, ordered setup (a new control: resets baselines, binds the controlled
    // body to its net id) or effect. Shares the result sequence space.
    BodySend SendBodyControl(std::uint32_t client_id,
                             BodyControlKind kind,
                             std::uint64_t controlled_key,
                             const std::vector<std::uint8_t>& payload);
    // Unreliable owner state of the controlled body (canonical bytes, at most 4096).
    BodySend SendBodyState(std::uint32_t client_id,
                           const std::vector<std::uint8_t>& canonical,
                           std::uint64_t server_tick);
    // Lossless companion of BroadcastSnapshot for body clients: each gets the complete
    // linked tree of its controlled body plus what fits nearby, as a delta against its
    // acknowledged set or a full one. Never trims the controlled group: a group that
    // does not fit is refused. Does not touch the legacy snapshot path.
    BodyBroadcastStats BroadcastBodySnapshots(std::uint64_t server_tick,
                                              const std::vector<BodyInterestCandidate>& candidates,
                                              std::int64_t radius_mm);
    [[nodiscard]] const BodyReplicationOut* BodyOut(std::uint32_t client_id) const;

    // The newest usercmd received from a client (for the sim to apply), or null.
    [[nodiscard]] const UsercmdMsg* LatestUsercmd(std::uint32_t client_id) const;
    [[nodiscard]] std::uint32_t AckedSnapshotSeq(std::uint32_t client_id) const;

    //  bandwidth telemetry from the LAST BroadcastSnapshot -- total bytes
    // sent across all clients + the largest single per-client snapshot (the
    // bound that matters per connection). Lets the gate report MEASURED bytes
    // (vs the research's estimate) and show AOI's effect.
    [[nodiscard]] std::size_t last_broadcast_total_bytes() const {
        return m_last_broadcast_total_bytes;
    }
    [[nodiscard]] std::size_t last_broadcast_max_client_bytes() const {
        return m_last_broadcast_max_client_bytes;
    }

    // per-client BACKPRESSURE + SNAPSHOT-AGING telemetry for the 32-client
    // soak gate (the p95 early-warning that a real large session is degrading). All values
    // are derived from transport/ack state -- none feeds world_hash (transport-side glue).
    //
    //  OutboundQueueDepth(id)  -- frames produced for this client but NOT yet flushed to
    //    its transport (a would-block / gone peer leaves them buffered). 0 while the peer
    //    keeps up. This is the endpoint-level backpressure signal; the bounded send queue
    // drains/drops it. PeakOutboundQueueDepth is its session high-water; a frame
    //    dropped on queue overflow bumps DroppedFrames (snapshots are unreliable, so the
    //    OLDEST is dropped -- most-recent-wins).
    //  SnapshotAge(id)         -- how many seqs behind this client's last-ACKed baseline is
    //    (last_sent_seq - acked_seq, ). 0 means it acked the latest; a climbing
    //    value flags a falling-behind client before it desyncs or stalls.
    //  QueueDepthP95 / SnapshotAgeP95 -- the across-connected-clients p95 the soak gate
    //    FAILs on if either exceeds budget. 0 when there are no clients.
    [[nodiscard]] std::uint32_t OutboundQueueDepth(std::uint32_t client_id) const;
    [[nodiscard]] std::uint32_t SnapshotAge(std::uint32_t client_id) const;
    [[nodiscard]] std::uint32_t PeakOutboundQueueDepth(std::uint32_t client_id) const;
    [[nodiscard]] std::uint64_t DroppedFrames(std::uint32_t client_id) const;
    [[nodiscard]] std::uint64_t ThrottledFrames(std::uint32_t client_id) const;
    [[nodiscard]] std::uint32_t QueueDepthP95() const;
    [[nodiscard]] std::uint32_t SnapshotAgeP95() const;

    // cumulative FORCED KEYFRAMES the backpressure policy sent to this client
    // (each replaces a piled delta backlog with one standalone full resync frame). 0 while the
    // policy is off or the client keeps up.
    [[nodiscard]] std::uint64_t ForcedKeyframes(std::uint32_t client_id) const;

    // Client ids disconnected during the most recent
    // BroadcastSnapshot (oversized frames, lost peers, or the backpressure deadline). Consume this
    // exactly like PruneDisconnectedClients' return -- despawn/free the player's server-side
    // state. Empty when nobody was dropped.
    [[nodiscard]] const std::vector<std::uint32_t>& DisconnectedClientsLastBroadcast() const {
        return m_disconnected_this_broadcast;
    }

private:
    template<typename EntityRange>
    void BroadcastSnapshotEntities(std::uint64_t server_tick,
                                   const EntityRange& entities,
                                   const std::vector<std::uint32_t>& removed_ids);

    struct ClientLink {
        ILockstepTransport* transport = nullptr;
        UsercmdReceiver inbound;
        bool close_pending = false;
        bool closed = false;
        std::uint32_t next_snapshot_seq = 1;
        // Container revisions this client has acked (bounded by kMaxAckedContainers).
        Containers::AckedRevisions container_acked;
        // Trace cell revisions this client has acked (bounded by kMaxAckedTraceCells).
        world::TraceAckedRevisions trace_acked;
        ComponentSender components;
        Persistence::ReplicationCursor destruction_cursor;
        std::vector<std::uint8_t> destruction_pending;
        std::size_t destruction_offset = 0;
        bool destruction_has_stages = false;
        //  per-client FULL (post-AOI) snapshots we have sent, keyed by seq,
        // so a delta can be computed against whichever one the client last ACKed.
        // Pruned below the acked seq (older baselines can never be referenced again).
        std::map<std::uint32_t, SnapshotMsg> sent_history;
        // per-client OUTBOUND send queue (backpressure substrate) + cumulative
        // telemetry. Each broadcast pushes the produced frame here, then flushes as far as the
        // transport accepts; temporary backpressure leaves frames buffered, so outbound.size
        // is the live queue-depth metric. Bounded by kOutboundQueueCap: overflow drops the OLDEST
        // (snapshots are unreliable / most-recent-wins) and increments dropped_frames. A connected
        // loopback/TCP peer accepts immediately, so the queue drains fully and the wire bytes stay
        // byte-identical to the prior direct-send path (existing baselines + determinism hold).
        std::deque<std::vector<std::uint8_t>> outbound;
        std::uint32_t peak_queue_depth = 0;
        std::uint64_t dropped_frames = 0;
        //   backpressure-policy state + metrics (active only when
        // m_backpressure_policy). throttled_frames: broadcasts whose new snapshot was SKIPPED to
        // space this client's cadence. forced_keyframes: full resync frames sent to it.
        // backed_up / over_hwm_streak: the escalation state machine -- backed_up latches when the
        // queue crosses the high-water mark and clears once it fully drains (hysteresis); the
        // streak counts consecutive backed-up broadcasts and drives keyframe -> disconnect.
        std::uint64_t throttled_frames = 0;
        std::uint64_t forced_keyframes = 0;
        bool backed_up = false;
        int over_hwm_streak = 0;
        // Body command traffic: present only for a registered body client.
        std::shared_ptr<BodyCommandInbox> body;
        std::shared_ptr<BodyReplicationOut> body_out;
        std::uint64_t body_controlled_key = 0;
        // Encoded reliable results not yet accepted by the transport, in send order.
        std::deque<std::vector<std::uint8_t>> body_reliable;
    };
    static bool DrainClientInbound(ClientLink& link, FrameReceiveBudget& work);
    static void DrainBodyFrame(ClientLink& link,
                               ReplMessageType type,
                               const std::vector<std::uint8_t>& frame,
                               FrameDelivery delivery);
    static void FlushBody(ClientLink& link);
    static bool CloseClientTransport(ClientLink& link, FrameReceiveBudget& work);
    std::optional<std::uint32_t> m_last_inbound_client;
    std::shared_ptr<const ComponentState> m_component_state;
    std::map<std::uint32_t, ClientLink> m_clients; // ordered -> deterministic broadcast order
    // Intentional bandwidth default: previously false; SetDeltaCompression(false)
    // restores full snapshots.
    bool m_delta = true;
    bool m_backpressure_policy = false; //  policy default-OFF (byte-identical fast path)
    static constexpr std::size_t kServerHistoryCap = 256; // bound per-client baseline retention
    static constexpr std::size_t kOutboundQueueCap =
        256; // bound per-client unflushed send backlog ()
    // Backpressure thresholds are calibrated against the 32-client loopback soak. A queue
    // depth above the observed p95 budget (16) starts throttling; sustained pressure forces a
    // keyframe after four broadcasts and disconnects after sixteen. High/low water marks give
    // the enter/leave hysteresis, and streaks count consecutive backed-up broadcasts.
    static constexpr std::uint32_t kThrottleHighWaterMark =
        16; // queue depth that starts throttling
    static constexpr std::uint32_t kBackpressureLowWaterMark =
        0;                                          // fully drained -> leave backed-up state
    static constexpr int kKeyframeResyncStreak = 4; // backed-up broadcasts -> force a full keyframe
    static constexpr int kDisconnectDeadlineStreak =
        16; // backed-up broadcasts w/o draining -> disconnect
    std::vector<std::uint32_t> m_disconnected_this_broadcast; //  drops from the last broadcast
    std::int64_t m_aoi_radius_mm = 0; // 0 = mm-radius AOI disabled (full set)
    // Intentional fanout default: previously -1 (disabled). Restore with
    // SetAoiChunkRadius(-1, CHUNK_SIZE_X * 1000); SetAoiRadiusMm(0) clears any mm AOI.
    int m_aoi_chunk_radius = 3;
    std::int64_t m_aoi_chunk_size_mm = CHUNK_SIZE_X * 1000; // chunk edge length (mm) for chunk AOI
    std::size_t m_last_broadcast_total_bytes = 0;
    std::size_t m_last_broadcast_max_client_bytes = 0;
    //  polish: PENDING despawns. PruneDisconnectedClients enqueues the
    // leaver's avatar id here; each BroadcastSnapshot folds the pending ids into
    // removed_ids and REPEATS them across a few snapshots (the snapshot is
    // unreliable, so a single despawn could be dropped -> a ghost entity). The
    // value is the remaining repeat count; entries decay to 0 and are erased.
    std::map<std::uint32_t, int> m_pending_removed_ids;
    static constexpr int kRemovalRepeatBroadcasts = 3;
};

class ReplicationClient {
public:
    ReplicationClient(std::uint32_t player_id,
                      ILockstepTransport* transport,
                      const Containers::ItemTraitsTable* items = nullptr)
        : m_player_id(player_id)
        , m_transport(transport) {
        if (items) {
            SetContainerItems(*items);
        }
    }

    // Sends one tick of input upstream (records the latest tick for the ack).
    // A terminal send failure applies snapshots in bounded batches before closing.
    // Continue with PumpInbound or SendUsercmd until the receive source drains.
    void SendUsercmd(const UsercmdMsg& cmd);

    // ---- Body command traffic (opt-in; fresh tags only; see BodyCommands.h) ----
    // Marks this client as a body client after the positive body handshake. Body
    // frames are ignored until then.
    void EnableBody() {
        m_body = true;
    }
    [[nodiscard]] bool body_enabled() const {
        return m_body;
    }
    // Explicit fixture adapter after body admission. With no adapter installed,
    // owner bytes and remote payloads stay opaque as before.
    void BindBodyPrediction(std::shared_ptr<BodyPrediction> prediction);
    [[nodiscard]] const BodySnapshotInterpolator* body_remotes() const {
        return m_remotes.get();
    }
    void RequestBodyBaseline();

    // Sibling of SendUsercmd: records one sealed command and sends the newest three
    // commands plus every outstanding edge id, unreliably. False when not enabled, the
    // command is not newer than the last one, or the transport refused the frame.
    bool SendBodyCommand(const body::BodyIntentV1& sealed,
                         std::uint32_t last_applied_state_seq = 0);
    // The consumption acknowledgement: the newest tick the host committed.
    [[nodiscard]] std::uint64_t body_consumed_tick() const {
        return m_body_sender.consumed_tick();
    }
    // Terminal edge results released since the last call, in the order the host sent them.
    [[nodiscard]] std::vector<body::EdgeReceipt> TakeBodyResults();
    [[nodiscard]] const BodyCommandSender& body_sender() const {
        return m_body_sender;
    }
    // Reliable setup and effect messages released since the last call, server order.
    [[nodiscard]] std::vector<BodyControlMsg> TakeBodyControls();
    // The owner state and remote records as last rebuilt from acknowledged baselines.
    [[nodiscard]] const BodyReplicationIn& body_replication() const {
        return m_body_in;
    }

    // Applies inbound snapshots (most-recent-wins) and ACKs the newest. Each
    // public call shares the server receive bounds across all nested drains;
    // pending terminal close retains the transport until an empty receive poll.
    void PumpInbound();

    [[nodiscard]] bool has_snapshot() const {
        return m_receiver.has_snapshot();
    }
    [[nodiscard]] const SnapshotMsg& snapshot() const {
        return m_receiver.current();
    }
    [[nodiscard]] std::uint32_t player_id() const {
        return m_player_id;
    }

    [[nodiscard]] const Persistence::DestructionRoster& destruction_mirror() const {
        return m_destruction_mirror;
    }

    // Supply the game's traits before receiving its first container frame.
    void SetContainerItems(const Containers::ItemTraitsTable& items) {
        m_containerItems = items;
    }

    // Client-side mirror of the containers the server has replicated to us, keyed by identity
    // id. Updated by PumpInbound; stale (older server tick) container frames are ignored.
    [[nodiscard]] const std::map<std::uint64_t, Containers::ContainerReplState>&
    container_mirror() const {
        return m_container_mirror;
    }
    // Container frames whose payload was refused (an earlier wire layout or damage).
    [[nodiscard]] std::uint64_t container_refused_frames() const {
        return m_container_refused_frames;
    }

    // Client-side mirror of the server-authoritative simulated trace field.
    // Updated by PumpInbound; stale (older server tick) trace frames are ignored.
    [[nodiscard]] const world::SimulatedTraceField& trace_mirror() const {
        return m_trace_mirror;
    }

    // Module components from the server. Give it this peer's registry before the first pump.
    [[nodiscard]] ComponentReceiver& components() {
        return m_components;
    }

private:
    void DrainInbound(FrameReceiveBudget& work);
    void ApplyDestructionFrame(const std::vector<std::uint8_t>& frame);
    Persistence::DestructionRoster m_destruction_mirror;
    std::vector<std::uint8_t> m_destruction_partial;
    void ApplyContainerFrame(const std::vector<std::uint8_t>& frame);
    void SendContainerAck();
    void ApplyTraceFrame(const std::vector<std::uint8_t>& frame);
    void SendTraceAck();
    void TransportDisconnected(FrameReceiveBudget& work);

    std::uint32_t m_player_id = 0;
    ILockstepTransport* m_transport = nullptr;
    std::map<std::uint64_t, Containers::ContainerReplState> m_container_mirror;
    std::optional<Containers::ItemTraitsTable> m_containerItems;
    std::uint64_t m_container_last_tick = 0;
    std::uint64_t m_container_refused_frames = 0;
    // Applied but not yet acknowledged to the server (merged, later wins).
    Containers::AckedRevisions m_container_ack_changed;
    std::set<std::uint64_t> m_container_ack_removed;
    ComponentReceiver m_components;
    world::SimulatedTraceField m_trace_mirror;
    std::uint64_t m_trace_last_tick = 0;
    world::TraceAckedRevisions m_trace_ack_changed;
    std::set<world::TraceCellKey> m_trace_ack_removed;
    bool m_disconnected = false;
    bool m_disconnect_pending = false;
    bool m_receive_drain_pending = false;
    bool m_ack_pending = false;
    SnapshotReceiver m_receiver;
    void ReleaseBodyReliable();
    void ReceiveOwner(const BodyStateMsg& state);
    void ReceiveRemotes(const BodySnapshotMsg& snapshot);
    std::shared_ptr<BodyPrediction> m_prediction;
    std::shared_ptr<BodySnapshotInterpolator> m_remotes;
    BodyIdTable::Ident m_owner_id;
    std::uint32_t m_owner_epoch = 0;
    std::uint64_t m_latest_body_input = 0;
    bool m_body = false;
    BodyCommandSender m_body_sender;
    BodyResultReceiver m_body_results;
    std::vector<body::EdgeReceipt> m_body_ready;
    BodyReplicationIn m_body_in;
    std::vector<BodyControlMsg> m_body_controls;
    std::uint64_t m_latest_usercmd_tick = 0;
    bool m_sent_any_usercmd = false;
    //  reconstructed FULL snapshots, keyed by seq, so an incoming delta can
    // be applied against the exact baseline it was deltaed from (delta_from_seq). A
    // full snapshot (delta_from_seq==0) is used directly. Bounded; oldest evicted.
    std::map<std::uint32_t, SnapshotMsg> m_recon_history;
    static constexpr std::size_t kClientHistoryCap = 256;
};

//  client-side REMOTE-ENTITY INTERPOLATION (research mp-prediction-
// reconciliation.md). Snapshots arrive at ~15-20 Hz; the client RENDERS remote
// entities at a time slightly in the past (render-behind) and LERPs between the
// two bracketing snapshots, so motion is smooth between updates. The time axis is
// the server_tick the snapshot carries (no wall-clock here -- the caller supplies
// the render tick-time, typically newest_tick - interp_delay_ticks). No
// EXTRAPOLATION past the newest snapshot (clamp) -- walking avatars change
// direction abruptly, so extrapolation overshoots (research default).
class SnapshotInterpolator {
public:
    explicit SnapshotInterpolator(std::size_t max_buffer = 32)
        : m_max(max_buffer) {}

    // Buffer a snapshot (kept sorted ascending by server_tick; duplicates by tick
    // replace; oldest evicted past max_buffer). Snapshots should already be most-
    // recent-wins de-duped upstream (SnapshotReceiver) but out-of-order pushes are
    // tolerated.
    void Push(const SnapshotMsg& snap);

    // Interpolated entity states at fractional server tick `tick_time`. Entities in
    // BOTH bracketing snapshots are position/yaw-lerped; entities in only one are
    // passed through. Clamps to the nearest snapshot outside the buffered range.
    [[nodiscard]] std::vector<ReplEntityState> Sample(double tick_time) const;

    [[nodiscard]] bool empty() const {
        return m_buf.empty();
    }
    [[nodiscard]] std::size_t buffered() const {
        return m_buf.size();
    }
    // Newest buffered server_tick (0 if empty) -- the caller subtracts the interp
    // delay from this to get the render tick-time.
    [[nodiscard]] std::uint64_t newest_tick() const {
        return m_buf.empty() ? 0u : m_buf.back().server_tick;
    }

private:
    std::vector<SnapshotMsg> m_buf; // ascending by server_tick
    std::size_t m_max;
};

//  LOCAL-PLAYER prediction + reconciliation (research mp-prediction-
// reconciliation.md). The client applies its OWN input immediately (predict, no
// wait for the server) and buffers each unacked usercmd. When an authoritative
// snapshot arrives (carrying acked_usercmd_tick), the client drops acked inputs,
// SNAPS its predicted position to the authoritative one, and REPLAYS the still-
// unacked inputs on top -- so the local avatar stays responsive yet converges to
// the server. Horizontal-only kinematic model (move axes in [-1,1] * speed);
// vertical is server-authoritative (gravity/terrain), not predicted. NOTE: the
// server steps Jolt CharacterVirtual, so a perfect match isn't guaranteed; the
// per-snapshot snap-then-replay bounds the error (render-side smoothing of the
// residual is a renderer concern). Engine-generic, world_hash-neutral.
class LocalPlayerPredictor {
public:
    struct Pos {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    LocalPlayerPredictor(float speed_ms = 4.0f, float dt_s = 1.0f / 30.0f)
        : m_speed(speed_ms)
        , m_dt(dt_s) {}

    void SetPosition(float x, float y, float z) {
        m_pos = {x, y, z};
    }

    // Apply this tick's input immediately (predict) and buffer it for reconcile.
    void RecordInput(std::uint64_t tick, float move_x, float move_z) {
        Step(m_pos, move_x, move_z);
        m_buffer.push_back({tick, move_x, move_z});
    }

    // Authoritative correction: drop inputs the server has folded in (tick <=
    // acked_tick), snap to the authoritative position, replay the rest on top.
    void Reconcile(float ax, float ay, float az, std::uint64_t acked_tick) {
        m_buffer.erase(std::remove_if(m_buffer.begin(),
                                      m_buffer.end(),
                                      [acked_tick](const Cmd& c) { return c.tick <= acked_tick; }),
                       m_buffer.end());
        m_pos = {ax, ay, az};
        for (const Cmd& c : m_buffer)
            Step(m_pos, c.move_x, c.move_z);
    }

    [[nodiscard]] Pos predicted() const {
        return m_pos;
    }
    [[nodiscard]] std::size_t pending_inputs() const {
        return m_buffer.size();
    }

private:
    struct Cmd {
        std::uint64_t tick;
        float move_x;
        float move_z;
    };
    void Step(Pos& p, float move_x, float move_z) const {
        p.x += move_x * m_speed * m_dt;
        p.z += move_z * m_speed * m_dt;
    }
    std::vector<Cmd> m_buffer; // unacked inputs, ascending tick
    Pos m_pos;
    float m_speed;
    float m_dt;
};

} // namespace Luminumbra::Net
