#pragma once

// Body command traffic: the three-record command envelope, the consumption
// acknowledgement, the reliable edge results, and the server inbox and client
// bookkeeping around them.
//
// Nothing here is a version 1 message. The tags are the fresh body tags from
// ReplicationProtocol.h, and a session only carries them after the positive body
// handshake. Commands travel unreliably and may arrive late, twice or out of order;
// the inbox never trusts arrival order. An acknowledgement is emitted only after the
// host commits a tick, never when a packet arrives, and a gap acknowledgement never
// retires an edge: an edge ends only with its one reliable terminal result.

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "ReplicationDelta.h"
#include "ReplicationProtocol.h"
#include "body/BodyIntent.h"
#include "body/BodyState.h"
#include "body/IntentLedger.h"

namespace Luminumbra::Net {

namespace body = ::luminumbra::body;

// The current command plus two prior ones, so one lost datagram never loses a tap.
inline constexpr std::size_t kBodyEnvelopeCommands = 3;
// Outstanding edge ids named in one envelope: the receipt window.
inline constexpr std::size_t kMaxBodyEnvelopeEdges = 64;
inline constexpr std::uint8_t kBodyEnvelopeVersion = 1;
// version + packet seq + intended tick + last applied state + command count + edge count
inline constexpr std::size_t kBodyEnvelopeHeaderBytes = 1 + 4 + 8 + 4 + 1 + 1;
// Each logical command is at most 256 bytes; the envelope is bounded separately.
inline constexpr std::size_t kMaxBodyEnvelopePayloadBytes =
    kBodyEnvelopeHeaderBytes + kBodyEnvelopeCommands * (2 + body::kMaxCommandBytes) +
    kMaxBodyEnvelopeEdges * 4;

inline constexpr std::size_t kMaxBodyResultReceipts = 32;
// Out-of-order reliable results buffered ahead of the next expected message.
inline constexpr std::size_t kBodyResultReorderWindow = 64;
inline constexpr std::size_t kBodyResultDedupeCap = 1024;

struct BodyCommandEnvelope {
    // Strictly increasing per sender; diagnostic only (the ledger dedupes commands).
    std::uint32_t packet_sequence = 0;
    // Intended tick of the newest command. Must equal commands.back().tick.
    std::uint64_t intended_tick = 0;
    // The newest state sequence the sender has applied (0 before any).
    std::uint32_t last_applied_state_seq = 0;
    // Oldest first, ascending tick, 1..kBodyEnvelopeCommands entries.
    std::vector<body::BodyIntentV1> commands;
    // Edge sequences still waiting for a terminal result, ascending and unique.
    std::vector<std::uint32_t> outstanding_edges;

    friend bool operator==(const BodyCommandEnvelope&, const BodyCommandEnvelope&) = default;
};

// Empty when the envelope cannot be encoded (bad shape, any command over 256 bytes).
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyCommand(const BodyCommandEnvelope& envelope);
// Canonical: truncation, trailing bytes and any non-canonical form are refused.
bool DecodeBodyCommand(const std::vector<std::uint8_t>& frame, BodyCommandEnvelope& out);

enum class BodyAckKind : std::uint8_t {
    Consumed = 1, // server to client: ticks up to `tick` were committed
    State = 2,    // client to server: owner state `seq` applied
    Snapshot = 3, // client to server: remote snapshot `seq` applied
};

struct BodyAckMsg {
    BodyAckKind kind = BodyAckKind::Consumed;
    std::uint32_t control_epoch = 0;
    std::uint64_t tick = 0;
    std::uint32_t seq = 0;

    friend bool operator==(const BodyAckMsg&, const BodyAckMsg&) = default;
};
inline constexpr std::size_t kBodyAckPayloadBytes = 1 + 4 + 8 + 4;
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyAck(const BodyAckMsg& ack);
bool DecodeBodyAck(const std::vector<std::uint8_t>& frame, BodyAckMsg& out);

// One reliable message of terminal edge results. message_sequence is the reliable
// control order: the receiver applies messages strictly in that order.
struct BodyResultMsg {
    std::uint32_t message_sequence = 0;
    std::uint32_t control_epoch = 0;
    std::vector<body::EdgeReceipt> receipts; // 1..kMaxBodyResultReceipts, all terminal

    friend bool operator==(const BodyResultMsg&, const BodyResultMsg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyResult(const BodyResultMsg& result);
bool DecodeBodyResult(const std::vector<std::uint8_t>& frame, BodyResultMsg& out);

// ---- Server side ------------------------------------------------------------

struct BodyInboxConfig {
    body::BodyState initial;
    body::VerbSupport support;
    // The negotiated lead: a command more than this many ticks ahead of the next
    // tick is dropped before it reaches the ledger (0..kMaxBodyCommandLeadTicks).
    std::uint8_t lead_ticks = 4;
};

struct BodyIntake {
    std::uint32_t accepted = 0;
    std::uint32_t duplicates = 0;
    std::uint32_t late = 0;    // admitted after its tick was resolved (edges only)
    std::uint32_t refused = 0; // epoch, target, tick or edge refusals
    std::uint32_t too_far = 0; // beyond the negotiated lead
    bool malformed = false;
};

// Orders, admits and answers body commands for one controlled body. The host owns
// the tick: Resolve is pure, Commit is the only thing that advances the
// acknowledgement, and a tick the host refuses leaves everything where it was.
class BodyCommandInbox {
public:
    explicit BodyCommandInbox(const BodyInboxConfig& config);

    // Decodes one command frame and admits its commands in epoch/tick/sequence
    // order. Arrival never changes any acknowledgement.
    BodyIntake OnCommandFrame(const std::vector<std::uint8_t>& frame);

    [[nodiscard]] body::ResolvedTick Resolve(const body::LegalityFn& legality) const {
        return m_ledger.Resolve(legality);
    }
    // Applies the next tick. On success the consumption acknowledgement advances and
    // the tick's terminal receipts are queued, each edge exactly once.
    bool Commit(body::ResolvedTick&& resolved);

    // Encoded BodyResult frames (reliable), in message-sequence order.
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> TakeResults();
    // The newest consumption acknowledgement if it advanced since the last take.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> TakeConsumptionAck();

    [[nodiscard]] const body::IntentLedger& ledger() const {
        return m_ledger;
    }
    [[nodiscard]] std::uint64_t consumed_tick() const {
        return m_ledger.state().tick;
    }
    [[nodiscard]] std::uint8_t lead_ticks() const {
        return m_lead;
    }
    [[nodiscard]] const std::vector<std::uint32_t>& last_outstanding_edges() const {
        return m_last_outstanding;
    }
    [[nodiscard]] std::uint32_t next_result_sequence() const {
        return m_next_result_sequence;
    }
    // Results, setup and effect messages share ONE reliable sequence space, so the
    // client can release them in exactly the order the server produced them.
    [[nodiscard]] std::uint32_t ReserveReliableSequence() {
        return m_next_result_sequence++;
    }

private:
    void QueueTerminal(const std::vector<body::EdgeReceipt>& receipts);

    body::IntentLedger m_ledger;
    std::uint8_t m_lead;
    std::uint64_t m_acked_tick = 0;
    bool m_ack_dirty = false;
    std::uint32_t m_next_result_sequence = 1;
    std::vector<body::EdgeReceipt> m_pending_results;
    std::set<std::uint32_t> m_reported;
    std::vector<std::uint32_t> m_last_outstanding;
};

// ---- Client side ------------------------------------------------------------

// Bookkeeping for one controlled body's outgoing commands. Sealed commands stay
// until the consumption acknowledgement passes them; edges stay outstanding until
// their terminal result arrives, whatever the acknowledgement says.
class BodyCommandSender {
public:
    // Sealed commands in ascending tick order (IntentCapture::Seal output). A new
    // control epoch starts a fresh group. False when the command is not newer than
    // the newest one held or is already consumed.
    bool Push(const body::BodyIntentV1& sealed);
    // The newest sealed commands and every outstanding edge, at most three commands.
    // One of them may be a consumed command whose edges still have no result. Empty
    // command list when nothing is sealed.
    [[nodiscard]] BodyCommandEnvelope Build(std::uint32_t last_applied_state_seq);
    // A consumption acknowledgement: drops commands at or below `tick`.
    void OnConsumed(std::uint64_t tick);
    // Terminal results retire edges (and only these do).
    void OnResults(const std::vector<body::EdgeReceipt>& receipts);

    [[nodiscard]] std::size_t sealed_count() const {
        return m_sealed.size();
    }
    [[nodiscard]] const std::set<std::uint32_t>& outstanding() const {
        return m_outstanding;
    }
    [[nodiscard]] std::uint64_t consumed_tick() const {
        return m_consumed;
    }
    [[nodiscard]] std::uint32_t control_epoch() const {
        return m_epoch;
    }

private:
    std::uint32_t m_epoch = 0;
    [[nodiscard]] bool AwaitsResult(const body::BodyIntentV1& command) const;
    [[nodiscard]] const body::BodyIntentV1* NextUnresolved();

    std::vector<body::BodyIntentV1> m_sealed;
    std::vector<body::BodyIntentV1> m_unresolved; // consumed, edges without a result
    std::size_t m_resend_cursor = 0;
    std::set<std::uint32_t> m_outstanding;
    std::uint32_t m_packet_sequence = 0;
    std::uint64_t m_consumed = 0;
};

// Applies reliable BodyResult messages strictly in message-sequence order, so a
// jittered reliable stream still yields results in the order the server sent them.
class BodyResultReceiver {
public:
    // Returns false when the message is a duplicate, stale or outside the window.
    bool Receive(const BodyResultMsg& message);
    // The same window for a control (setup / effect) message of the shared sequence.
    bool ReceiveControl(const BodyControlMsg& message);
    // Receipts released since the last take, in server order. Receipts of another
    // control epoch still consume their place in the sequence but are not returned.
    [[nodiscard]] std::vector<body::EdgeReceipt> Take(std::uint32_t control_epoch);
    // Control messages released since the last take, in server order.
    [[nodiscard]] std::vector<BodyControlMsg> TakeControls();
    [[nodiscard]] std::uint32_t next_sequence() const {
        return m_next;
    }
    [[nodiscard]] std::size_t held() const {
        return m_held.size();
    }

private:
    std::uint32_t m_next = 1;
    struct Held {
        bool control = false;
        BodyResultMsg result;
        BodyControlMsg message;
    };
    bool Hold(std::uint32_t sequence, Held&& held);
    std::map<std::uint32_t, Held> m_held;
    struct ReadyReceipt {
        std::uint32_t control_epoch = 0;
        body::EdgeReceipt receipt;
    };
    std::vector<ReadyReceipt> m_ready;
    std::vector<BodyControlMsg> m_ready_controls;
    std::set<std::uint64_t> m_seen_edges;
};

// ---- Baselines, interest and ids -------------------------------------

// Maps a stable body key to a compact net id plus a generation. An id is handed out
// again only after its body was released, and then under a higher generation, so a
// receiver can tell "same body" from "another body in the same slot".
class BodyIdTable {
public:
    struct Ident {
        std::uint32_t net_id = 0;
        std::uint32_t generation = 0;
    };
    Ident Acquire(std::uint64_t key);
    void Release(std::uint64_t key);
    // Releases every live key not in `keep`.
    void Retain(const std::set<std::uint64_t>& keep);
    [[nodiscard]] std::optional<Ident> Find(std::uint64_t key) const;
    [[nodiscard]] std::size_t live() const {
        return m_live.size();
    }

private:
    std::map<std::uint64_t, Ident> m_live;
    std::set<std::uint32_t> m_free;
    std::map<std::uint32_t, std::uint32_t> m_generation;
    std::uint32_t m_next = 1;
};

// One body the host could show a client. parent_key is 0 for a root.
struct BodyInterestCandidate {
    std::uint64_t key = 0;
    std::uint64_t parent_key = 0;
    std::int32_t px_mm = 0;
    std::int32_t py_mm = 0;
    std::int32_t pz_mm = 0;
    std::vector<std::uint8_t> payload;
};

struct BodyInterestRequest {
    std::uint64_t controlled_key = 0;
    // Optional bodies are chosen nearest first within this radius of the controlled body.
    std::int64_t radius_mm = 0;
    std::size_t max_records = kMaxBodyPageRecords;
};

// The candidates to replicate, as indices into `candidates`: the WHOLE linked tree of
// the controlled body (mandatory, never trimmed) and then, nearest first, whatever else
// fits with its ancestors. Nullopt when the controlled body is unknown, the candidates
// are inconsistent (duplicate keys, missing parent, cycle) or the mandatory group alone
// exceeds the page: the caller must refuse, never truncate.
[[nodiscard]] std::optional<std::vector<std::size_t>>
SelectBodyInterest(const std::vector<BodyInterestCandidate>& candidates,
                   const BodyInterestRequest& request);

// Records for the chosen candidates, ids assigned through `ids` (released ids of bodies
// that left the interest are recycled with a bumped generation). Ascending net_id.
[[nodiscard]] std::vector<BodyRecord>
BuildBodyRecords(BodyIdTable& ids,
                 const std::vector<BodyInterestCandidate>& candidates,
                 const std::vector<std::size_t>& chosen);

// Server side baselines for one body client: decides full versus delta against the last
// ACKNOWLEDGED value only, never against what was merely sent.
class BodyReplicationOut {
public:
    [[nodiscard]] BodyIdTable& ids() {
        return m_ids;
    }
    [[nodiscard]] const BodyIdTable& ids() const {
        return m_ids;
    }
    // Control changed: drop every baseline and start a new interest epoch.
    void BeginControl(std::uint32_t control_epoch);
    [[nodiscard]] std::uint32_t interest_epoch() const {
        return m_interest_epoch;
    }

    // Owner state: the encoded frame (delta when the acknowledged baseline allows it).
    // Empty when the state exceeds the owner-state limit.
    [[nodiscard]] std::vector<std::uint8_t> MakeState(const std::vector<std::uint8_t>& canonical,
                                                      std::uint64_t server_tick,
                                                      std::uint64_t consumed_tick,
                                                      std::uint32_t control_epoch,
                                                      BodyIdTable::Ident ident);
    // Remote snapshot of `records` (a well-formed full set). Empty when it breaks a bound.
    [[nodiscard]] std::vector<std::uint8_t> MakeSnapshot(const std::vector<BodyRecord>& records,
                                                         std::uint64_t server_tick);
    // A State or Snapshot acknowledgement from the client. Sequence 0 is a replacement
    // request: the next message is a full one.
    void OnAck(const BodyAckMsg& ack);

    [[nodiscard]] std::uint32_t acked_state_seq() const {
        return m_state_acked;
    }
    [[nodiscard]] std::uint32_t acked_snapshot_seq() const {
        return m_snapshot_acked;
    }
    // Telemetry. Unlike the delta base above, a replacement request does not reset it.
    [[nodiscard]] std::uint32_t newest_acked_snapshot() const {
        return m_snapshot_newest_acked;
    }
    [[nodiscard]] std::uint32_t snapshot_age() const {
        return m_snapshot_seq - m_snapshot_newest_acked;
    }
    [[nodiscard]] std::size_t deltas_sent() const {
        return m_deltas_sent;
    }
    [[nodiscard]] std::size_t fulls_sent() const {
        return m_fulls_sent;
    }

private:
    struct StateSlot {
        std::vector<std::uint8_t> bytes;
        BodyIdTable::Ident ident;
        std::uint32_t control_epoch = 0;
    };
    BodyIdTable m_ids;
    std::uint32_t m_control_epoch = 0;
    std::uint32_t m_interest_epoch = 1;
    std::uint32_t m_state_seq = 0;
    std::uint32_t m_state_acked = 0;
    std::map<std::uint32_t, StateSlot> m_state_history;
    std::uint32_t m_snapshot_seq = 0;
    std::uint32_t m_snapshot_acked = 0;
    std::uint32_t m_snapshot_newest_acked = 0;
    std::map<std::uint32_t, BodySnapshotMsg> m_snapshot_history;
    std::size_t m_deltas_sent = 0;
    std::size_t m_fulls_sent = 0;
};

// Client side: applies a delta only onto the exact baseline it was made against, and
// otherwise keeps what it has and asks for a replacement (an acknowledgement with
// sequence 0). Nothing is ever partially applied.
class BodyReplicationIn {
public:
    // The control epoch the client currently acts in (from the setup message).
    void BeginControl(std::uint32_t control_epoch);
    // Each returns the encoded acknowledgement to send (unreliable), or nothing when the
    // message was stale or for another epoch.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> OnState(const BodyStateMsg& msg);
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> OnSnapshot(const BodySnapshotMsg& msg);

    [[nodiscard]] const std::vector<std::uint8_t>& state_bytes() const {
        return m_state;
    }
    [[nodiscard]] std::uint32_t state_seq() const {
        return m_state_seq;
    }
    [[nodiscard]] std::uint64_t state_consumed_tick() const {
        return m_state_consumed_tick;
    }
    [[nodiscard]] const std::vector<BodyRecord>& records() const {
        return m_records;
    }
    [[nodiscard]] std::uint32_t snapshot_seq() const {
        return m_snapshot_seq;
    }
    [[nodiscard]] std::uint32_t replacements_requested() const {
        return m_replacements;
    }

private:
    [[nodiscard]] static std::vector<std::uint8_t>
    Ack(BodyAckKind kind, std::uint32_t epoch, std::uint32_t seq);
    struct StateSlot {
        std::vector<std::uint8_t> bytes;
        std::uint32_t net_id = 0;
        std::uint32_t generation = 0;
    };
    std::uint32_t m_control_epoch = 0;
    std::vector<std::uint8_t> m_state;
    std::uint32_t m_state_seq = 0;
    std::uint64_t m_state_consumed_tick = 0;
    // Applied values by sequence: a delta applies onto the exact baseline the server
    // named, which may be older than the newest value the client already holds.
    std::map<std::uint32_t, StateSlot> m_state_history;
    std::vector<BodyRecord> m_records;
    std::uint32_t m_snapshot_seq = 0;
    std::uint32_t m_interest_epoch = 0;
    std::map<std::uint32_t, std::vector<BodyRecord>> m_snapshot_history;
    std::uint32_t m_replacements = 0;
};

} // namespace Luminumbra::Net
