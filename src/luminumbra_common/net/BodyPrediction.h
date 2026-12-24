#pragma once

#include "BodyCommands.h"
#include "body/BodyProfile.h"
#include "body/BodyStep.h"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>

namespace Luminumbra::Net {

inline constexpr std::size_t kBodyHistoryTicks = 128;
inline constexpr std::size_t kBodyRemoteSamples = 32;
inline constexpr std::uint64_t kBodyRenderDelay = 3;

// Revisions name immutable, complete inputs at a particular read point. A provider
// must return nullopt when that view is gone. A known empty view is valid.
struct BodyProxyRevision {
    std::uint64_t terrain = 0;
    std::uint64_t supports = 0;
    std::uint64_t fields = 0;
    friend bool operator==(const BodyProxyRevision&, const BodyProxyRevision&) = default;
};

struct BodyPredictionProxy {
    BodyProxyRevision revision;
    // Frozen integer candidates, including any last confirmed external bodies.
    // Local to the predicted group. Never query the live world during replay.
    std::vector<body::SweepCandidate> candidates;

    [[nodiscard]] body::SweepFault
    Gather(const body::BodyState& state, body::CandidateSet& set, body::WorkBudget& budget) const;
};
using BodyProxySource = std::function<std::optional<BodyPredictionProxy>(std::uint64_t)>;

// Payload for the existing owner full/delta channel. One indivisible group in
// typed key order, including the next-step impulses outside BodyState.
// An unrepresentable group refuses as a unit (empty bytes).
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyCorrection(const body::BodyRegistry& group,
                                                             std::uint32_t profile_epoch,
                                                             BodyProxyRevision revision,
                                                             std::uint32_t relocation = 0);

struct BodyEventId {
    body::BodyKey key;
    std::uint32_t session_epoch = 0;
    std::uint32_t control_epoch = 0;
    std::uint32_t sequence = 0;
    friend bool operator==(const BodyEventId&, const BodyEventId&) = default;
};

enum class PredictionStatus : std::uint8_t {
    Predicted,
    Matched,
    Replayed,
    Baseline,
    Stale,
    Invalid,
    MissingHistory,
    MissingProxy,
    Discontinuity,
    StepRefused,
    Suspended
};

struct BodyCorrectionResult {
    PredictionStatus status = PredictionStatus::Invalid;
    std::uint64_t tick = 0;
    // Signed prediction minus authority, before correction at tick, never at frontier.
    std::array<std::int64_t, 3> error_mm{};
    std::size_t replayed = 0;
    std::size_t reinserted = 0;
};

// Several baselines can arrive in one pump; the ring keeps each comparison visible.
inline constexpr std::size_t kPredictionErrorRing = 16;

struct PredictionCounts {
    body::WorkCounter history;
    body::WorkCounter replay;
    std::uint64_t comparisons = 0;
    // Signed pre-correction error of comparison n (from zero) at n % size.
    std::array<std::array<std::int64_t, 3>, kPredictionErrorRing> recent_error_mm{};
    std::uint64_t resets = 0;
    std::size_t state_bytes = 0;
    std::size_t oldest_pre_bytes = 0;
    std::size_t input_bytes = 0;
    std::size_t proxy_bytes = 0;
    std::size_t event_bytes = 0;
};

// An isolated roster. Only the owner supplies new commands. Other group members
// use their ledger gap policy. Legality callbacks and proxy lookups must be pure.
class BodyPrediction {
public:
    BodyPrediction(body::BodyRegistry initial,
                   body::BodyKey owner,
                   std::uint32_t profile_epoch,
                   BodyProxySource source,
                   std::shared_ptr<const body::BodyProfile> profile = {});

    [[nodiscard]] PredictionStatus RecordInput(const body::BodyIntentV1& command);
    [[nodiscard]] BodyCorrectionResult
    Reconcile(std::uint64_t server_tick, std::span<const std::uint8_t> canonical, bool full);
    void NoteResults(std::span<const body::EdgeReceipt> receipts);
    void Suspend(PredictionStatus reason);
    // The owner returned to its avatar under a newer session epoch. Drops all recorded
    // input and history of the older one, and waits for a full correction of the new
    // one. False, without any change, unless the epoch is newer.
    bool BeginSession(std::uint32_t session_epoch);
    [[nodiscard]] bool suspended() const {
        return m_suspended;
    }
    [[nodiscard]] const body::BodyState& owner() const;
    [[nodiscard]] const body::BodyRegistry& group() const {
        return m_group;
    }
    [[nodiscard]] std::size_t buffered() const {
        return m_history.size();
    }
    [[nodiscard]] std::uint64_t resets() const {
        return m_counts.resets;
    }
    [[nodiscard]] PredictionCounts counts() const;
    [[nodiscard]] const BodyCorrectionResult& last_correction() const {
        return m_last;
    }
    // Only freshly predicted starts, valid until the next prediction or correction.
    [[nodiscard]] std::span<const BodyEventId> events() const {
        return m_events;
    }

private:
    struct Entry {
        std::uint64_t tick = 0;
        std::vector<std::uint8_t> command;
        std::vector<std::uint8_t> post;
        BodyProxyRevision revision;
        std::vector<BodyEventId> events;
    };
    PredictionStatus Advance(body::BodyRegistry& world,
                             Entry& entry,
                             std::span<const body::BodyIntentV1> late,
                             std::optional<std::uint32_t> replay_relocation) const;
    BodyCorrectionResult
    Restore(std::uint64_t tick, std::span<const std::uint8_t> bytes, bool full);

    body::BodyRegistry m_group;
    body::BodyKey m_owner;
    std::uint32_t m_profile_epoch;
    BodyProxySource m_source;
    std::shared_ptr<const body::BodyProfile> m_profile;
    std::uint32_t m_relocation = 0;
    std::uint64_t m_confirmed = 0;
    std::uint32_t m_last_command = 0;
    std::uint32_t m_last_edge = 0;
    bool m_suspended = false;
    // The previous entry's post is the next pre. Keep only one extra boundary.
    // While suspended the same ring retains only newly sealed input and pins.
    std::vector<std::uint8_t> m_oldest_pre;
    std::deque<Entry> m_history;
    std::vector<body::BodyIntentV1> m_late;
    std::set<std::uint32_t> m_terminal;
    std::set<std::uint32_t> m_presented;
    std::vector<BodyEventId> m_events;
    BodyCorrectionResult m_last;
    PredictionCounts m_counts;
};

// Presentation data in a BodyRecord. Identity and position use the outer
// record. Relocation is a persistent serial so a lost teleport cannot blend.
struct BodyRemotePose {
    std::uint32_t net_id = 0;
    std::uint32_t generation = 0;
    std::uint32_t parent_net_id = 0;
    std::array<std::int32_t, 3> position_mm{};
    std::array<std::int32_t, 3> velocity_mm_s{};
    std::uint32_t session_epoch = 0;
    std::uint32_t control_epoch = 0;
    std::uint32_t profile_epoch = 0;
    std::uint32_t relocation = 0;
    std::uint32_t seat = 0;
    bool alive = true;
    std::int32_t yaw = 0;
    std::int32_t pitch = 0;
    std::int16_t lean = 0;
    std::uint8_t posture = 0;
    std::uint8_t medium = 0;
    std::uint8_t gait = 0;
    std::uint16_t gait_phase = 0;
    std::uint16_t gait_rate = 0;
    std::uint32_t item = 0;
    std::uint32_t reaction = 0;
    std::uint32_t action_id = 0;
    std::uint64_t action_start_tick = 0;
    friend bool operator==(const BodyRemotePose&, const BodyRemotePose&) = default;
};

[[nodiscard]] bool MatchesBodyControl(const BodyRecord& record, const body::BodyState& owner);
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyPose(const BodyRemotePose& pose);

class BodySnapshotInterpolator {
public:
    // Only complete, reconstructed sets. Refusal leaves every track unchanged.
    bool
    Push(std::uint64_t tick, std::uint32_t interest_epoch, const std::vector<BodyRecord>& records);
    [[nodiscard]] std::vector<BodyRemotePose> Sample() const;
    [[nodiscard]] std::vector<BodyRemotePose> SampleAt(std::uint64_t tick,
                                                       std::uint16_t fraction = 0) const;
    [[nodiscard]] std::size_t buffered() const {
        return m_frames.size();
    }
    [[nodiscard]] std::uint64_t newest_tick() const;
    [[nodiscard]] std::uint32_t interest_epoch() const {
        return m_interest;
    }
    [[nodiscard]] const body::WorkCounter& counts() const {
        return m_counts;
    }

private:
    struct Frame {
        std::uint64_t tick;
        std::vector<BodyRemotePose> poses;
    };
    std::deque<Frame> m_frames;
    std::uint32_t m_interest = 0;
    body::WorkCounter m_counts;
};

} // namespace Luminumbra::Net
