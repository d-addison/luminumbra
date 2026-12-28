#pragma once

// Bounded intent ledger for one body.
//
// Two halves share one vocabulary. IntentCapture is the producer side: it folds
// polls into an accumulator and seals immutable per-tick commands. IntentLedger
// is the authoritative side: it admits commands, queues edges per channel and
// resolves exactly one tick at a time. Resolve never mutates; a host that
// refuses a tick simply does not Commit, so the ledger, receipts and every
// other counter stay exactly where they were.
//
// The module is pure: no clock, device, renderer or runtime handle. Time enters
// only as the integer tick numbers the caller supplies.

#include "body/BodyIntent.h"
#include "body/BodyState.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace luminumbra::body {

// Effective verb support for the active feature set. A verb outside the set is
// refused immediately with a terminal receipt.
struct VerbSupport {
    std::uint64_t core_handling_mask = ~0ull; // by VerbIndex
    bool modules = true;
    std::size_t queued_edges = kMaxQueuedEdges;

    [[nodiscard]] std::size_t QueueLimit() const noexcept {
        return queued_edges < kMaxQueuedEdges ? queued_edges : kMaxQueuedEdges;
    }

    [[nodiscard]] bool Supports(const BodyEdge& edge) const noexcept;
};

// A release or cancellation must still get through a full press queue.
[[nodiscard]] inline bool UsesQueueSlot(const BodyEdge& edge) noexcept {
    const auto* spec = FindVerbSpec(edge.verb_namespace, edge.verb);
    return edge.direction == EdgeDirection::Down && spec && spec->channel != VerbChannel::Control;
}

// ---- Producer side ----------------------------------------------------------

struct PollInput {
    std::array<std::int16_t, kAxisCount> axes{};
    std::uint16_t pace = 0;
    std::uint16_t effort = 0;
    std::int32_t look_yaw = 0;   // raw 1/256 degree sum for this poll
    std::int32_t look_pitch = 0; // raw 1/256 degree sum for this poll
    std::uint64_t held = 0;
    std::vector<BodyEdge> edges; // in poll order; sequences are assigned on capture
};

struct CaptureRefusal {
    std::size_t poll_index = 0;
    EdgeReason reason = EdgeReason::None;
};

struct CaptureResult {
    std::size_t accepted = 0;
    std::vector<CaptureRefusal> refused;
};

enum class SealStatus : std::uint8_t {
    Ok = 0,
    RenewEpoch, // command sequence space exhausted: renew the control epoch first
};

struct SealResult {
    SealStatus status = SealStatus::Ok;
    std::vector<BodyIntentV1> commands; // one per requested tick, unless RenewEpoch
};

class IntentCapture {
public:
    IntentCapture(BodyKey key,
                  std::uint32_t session_epoch,
                  std::uint32_t control_epoch,
                  VerbSupport support = {},
                  std::uint32_t first_edge_sequence = 1,
                  std::uint32_t first_command_sequence = 1);

    // Folds one poll into the open accumulator: latest axes/pace/effort/held,
    // summed look, edges appended in order. Edges beyond the outstanding limit
    // or outside the feature set are refused immediately and consume no sequence.
    CaptureResult Capture(const PollInput& poll);

    // Seals ticks [first_tick, first_tick + count). A tick sealed earlier is
    // returned byte-for-byte unchanged, so a retried tick never sees later input.
    // Look deltas and edges are consumed once, by the first newly sealed ticks;
    // axes, pace, effort and held repeat on every newly sealed tick.
    SealResult Seal(std::uint64_t first_tick, std::uint32_t count);

    // Terminal receipts free outstanding edges.
    void NoteReceipts(std::span<const EdgeReceipt> receipts);
    // Drops sealed commands up to and including a committed tick.
    void Prune(std::uint64_t committed_tick);

    [[nodiscard]] std::size_t outstanding_edges() const noexcept {
        return live_.size();
    }
    [[nodiscard]] std::size_t waiting_edges() const noexcept {
        return waiting_.size();
    }
    [[nodiscard]] std::size_t sealed_commands() const noexcept {
        return sealed_.size();
    }
    [[nodiscard]] std::uint32_t next_edge_sequence() const noexcept {
        return next_edge_sequence_;
    }
    [[nodiscard]] std::uint32_t next_command_sequence() const noexcept {
        return next_command_sequence_;
    }
    [[nodiscard]] std::int64_t pending_look_yaw() const noexcept {
        return look_yaw_;
    }

private:
    BodyKey key_;
    std::uint32_t session_epoch_;
    std::uint32_t control_epoch_;
    VerbSupport support_;
    std::uint32_t next_edge_sequence_;
    std::uint32_t next_command_sequence_;

    std::array<std::int16_t, kAxisCount> axes_{};
    std::uint16_t pace_ = 0;
    std::uint16_t effort_ = 0;
    std::uint64_t held_ = 0;
    std::int64_t look_yaw_ = 0;
    std::int64_t look_pitch_ = 0;
    std::vector<BodyEdge> waiting_; // accepted, not yet in a sealed command
    // Unacknowledged edges and whether each consumes a press slot.
    std::map<std::uint32_t, bool> live_;
    std::map<std::uint64_t, BodyIntentV1> sealed_;
};

// ---- Authoritative side -----------------------------------------------------

enum class AdmitStatus : std::uint8_t {
    Accepted = 0,
    Duplicate,            // identical command for a tick already held
    ConflictingDuplicate, // same tick or edge sequence, different content
    WrongEpoch,
    WrongTarget,
    BadTick,
    TooFarAhead,
    TooManyEdges,
    BadEdge,        // a zero edge sequence cannot be tracked
    SequenceWindow, // an edge sequence is beyond the receipt window: resync
};

struct SequenceRange {
    std::uint32_t first = 0;
    std::uint32_t last = 0;
};

struct AdmitResult {
    AdmitStatus status = AdmitStatus::Accepted;
    bool late = false; // tick already resolved: only unique edges inside their window apply
    std::vector<EdgeReceipt> receipts;
    std::optional<SequenceRange> overflow_range;
    bool resync_requested = false;
};

enum class EdgeDecision : std::uint8_t {
    Start,
    Wait,
    Refuse,
};

struct LegalityVerdict {
    EdgeDecision decision = EdgeDecision::Wait;
    std::uint8_t host_code = 0;

    static constexpr LegalityVerdict Start() noexcept {
        return {EdgeDecision::Start, 0};
    }
    static constexpr LegalityVerdict Wait() noexcept {
        return {EdgeDecision::Wait, 0};
    }
    static constexpr LegalityVerdict Refuse(std::uint8_t code) noexcept {
        return {EdgeDecision::Refuse, code};
    }
};

struct LegalityQuery {
    std::uint64_t tick = 0;
    const QueuedEdge& queued;
    std::span<const QueuedEdge> started_this_tick; // higher-priority starts so far
};

// Called once per channel head per tick, in priority order. Must not mutate the
// ledger. Legality is always asked before expiry on the last legal tick.
using LegalityFn = std::function<LegalityVerdict(const LegalityQuery&)>;
using EdgeCheck = std::function<bool(const BodyEdge&)>;

struct TickInput {
    bool from_command = false;
    std::uint8_t gap_run = 0; // 0 when a command arrived, else consecutive missing ticks
    std::array<std::int16_t, kAxisCount> axes{};
    std::uint16_t pace = 0;
    std::uint16_t effort = 0;
    std::int16_t look_yaw = 0;
    std::int16_t look_pitch = 0;
    std::uint64_t held = 0;
};

struct ResolvedTick {
    std::uint64_t tick = 0;
    TickInput input;
    std::vector<QueuedEdge> started;     // edges that started this tick, in decision order
    std::vector<BodyEdge> released;      // release edges applied to an active hold
    std::uint64_t neutralized_holds = 0; // active-hold bits dropped by a long gap
    std::vector<EdgeReceipt> receipts;
    std::optional<SequenceRange> overflow_range; // edges refused for queue overflow
    bool resync_requested = false;
    BodyState next; // the state to commit; the host may add its own simulation fields
};

class IntentLedger {
public:
    explicit IntentLedger(BodyState initial, VerbSupport support = {});

    [[nodiscard]] const BodyState& state() const noexcept {
        return state_;
    }
    [[nodiscard]] std::uint64_t next_tick() const noexcept {
        return state_.tick + 1;
    }

    // Validates and records one command. Duplicates are idempotent; conflicting
    // duplicates are refused with no change. Edges gain their Pending receipt
    // here, or one terminal refusal.
    AdmitResult Admit(const BodyIntentV1& command, const EdgeCheck& valid = {});

    // One traversal covers every waiting press and every future command.
    // A staged refusal changes only the resolution until Commit succeeds.
    [[nodiscard]] bool ValidCommands(const EdgeCheck& valid) const;
    void RefuseInvalid(const EdgeCheck& valid, ResolvedTick& resolved) const;
    bool RefuseInvalid(const EdgeCheck& valid, std::uint64_t receipt_tick);

    // Computes the next tick without changing anything.
    [[nodiscard]] ResolvedTick Resolve(const LegalityFn& legality) const;

    // Applies a resolved tick. Returns false (and changes nothing) unless it is
    // exactly the next tick.
    bool Commit(ResolvedTick&& resolved);

    [[nodiscard]] const std::vector<EdgeReceipt>& history() const noexcept {
        return history_;
    }
    [[nodiscard]] bool resync_requested() const noexcept {
        return resync_requested_;
    }
    void ClearResync() noexcept {
        resync_requested_ = false;
    }
    // A new life keeps the receipt sequence but consumes queued and future input.
    [[nodiscard]] LedgerCursor DiscardInput() const;
    // Offline continuation preserves admitted commands in intended-tick order.
    // Transport receipts, retries and resync requests are connection-local.
    [[nodiscard]] const auto& pending_commands() const noexcept {
        return commands_;
    }
    void BindSupport(VerbSupport support) noexcept {
        support_ = support;
    }
    [[nodiscard]] VerbSupport verb_support() const noexcept {
        return support_;
    }
    [[nodiscard]] std::size_t buffered_commands() const noexcept {
        return commands_.size();
    }

private:
    void DiscardTerminalEdges();
    BodyState state_;
    VerbSupport support_;
    std::map<std::uint64_t, BodyIntentV1> commands_; // transport buffer, not authority
    std::vector<EdgeReceipt> history_;
    bool resync_requested_ = false;
};

// True when `sequence` already has a terminal result (at or below the cursor, or
// recorded ahead of it).
[[nodiscard]] bool HasTerminalResult(const LedgerCursor& cursor, std::uint32_t sequence) noexcept;

} // namespace luminumbra::body
