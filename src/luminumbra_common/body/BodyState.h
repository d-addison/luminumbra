#pragma once

// Fixed-tick body state and the plain types it embeds.
//
// Everything here is neutral engine data: typed stable identity, signed integer
// millimetre/angle quantities, the bounded edge queue and versioned module
// slices. There are no device IDs, presentation values, runtime handles or game
// rules. BodyCodec.h turns these into canonical little-endian bytes; the intent
// ledger (IntentLedger.h) is the only writer of the ledger cursor.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace luminumbra::body {

// Work limits (admission and execution). Overflow is refused, never truncated.
inline constexpr std::size_t kMaxStateBytes = 4096;
inline constexpr std::size_t kMaxCommandBytes = 256;
inline constexpr std::size_t kMaxQueuedEdges = 16;
inline constexpr std::size_t kMaxNewEdgesPerCommand = 8;
inline constexpr std::size_t kMaxModuleSlices = 32;
// Edges more than this many sequence numbers beyond the receipt cursor are refused.
inline constexpr std::size_t kEdgeSequenceWindow = 64;
// The press that a body names to let go of something it held before it pressed anything: a gift,
// or an item kept through a load or a reconnect.
inline constexpr std::uint32_t kHeldBeforeFirstPress = 1;
// Commands may be admitted at most this many ticks ahead of the next tick.
inline constexpr std::uint64_t kMaxCommandLeadTicks = 64;

inline constexpr std::size_t kAxisCount = 6;
// Signed normalized axes use -32767..32767. -32768 is never legal.
inline constexpr std::int16_t kAxisMax = 32767;
// Look deltas are 1/256 degree units clamped to +-30 degrees per tick.
inline constexpr std::int16_t kLookDeltaMax = 30 * 256;
inline constexpr std::int32_t kYawUnitsPerTurn = 360 * 256;
inline constexpr std::int32_t kPitchMax = 89 * 256;
// Integration remainders are signed and divide by the 30 Hz tick rate.
inline constexpr std::int32_t kTickDivisor = 30;
inline constexpr std::uint8_t kSectorMax = 8;
inline constexpr std::uint8_t kMaxGapRun = 255;

enum class BodyKind : std::uint8_t {
    None = 0, // never valid on the wire
    Avatar = 1,
    Creature = 2,
    Other = 3,
};

[[nodiscard]] constexpr bool IsValidKind(std::uint8_t raw) noexcept {
    return raw >= static_cast<std::uint8_t>(BodyKind::Avatar) &&
           raw <= static_cast<std::uint8_t>(BodyKind::Other);
}

// Stable typed identity. The kind is part of the identity, so avatar 0 and
// creature 0 are different bodies.
struct BodyKey {
    BodyKind kind = BodyKind::None;
    std::uint64_t id = 0;
    std::uint32_t generation = 0;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return IsValidKind(static_cast<std::uint8_t>(kind));
    }
    friend constexpr bool operator==(const BodyKey&, const BodyKey&) = default;
};

enum class EdgeDirection : std::uint8_t {
    Down = 1,
    Up = 2,
};

enum class VerbNamespace : std::uint8_t {
    Core = 1,
    Handling = 2,
    Module = 3,
};

// One ordered, addressed discrete record. The sequence is unique per control
// epoch. Payload fields are legal only in the combinations pinned by the verb
// table in BodyIntent.h.
struct BodyEdge {
    std::uint32_t sequence = 0;
    std::uint8_t verb_namespace = 0;
    std::uint8_t verb = 0;
    std::uint16_t module = 0; // non-zero exactly for the module namespace
    EdgeDirection direction = EdgeDirection::Down;
    std::uint8_t sector = 0; // 0 none, 1..8 direction sector
    std::optional<BodyKey> target;
    std::optional<std::uint32_t> seat;
    std::optional<std::uint32_t> addressed; // edge sequence an explicit cancel names

    friend bool operator==(const BodyEdge&, const BodyEdge&) = default;
};

// An accepted edge waiting for its first legal tick.
struct QueuedEdge {
    BodyEdge edge;
    std::uint64_t receipt_tick = 0;
    std::uint8_t window_ticks = 0; // legal receipt .. receipt + window - 1
    bool tap = false;              // released within its own receipt tick

    [[nodiscard]] constexpr std::uint64_t deadline() const noexcept {
        return receipt_tick + window_ticks - 1;
    }
    friend bool operator==(const QueuedEdge&, const QueuedEdge&) = default;
};

// Continuous input retained across ticks (and across missing commands).
struct IntentCarry {
    std::array<std::int16_t, kAxisCount> axes{};
    std::uint16_t pace = 0;
    std::uint16_t effort = 0;
    std::uint64_t held = 0;
    std::uint8_t gap_run = 0;       // consecutive ticks resolved without a command
    std::uint64_t active_holds = 0; // started, not yet released (dense verb index bits)

    friend bool operator==(const IntentCarry&, const IntentCarry&) = default;
};

// The only fields the intent ledger writes.
struct LedgerCursor {
    std::uint32_t last_command_sequence = 0;
    std::uint32_t receipt_cursor = 0; // every edge sequence <= cursor has a terminal result
    std::vector<std::uint32_t> terminal_ahead; // sorted terminal sequences above the cursor
    IntentCarry carry;
    std::vector<QueuedEdge> queue; // sorted by (receipt_tick, sequence)
    // Terminal Up edges accepted between ticks. Cursor handoffs must carry
    // these until the next committed resolution delivers them to the modules.
    std::vector<BodyEdge> releases;

    friend bool operator==(const LedgerCursor&, const LedgerCursor&) = default;
};

enum class SupportKind : std::uint8_t {
    None = 0,
    Terrain = 1,
    Body = 2,
    Rigid = 3,
};

struct SupportFrame {
    SupportKind kind = SupportKind::None;
    std::uint64_t support_id = 0; // opaque stable geometry or body ID
    std::array<std::int32_t, 3> local_mm{};
    std::array<std::int16_t, 3> normal{}; // fixed point, 32767 == 1
    std::uint16_t contact_age_ticks = 0;

    friend bool operator==(const SupportFrame&, const SupportFrame&) = default;
};

// A bounded, versioned slice owned by a trusted module (later batches).
struct ModuleSlice {
    std::uint16_t module_id = 0;
    std::uint16_t version = 0;
    std::vector<std::uint8_t> bytes;

    friend bool operator==(const ModuleSlice&, const ModuleSlice&) = default;
};

inline constexpr std::uint8_t kPostureMax = 3;
inline constexpr std::uint8_t kGaitMax = 7;
inline constexpr std::uint8_t kMediumMax = 3;

// Canonical authoritative body state for one fixed tick. Positions are signed
// millimetres, velocities signed millimetres per second, angles 1/256 degree,
// and every integration remainder is kept so division by 30 never loses motion.
struct BodyState {
    BodyKey key;
    std::uint32_t session_epoch = 0;
    std::uint32_t control_epoch = 0;
    std::uint64_t tick = 0; // last committed 1-based tick, 0 before the first
    std::uint64_t rng_ordinal = 0;

    std::array<std::int64_t, 3> position_mm{};
    std::array<std::int32_t, 3> velocity_mm_s{};
    std::array<std::int32_t, 3> position_residual{}; // |r| < kTickDivisor
    std::int32_t yaw = 0;                            // [0, kYawUnitsPerTurn)
    std::int32_t pitch = 0;                          // [-kPitchMax, kPitchMax]

    SupportFrame support;
    std::uint8_t posture = 0;
    std::uint8_t gait = 0;
    std::uint8_t medium = 0;
    std::uint16_t gait_phase = 0;

    std::uint16_t stamina = 0;
    std::uint16_t fatigue = 0;
    std::uint16_t energy = 0;

    std::uint32_t action_id = 0;
    std::uint64_t action_start_tick = 0;
    std::uint16_t action_phase = 0;

    LedgerCursor ledger;
    std::vector<ModuleSlice> modules; // strictly ascending module_id

    friend bool operator==(const BodyState&, const BodyState&) = default;
};

} // namespace luminumbra::body
