#pragma once

#include "body/BodyCodec.h"
#include "body/BodySweep.h"
#include "net/ReplicationProtocol.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace luminumbra::body {
class BodyRegistry;
struct BodyEntry;
} // namespace luminumbra::body
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Replay {

namespace body = ::luminumbra::body;

// A fresh spawn uses the pinned biped profile. Offsets are relative to the
// resolved spawn, in millimetres. Neither host slots nor ECS handles travel.
struct BodySpawn {
    std::uint32_t source = 0;
    body::BodyKey key;
    bool ai = false;
    std::array<std::int32_t, 3> offset_mm{};
    std::optional<body::BodyKey> parent;
    friend bool operator==(const BodySpawn&, const BodySpawn&) = default;
};

struct BodyReplayBoot {
    Net::BodyWireIdentity identity;
    std::uint32_t session_epoch = 1;
    std::vector<BodySpawn> roster; // increasing source ID
    std::uint64_t roster_digest = 0;
    friend bool operator==(const BodyReplayBoot&, const BodyReplayBoot&) = default;
};

inline constexpr std::size_t kBodyReplayOwners = 64;
// At least one root omits the parent key in a valid roster.
inline constexpr std::size_t kMaxBodyBootBytes =
    5 + Net::kBodyIdentityPayloadBytes + 4 + 1 +
    kBodyReplayOwners * (4 + 2 * body::kEncodedKeyBytes + 14) - body::kEncodedKeyBytes + 8;
inline constexpr std::size_t kMaxBodyTickBytes = 128 * 1024;
inline constexpr std::uint64_t kBodyCheckpointInterval = 30;

[[nodiscard]] BodyReplayBoot MakeBodyReplayBoot(std::uint32_t rules, std::vector<BodySpawn> roster);
[[nodiscard]] std::vector<std::uint8_t> EncodeBodyBoot(const BodyReplayBoot& boot);
bool DecodeBodyBoot(std::span<const std::uint8_t> bytes, BodyReplayBoot& boot);

// Sources are absolute grants. A transfer advances the target control epoch
// and clears the old controller's carry. Late commands precede the current
// command. A nonzero gap_run records the resolved gap in its place. An AI
// source carries only its digest, never an injectable command.
struct BodySourceTick {
    std::uint32_t source = 0;
    body::BodyKey key;
    std::uint32_t control_epoch = 1;
    std::uint8_t gap_run = 0;
    std::vector<body::BodyIntentV1> commands;
    std::vector<body::EdgeReceipt> late_receipts;
    std::uint64_t ai_digest = 0;
    friend bool operator==(const BodySourceTick&, const BodySourceTick&) = default;
};

struct BodyTickRecord {
    std::uint64_t tick = 0;
    std::uint32_t policy_epoch = 1;
    std::vector<BodySourceTick> sources;
    [[nodiscard]] bool WithinLimits() const;
    [[nodiscard]] bool MatchesRoster(const BodyReplayBoot& boot) const;
    friend bool operator==(const BodyTickRecord&, const BodyTickRecord&) = default;
};

[[nodiscard]] std::vector<std::uint8_t> EncodeBodyTick(const BodyTickRecord& record);
bool DecodeBodyTick(std::span<const std::uint8_t> bytes, BodyTickRecord& out);

// Counts are diagnostic only. Each operation admits the entire source set
// or rejects it, and preserves the largest accepted set across ticks.
struct BodyReplayWork {
    std::uint64_t tick = 0;
    body::BodyKey owner;
    std::string profile;
    body::WorkCounter sources;
    bool Begin(const BodyReplayBoot& boot, std::uint64_t next, std::size_t count);
};

// Validates the stream incrementally. Suffixes can check the roster and
// per-record shape, but have no preceding ledger for the first retained tick.
class BodyTickCursor {
public:
    explicit BodyTickCursor(BodyReplayBoot boot);
    bool Accept(std::uint64_t tick,
                std::span<const std::uint8_t> bytes,
                std::string& error,
                std::uint64_t elided = 0);

    [[nodiscard]] const BodyReplayWork& work() const {
        return work_;
    }

private:
    BodyReplayWork work_;
    BodyReplayBoot boot_;
    std::vector<body::BodyState> states_;
    std::uint64_t last_ = 0;
};

// Explicit server fixture. The producer supplies grants and accepted external
// commands. The session fills gaps, late decisions and AI at consumption.
struct BodyRecording {
    std::vector<BodySpawn> roster;
    std::function<BodyTickRecord(std::uint64_t)> input;
    bool reverse_storage = false;
};

// The session adapter owns preparation, retries and publication. These
// functions work on a scratch roster with no dependency on a world instance.
namespace detail {
body::BodyEntry SpawnBody(const BodyReplayBoot& boot,
                          const BodySpawn& member,
                          const std::array<std::int64_t, 3>& origin);
bool StageBodyInputs(const BodyReplayBoot& boot,
                     std::uint32_t seed,
                     body::BodyRegistry& staged,
                     BodyTickRecord& record,
                     BodyReplayWork& work,
                     std::string& error);
} // namespace detail

bool InstallBodyReplay(world::GameSession& session,
                       const BodyReplayBoot& boot,
                       bool reverse_storage = false);
[[nodiscard]] const BodyReplayBoot* BodyBootOf(const world::GameSession& session);

// The host callback runs the real session tick once. A stalled preparation
// restores the original ledger and yields no record. A terminal body fault
// cannot publish a partial input set.
enum class BodyTickStatus {
    Consumed,
    Retry,
    Refused
};
BodyTickStatus ConsumeBodyTick(world::GameSession& session,
                               BodyTickRecord& record,
                               const std::function<bool()>& step,
                               std::string& error);

} // namespace Luminumbra::Replay
