#pragma once

// Authoritative-server state replication protocol.
//
// The authoritative dedicated server sends each client an entity-state snapshot;
// clients send their per-tick USERCMD upstream and ACK the latest snapshot.
// This header defines the WIRE MESSAGES + their encode/decode only (the first
// tested sub-phase). It carries opaque framed bytes over the EXISTING
// ILockstepTransport seam (LoopbackTransport for tests now; a UDP socket
// transport), so no transport code is duplicated here.
//
// Wire discipline (identical to LockstepSession): fixed-width little-endian,
// length-prefixed strings/blobs, NO struct padding on the wire, NO float bit-
// twiddling -- floats are QUANTIZED to fixed-point integers (positions to mm,
// angles to milli-radians) so the wire form is compact and exactly reproducible.
//
// Determinism note: replication is server-authoritative, so it does NOT require
// cross-machine bit-exactness (the heavy lockstep tax is gone). Quantization
// here is for bandwidth + a stable wire form, not for a determinism hash.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Net {

inline constexpr char kReplMagic[5] = {'R', 'E', 'P', 'L', '1'};
inline constexpr std::uint16_t kReplProtocolVersion = 1;
inline constexpr std::size_t kUsercmdPayloadBytes = 19;

// Fixed-point quantization scales (encode = round(value * scale)).
inline constexpr float kReplPosScale = 1000.0f;   // metres -> millimetres
inline constexpr float kReplAngleScale = 1000.0f; // radians -> milli-radians

enum class ReplMessageType : std::uint8_t {
    Usercmd = 0x01,  // client -> server: one tick of player input
    Snapshot = 0x02, // server -> client: authoritative entity-state set
    Ack = 0x03,      // client -> server: latest snapshot received + latest usercmd produced
    // Prop container state, carried as opaque payloads (the CNR1 delta and CNA1 ack codecs in
    // containers/ContainerReplication). They never change the Snapshot or Ack encodings above.
    ContainerDelta = 0x04, // server -> client: container records changed since the client's acks
    ContainerAck = 0x05,   // client -> server: container revisions the client now holds
    Destruction = 0x06,    // reliable, ordered stage deltas and rubble snapshots
    // Simulated ground trace field summaries (TDF1 delta and TDA1 ack codecs in
    // fields/TraceFieldReplication). They never change Snapshot or Ack encodings.
    TraceDelta = 0x07, // server -> client: trace cells changed/removed since the client's acks
    TraceAck = 0x08,   // client -> server: trace cell revisions the client now holds
    // Module components (net/ComponentReplication.h). Never sent without registered ones.
    Components = 0x09, // server -> client, reliable: slices of component deltas

    // Body protocol tags. They are fresh: none shares a byte with a lockstep message
    // (0x01..0x04) or a replication message (0x01..0x06), so the legacy
    // nineteen byte length rule never has to disambiguate them. A peer that did not
    // negotiate the body protocol never sends or accepts them.
    BodyHello = 0x10,      // joiner -> host, reliable: body identity and pins
    BodyHelloReply = 0x11, // host -> joiner, reliable: positive or negative reply
    BodyCommand = 0x12,    // client -> server, unreliable: current plus two prior commands
    BodyState = 0x13,      // server -> owner, unreliable: lossless full or delta owner state
    BodyControl = 0x14,    // either way, reliable: setup, control and baseline requests
    BodyResult = 0x15,     // server -> owner, reliable: terminal edge results, ordered
    BodySnapshot = 0x16,   // server -> client, unreliable: remote body records
    BodyAck = 0x17,        // client -> server, unreliable: applied state and snapshot seqs
};

inline constexpr std::uint8_t kFirstBodyTag = 0x10;
inline constexpr std::uint8_t kLastBodyTag = 0x17;

// True for the body tags above (handshake and data).
[[nodiscard]] inline bool IsBodyReplMessageType(ReplMessageType type) {
    const auto tag = static_cast<std::uint8_t>(type);
    return tag >= kFirstBodyTag && tag <= kLastBodyTag;
}
// Handshake tags are owned by admission; every other body tag is endpoint traffic.
[[nodiscard]] inline bool IsBodyHandshakeType(ReplMessageType type) {
    return type == ReplMessageType::BodyHello || type == ReplMessageType::BodyHelloReply;
}
// The one delivery class each body tag may travel on. Control, results and the
// handshake are applied exactly once in order, so they ride the reliable class;
// commands, state and snapshots are superseded by newer data, so they ride the
// unreliable class.
[[nodiscard]] inline bool BodyTagIsReliable(ReplMessageType type) {
    return type == ReplMessageType::BodyHello || type == ReplMessageType::BodyHelloReply ||
           type == ReplMessageType::BodyControl || type == ReplMessageType::BodyResult;
}

// One tick of a player's input (the opaque blob the server applies to that
// player's avatar). Movement axes are quantized [-1,1] -> [-32767,32767]; look
// yaw is carried for facing (render-side, never a sim-hash input).
struct UsercmdMsg {
    std::uint64_t tick = 0;
    std::uint32_t player_id = 0;
    std::int16_t move_x = 0;
    std::int16_t move_z = 0;
    std::int16_t yaw_mrad = 0;
    std::uint8_t action_bits = 0; // bit0 jump, bit1 crouch,... (game-defined)

    bool operator==(const UsercmdMsg& o) const {
        return tick == o.tick && player_id == o.player_id && move_x == o.move_x &&
               move_z == o.move_z && yaw_mrad == o.yaw_mrad && action_bits == o.action_bits;
    }
};

// One entity's replicated transform + class inside a snapshot (quantized).
// type_id lets the client instantiate the right mesh or behaviour (player,
// animal / NPC / projectile -- like a Quake3 eType / Source server-class index);
// anim_state is the current clip enum and anim_phase its normalized time
// (0..255 -> 0..1) -- NEVER joint data. All game-defined; the engine only carries them.
struct ReplEntityState {
    std::uint32_t entity_id = 0;
    std::int32_t px_mm = 0;
    std::int32_t py_mm = 0;
    std::int32_t pz_mm = 0;
    std::int16_t yaw_mrad = 0;
    std::uint8_t flags = 0;      // bit0 grounded, bit1 owned/predicted,... (game-defined)
    std::uint16_t type_id = 0;   // archetype/class (0 = default/player avatar)
    std::uint8_t anim_state = 0; // current clip enum (game-defined)
    std::uint8_t anim_phase = 0; // normalized clip time, 0..255

    bool operator==(const ReplEntityState& o) const {
        return entity_id == o.entity_id && px_mm == o.px_mm && py_mm == o.py_mm &&
               pz_mm == o.pz_mm && yaw_mrad == o.yaw_mrad && flags == o.flags &&
               type_id == o.type_id && anim_state == o.anim_state && anim_phase == o.anim_phase;
    }
};

// The server's authoritative entity-state set for one client at one tick.
// is a FULL set (baseline); delta-vs-acked compression + AOI scoping land in
// / -- the message already carries the seq + acked-usercmd fields they need.
struct SnapshotMsg {
    std::uint64_t server_tick = 0;
    std::uint32_t snapshot_seq = 0; // monotonically increasing per receiver
    //  the baseline seq this snapshot was DELTA-compressed against (Quake3
    // "deltaFrom"). 0 = a FULL snapshot (no baseline; decode it standalone). When
    // non-zero the receiver reconstructs the full set via ApplySnapshotDelta against
    // the snapshot it previously reconstructed at this seq. Ack-driven: the server
    // only ever deltas against a seq the client has ACKed, so a dropped delta never
    // strands the client (the next delta is still against the same acked baseline).
    std::uint32_t delta_from_seq = 0;
    std::uint64_t acked_usercmd_tick =
        0; // newest usercmd the server has folded in (reconciliation)
    std::vector<ReplEntityState> entities;
    //  explicit RELIABLE despawn -- ids that LEFT this client's set (died /
    // expired / left AOI). Full snapshots drop absent entities implicitly, but a
    // transient (a spent arrow) needs an explicit removal so a lost update can't
    // strand a ghost (Halo's "cosmetic one-shot events get lost" lesson).
    std::vector<std::uint32_t> removed_ids;
};

// Client -> server acknowledgement: the newest snapshot the client has applied
// (so the server can delta against it) + the newest usercmd the client produced.
struct AckMsg {
    std::uint32_t snapshot_seq = 0;
    std::uint64_t usercmd_tick = 0;
};

// --- Encode: each returns a complete framed message [u8 type][u32 len][payload]. ---
std::vector<std::uint8_t> EncodeUsercmd(const UsercmdMsg& m);
// Exact complete-frame size, including the five-byte replication envelope.
// Returns nullopt on arithmetic overflow; performs no allocation.
std::optional<std::size_t> SnapshotEncodedSize(std::size_t entity_count, std::size_t removed_count);
// Snapshot encoders return an empty vector if the complete frame would exceed
// kMaxFramePayloadBytes or its size overflows. No frame storage is allocated.
std::vector<std::uint8_t> EncodeSnapshot(const SnapshotMsg& m);
// Uses the supplied entity set with m's header and removals, avoiding an owning
// snapshot copy when a full broadcast can borrow the caller's entities.
std::vector<std::uint8_t> EncodeSnapshot(const SnapshotMsg& m,
                                         const std::vector<ReplEntityState>& entities);
// Sized, generated entity sets can be encoded without an owning vector. The
// reader is called only after the complete size has passed the transport limit.
std::vector<std::uint8_t>
EncodeSnapshot(const SnapshotMsg& m,
               std::size_t entity_count,
               const std::function<ReplEntityState(std::size_t)>& read_entity);
std::vector<std::uint8_t> EncodeAck(const AckMsg& m);

// Wraps an opaque container payload in the replication envelope [u8 type][u32 len][payload].
// `type` must be ContainerDelta or ContainerAck; returns an empty frame for any other type, an
// empty payload or one over kMaxContainerFramePayloadBytes.
inline constexpr std::size_t kMaxContainerFramePayloadBytes = 1u << 20;
std::vector<std::uint8_t> EncodeContainerFrame(ReplMessageType type,
                                               const std::vector<std::uint8_t>& payload);
// Wraps an opaque trace field payload in the replication envelope [u8 type][u32 len][payload].
// `type` must be TraceDelta or TraceAck; returns an empty frame for any other type, an empty
// payload or one over kMaxTraceFramePayloadBytes.
inline constexpr std::size_t kMaxTraceFramePayloadBytes = 1u << 20;
std::vector<std::uint8_t> EncodeTraceFrame(ReplMessageType type,
                                           const std::vector<std::uint8_t>& payload);

// A large rubble record can span several reliable frames. The last byte of the
// header distinguishes a complete packet from an ordered series of slices.
inline constexpr std::size_t kSliceHeaderBytes = 6;
inline constexpr std::size_t kDestructionHeaderBytes = kSliceHeaderBytes;
inline constexpr std::size_t kMaxDestructionPacketBytes = 4096;
std::vector<std::uint8_t> EncodeDestructionFrame(const std::vector<std::uint8_t>& packet,
                                                 std::size_t offset,
                                                 std::size_t limit);
bool DecodeDestructionFrame(const std::vector<std::uint8_t>& frame,
                            std::vector<std::uint8_t>& partial,
                            std::vector<std::uint8_t>& packet);
// The same slices for a component packet, up to kMaxComponentPacketBytes.
std::vector<std::uint8_t> EncodeComponentFrame(const std::vector<std::uint8_t>& packet,
                                               std::size_t offset,
                                               std::size_t limit);
bool DecodeComponentFrame(const std::vector<std::uint8_t>& frame,
                          std::vector<std::uint8_t>& partial,
                          std::vector<std::uint8_t>& packet);

// --- Decode: false on a short/garbled frame (truncation-robust). ---
bool PeekReplMessageType(const std::vector<std::uint8_t>& frame, ReplMessageType& out_type);
bool DecodeUsercmd(const std::vector<std::uint8_t>& frame, UsercmdMsg& out);
bool DecodeSnapshot(const std::vector<std::uint8_t>& frame, SnapshotMsg& out);
bool DecodeAck(const std::vector<std::uint8_t>& frame, AckMsg& out);
// Validates the envelope and that its type is `expected` (ContainerDelta or ContainerAck);
// `payload` changes only on success.
bool DecodeContainerFrame(const std::vector<std::uint8_t>& frame,
                          ReplMessageType expected,
                          std::vector<std::uint8_t>& payload);
// Validates the envelope and that its type is `expected` (TraceDelta or TraceAck);
// `payload` changes only on success.
bool DecodeTraceFrame(const std::vector<std::uint8_t>& frame,
                      ReplMessageType expected,
                      std::vector<std::uint8_t>& payload);

// ---------------------------------------------------------------------------
// Body protocol handshake (version 1 of the body wire). The identity below is
// everything both peers must agree on before a body is spawned. It travels in a
// reliable BodyHello (joiner to host) and is echoed in a reliable BodyHelloReply
// (host to joiner), so each side checks the other's pins. Only the command lead is
// negotiated (the smaller offer wins); every other field must match exactly.
// ---------------------------------------------------------------------------
inline constexpr char kBodyMagic[5] = {'B', 'O', 'D', 'Y', '1'};
inline constexpr std::uint16_t kBodyWireVersion = 1;
inline constexpr std::size_t kBodyDigestBytes = 32;
inline constexpr std::uint8_t kMaxBodyCommandLeadTicks = 8;
// BodyHello payload: magic plus the fixed identity block (167 bytes). A BodyHelloReply
// payload is three status bytes followed by the same block.
inline constexpr std::size_t kBodyIdentityPayloadBytes = 5 + 167;
inline constexpr std::size_t kBodyHelloReplyPayloadBytes = 3 + kBodyIdentityPayloadBytes;

enum class BodyRejectReason : std::uint8_t {
    None = 0,
    Version = 1,
    RulesRevision = 2,
    Residency = 3,
    TickRate = 4,
    Precision = 5,
    BodyDigest = 6,
    RigDigest = 7,
    ItemDigest = 8,
    ModuleDigest = 9,
    FeatureCaps = 10,
    Features = 11,
    PolicyEpoch = 12,
    Lead = 13,
    Malformed = 14,
};
inline constexpr std::uint8_t kBodyRejectReasonCount = 15;

struct BodyWireIdentity {
    std::uint16_t body_wire_version = kBodyWireVersion;
    std::uint32_t rules_revision = 0;
    std::uint8_t residency = 1; // 0 cosmetic or client, 1 authority
    std::uint16_t tick_rate_hz = 30;
    std::uint32_t pos_scale = static_cast<std::uint32_t>(kReplPosScale);
    std::uint32_t angle_scale = static_cast<std::uint32_t>(kReplAngleScale);
    // Lowercase SHA-256 hex, exactly 64 characters each.
    std::string body_digest;
    std::string rig_digest;
    std::string item_digest;
    std::string module_digest;
    // The session's feature caps (body::FeatureCaps field for field).
    std::uint16_t plugin_features = 0;
    std::uint16_t state_bytes = 0;
    std::uint16_t id_length = 0;
    std::uint16_t events = 0;
    // Allowed features: the effective verb support (body::VerbSupport).
    std::uint64_t core_handling_mask = 0;
    bool modules = false;
    std::uint32_t policy_epoch = 0;
    // Offered command lead in ticks (0..kMaxBodyCommandLeadTicks); negotiated down.
    std::uint8_t max_command_lead_ticks = 0;

    friend bool operator==(const BodyWireIdentity&, const BodyWireIdentity&) = default;
};

struct BodyHelloReplyMsg {
    bool accepted = false;
    BodyRejectReason reason = BodyRejectReason::None;
    std::uint8_t command_lead_ticks = 0; // the negotiated lead (accepted only)
    BodyWireIdentity host;               // the host's own identity, always present
};

// Empty when the identity can be encoded; otherwise names the first bad field.
[[nodiscard]] std::string BodyIdentityProblem(const BodyWireIdentity& identity);
// First field (in wire order) on which the two identities disagree, or None. The
// command lead is negotiated and is never compared.
[[nodiscard]] BodyRejectReason BodyIdentityMismatch(const BodyWireIdentity& local,
                                                    const BodyWireIdentity& peer);
[[nodiscard]] const char* BodyRejectText(BodyRejectReason reason);
// The lead both peers will use: the smaller of the two offers.
[[nodiscard]] std::uint8_t NegotiatedBodyLead(const BodyWireIdentity& local,
                                              const BodyWireIdentity& peer);

// Both encoders return an empty vector for an identity that fails BodyIdentityProblem.
std::vector<std::uint8_t> EncodeBodyHello(const BodyWireIdentity& identity);
std::vector<std::uint8_t> EncodeBodyHelloReply(const BodyHelloReplyMsg& reply);
// Decoders accept only the canonical encoding (re-encoding reproduces the frame).
bool DecodeBodyHello(const std::vector<std::uint8_t>& frame, BodyWireIdentity& out);
bool DecodeBodyHelloReply(const std::vector<std::uint8_t>& frame, BodyHelloReplyMsg& out);
// The version a BodyHello or BodyHelloReply frame claims, readable even when the rest
// of the layout belongs to a different version. False on a short or untagged frame.
bool PeekBodyWireVersion(const std::vector<std::uint8_t>& frame, std::uint16_t& version);

// ---------------------------------------------------------------------------
// Body state, remote snapshot and control messages
// ---------------------------------------------------------------------------
// Owner state and remote snapshots are lossless: they carry canonical bytes and
// exact integers, never quantised floats. A delta is only ever taken against a
// baseline the receiver acknowledged, and a receiver that cannot apply one asks for
// a replacement instead of keeping a partial result.

inline constexpr std::uint8_t kBodyStateVersion = 1;
inline constexpr std::uint8_t kBodySnapshotVersion = 1;
inline constexpr std::uint8_t kBodyControlVersion = 1;
// Owner state: the full canonical state fits 4096 bytes; a delta body is bounded the same.
inline constexpr std::size_t kMaxBodyOwnerStateBytes = 4096;
// Remote records: at most 256 bytes each, 32 per page. A controlled group that does not
// fit one page is refused, never truncated.
inline constexpr std::size_t kMaxBodyRecordBytes = 256;
inline constexpr std::size_t kMaxBodyPageRecords = 32;
inline constexpr std::size_t kBodyRecordHeaderBytes = 4 + 4 + 4 + 12 + 2;
inline constexpr std::size_t kMaxBodyRecordPayloadBytes =
    kMaxBodyRecordBytes - kBodyRecordHeaderBytes;
inline constexpr std::size_t kMaxBodyControlPayloadBytes = 256;

// FNV-1a 64 over the given bytes: the check that a rebuilt baseline is exact.
[[nodiscard]] std::uint64_t BodyHash64(const std::vector<std::uint8_t>& bytes);

// Owner state correction (unreliable). state_seq orders states; delta_from_seq is 0
// for a full state, else the acknowledged state the delta applies to. `bytes` holds
// the canonical state (full) or the byte runs (delta).
struct BodyStateMsg {
    std::uint32_t state_seq = 0;
    std::uint32_t delta_from_seq = 0;
    std::uint64_t server_tick = 0;
    std::uint64_t consumed_tick = 0; // newest tick the host committed for this body
    std::uint32_t control_epoch = 0;
    std::uint32_t net_id = 0;
    std::uint32_t generation = 0;
    std::uint64_t target_hash = 0;   // BodyHash64 of the full canonical state
    std::uint64_t baseline_hash = 0; // BodyHash64 of the baseline (delta only)
    std::vector<std::uint8_t> bytes;

    friend bool operator==(const BodyStateMsg&, const BodyStateMsg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyState(const BodyStateMsg& msg);
bool DecodeBodyState(const std::vector<std::uint8_t>& frame, BodyStateMsg& out);

// One remote body. net_id is the compact id; generation changes whenever the id is
// reused for another body. parent_net_id is 0 for a root, else the linked body.
struct BodyRecord {
    std::uint32_t net_id = 0;
    std::uint32_t generation = 0;
    std::uint32_t parent_net_id = 0;
    std::int32_t px_mm = 0;
    std::int32_t py_mm = 0;
    std::int32_t pz_mm = 0;
    std::vector<std::uint8_t> payload;

    friend bool operator==(const BodyRecord&, const BodyRecord&) = default;
};
[[nodiscard]] std::size_t EncodedBodyRecordSize(const BodyRecord& record);

// Remote snapshot (unreliable): a full set (delta_from_seq 0) or a delta that adds or
// replaces `records` and drops `removed`. target_hash covers the full resulting set.
struct BodySnapshotMsg {
    std::uint32_t snapshot_seq = 0;
    std::uint32_t delta_from_seq = 0;
    std::uint64_t server_tick = 0;
    std::uint32_t interest_epoch = 0;
    std::uint64_t target_hash = 0;
    std::vector<BodyRecord> records;
    std::vector<std::uint32_t> removed;

    friend bool operator==(const BodySnapshotMsg&, const BodySnapshotMsg&) = default;
};
// Hash of a full record set in canonical (net_id ascending) order.
[[nodiscard]] std::uint64_t BodyRecordSetHash(const std::vector<BodyRecord>& records);
// Empty when the message breaks a bound (page size, record size, id order, parent links
// in a full set, duplicate ids).
[[nodiscard]] std::vector<std::uint8_t> EncodeBodySnapshot(const BodySnapshotMsg& msg);
bool DecodeBodySnapshot(const std::vector<std::uint8_t>& frame, BodySnapshotMsg& out);
// A full set is well formed: unique ascending ids, bounded, every parent present, no
// cycle. Used by encode, by the receiver after applying a delta, and by the sender.
[[nodiscard]] bool BodyRecordSetValid(const std::vector<BodyRecord>& records);

enum class BodyControlKind : std::uint8_t {
    Setup = 1,  // control granted: binds the controlled body to its net id
    Effect = 2, // a one-shot effect that must apply once, in order
};

// Reliable setup and effect message. message_sequence is the one reliable order shared
// with BodyResult; a receiver applies messages strictly in that order.
struct BodyControlMsg {
    std::uint32_t message_sequence = 0;
    std::uint32_t control_epoch = 0;
    BodyControlKind kind = BodyControlKind::Setup;
    std::uint32_t net_id = 0;
    std::uint32_t generation = 0;
    std::vector<std::uint8_t> payload; // at most kMaxBodyControlPayloadBytes

    friend bool operator==(const BodyControlMsg&, const BodyControlMsg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyControl(const BodyControlMsg& msg);
bool DecodeBodyControl(const std::vector<std::uint8_t>& frame, BodyControlMsg& out);

// --- Quantization helpers (so the server/client agree on the mapping). ---
inline std::int32_t ReplQuantPos(float metres) {
    return static_cast<std::int32_t>(metres * kReplPosScale + (metres >= 0.0f ? 0.5f : -0.5f));
}
inline float ReplDequantPos(std::int32_t mm) {
    return static_cast<float>(mm) / kReplPosScale;
}
inline std::int16_t ReplQuantAngle(float radians) {
    const float v = radians * kReplAngleScale;
    return static_cast<std::int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}
inline float ReplDequantAngle(std::int16_t mrad) {
    return static_cast<float>(mrad) / kReplAngleScale;
}

// ---------------------------------------------------------------------------
//  unreliable-delivery reliability layer (what makes UDP usable).
// State replication runs over UNRELIABLE UDP (research/mp-replication.md): a
// datagram can arrive late, out of order, or duplicated, and an OLD snapshot is
// superseded by a newer one (most-recent-wins -- TCP head-of-line blocking is
// exactly the wrong behaviour here). These tiny endpoints encode that semantics
// independent of the socket, so they are unit-testable without real ports (the
// raw winsock UDP ILockstepTransport is a separate owner-LAN-validated step).
// ---------------------------------------------------------------------------

// CLIENT side: keeps only the NEWEST snapshot seen (by snapshot_seq); discards
// any stale/duplicate datagram. Generates the Ack the client sends upstream.
class SnapshotReceiver {
public:
    // Returns true if accepted (strictly newer seq), false if stale/duplicate.
    bool Receive(const SnapshotMsg& snap) {
        if (m_has && snap.snapshot_seq <= m_current.snapshot_seq)
            return false;
        m_current = snap;
        m_has = true;
        return true;
    }
    [[nodiscard]] bool has_snapshot() const {
        return m_has;
    }
    [[nodiscard]] const SnapshotMsg& current() const {
        return m_current;
    }
    // The Ack to send upstream: newest snapshot applied + newest usercmd produced.
    [[nodiscard]] AckMsg make_ack(std::uint64_t latest_usercmd_tick) const {
        return AckMsg{m_has ? m_current.snapshot_seq : 0u, latest_usercmd_tick};
    }

private:
    SnapshotMsg m_current;
    bool m_has = false;
};

// SERVER side, per connected client: keeps the NEWEST usercmd seen (by tick;
// UDP may reorder) and tracks the latest snapshot_seq that client has acked (so
// the server can delta against it in ).
class UsercmdReceiver {
public:
    // Returns true if accepted (strictly newer tick), false if stale/duplicate.
    bool Receive(const UsercmdMsg& cmd) {
        if (m_has && cmd.tick <= m_latest.tick)
            return false;
        m_latest = cmd;
        m_has = true;
        return true;
    }
    [[nodiscard]] bool has_command() const {
        return m_has;
    }
    [[nodiscard]] const UsercmdMsg& latest() const {
        return m_latest;
    }

    // Record an Ack from this client (monotonic: a stale ack never lowers state).
    void ApplyAck(const AckMsg& ack) {
        if (ack.snapshot_seq > m_acked_snapshot_seq)
            m_acked_snapshot_seq = ack.snapshot_seq;
    }
    [[nodiscard]] std::uint32_t acked_snapshot_seq() const {
        return m_acked_snapshot_seq;
    }

private:
    UsercmdMsg m_latest;
    bool m_has = false;
    std::uint32_t m_acked_snapshot_seq = 0;
};

} // namespace Luminumbra::Net
