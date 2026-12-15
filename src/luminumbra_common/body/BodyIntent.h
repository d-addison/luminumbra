#pragma once

// Quantized body intent, the pinned verb table and edge receipts.
//
// A BodyIntentV1 is one tick of intent for one typed body: six signed axes,
// pace and effort, a clamped look delta, a held mask and up to eight ordered,
// addressed edges. Its canonical bytes are defined in BodyCodec.h. Device
// identities, presentation data and runtime handles never appear here.

#include "body/BodyState.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace luminumbra::body {

// Named bits of BodyIntentV1::held. Higher bits are module-defined.
inline constexpr std::uint64_t kHeldSprint = 1ull << 0;
inline constexpr std::uint64_t kHeldFreeLook = 1ull << 1;
inline constexpr std::uint64_t kHeldGuard = 1ull << 2;
inline constexpr std::uint64_t kHeldAim = 1ull << 3;
inline constexpr std::uint64_t kHeldGrab = 1ull << 4;

enum class BodyAxis : std::uint8_t {
    Strafe = 0,
    Forward = 1,
    Vertical = 2,
    Lean = 3,
    StanceTrim = 4,
    Bank = 5,
};

struct BodyIntentV1 {
    std::uint32_t session_epoch = 0;
    BodyKey key;
    std::uint32_t control_epoch = 0;
    std::uint64_t tick = 0; // intended 1-based simulation tick
    std::uint32_t command_sequence = 0;

    std::array<std::int16_t, kAxisCount> axes{};
    std::uint16_t pace = 0;
    std::uint16_t effort = 0;
    std::int16_t look_yaw = 0;   // 1/256 degree, clamped to +-kLookDeltaMax
    std::int16_t look_pitch = 0; // 1/256 degree, clamped to +-kLookDeltaMax
    std::uint64_t held = 0;

    std::vector<BodyEdge> edges; // at most kMaxNewEdgesPerCommand, in order

    friend bool operator==(const BodyIntentV1&, const BodyIntentV1&) = default;
};

// Clamp a summed look delta to the per-tick limit before it is encoded.
[[nodiscard]] constexpr std::int16_t ClampLookDelta(std::int64_t raw) noexcept {
    if (raw > kLookDeltaMax) {
        return kLookDeltaMax;
    }
    if (raw < -kLookDeltaMax) {
        return -kLookDeltaMax;
    }
    return static_cast<std::int16_t>(raw);
}

// ---- Verb table -------------------------------------------------------------

// Exclusive resource a queued press waits on. Control verbs never queue.
enum class VerbChannel : std::uint8_t {
    Motion = 0,
    Hands = 1,
    Interaction = 2,
    Module = 3,
    Control = 4,
};
inline constexpr std::size_t kQueuedChannelCount = 4;

// Tie order when several channel heads become legal on one tick.
enum class VerbPriority : std::uint8_t {
    ForcedReaction = 0,
    Detachment = 1,
    Defense = 2,
    Commitment = 3,
    Traversal = 4,
    Motion = 5,
};

enum class Payload : std::uint8_t {
    Forbidden = 0,
    Optional = 1,
    Required = 2,
};

struct VerbSpec {
    std::uint8_t verb_namespace;
    std::uint8_t verb;
    const char* name;
    VerbChannel channel;
    VerbPriority priority;
    bool hold;                 // accepts Up (release) edges
    std::uint8_t window_ticks; // buffer window: receipt .. receipt + N - 1
    Payload sector;
    Payload target;
    Payload seat;
    Payload addressed;
};

namespace verbs {
inline constexpr std::uint8_t kCore = static_cast<std::uint8_t>(VerbNamespace::Core);
inline constexpr std::uint8_t kHandling = static_cast<std::uint8_t>(VerbNamespace::Handling);
inline constexpr std::uint8_t kModule = static_cast<std::uint8_t>(VerbNamespace::Module);

inline constexpr std::uint8_t kJump = 1;
inline constexpr std::uint8_t kStanceStep = 2;
inline constexpr std::uint8_t kTraverse = 3;
inline constexpr std::uint8_t kDismount = 4;
inline constexpr std::uint8_t kCancel = 5;

inline constexpr std::uint8_t kUse = 1;
inline constexpr std::uint8_t kMelee = 2;
inline constexpr std::uint8_t kGuard = 3;
inline constexpr std::uint8_t kThrow = 4;
inline constexpr std::uint8_t kReload = 5;
inline constexpr std::uint8_t kGrab = 6;
inline constexpr std::uint8_t kMount = 7;
} // namespace verbs

inline constexpr std::array<VerbSpec, 12> kVerbTable{{
    {verbs::kCore,
     verbs::kJump,
     "jump",
     VerbChannel::Motion,
     VerbPriority::Motion,
     false,
     6,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kCore,
     verbs::kStanceStep,
     "stance_step",
     VerbChannel::Motion,
     VerbPriority::Motion,
     false,
     6,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kCore,
     verbs::kTraverse,
     "traverse",
     VerbChannel::Motion,
     VerbPriority::Traversal,
     false,
     9,
     Payload::Forbidden,
     Payload::Optional,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kCore,
     verbs::kDismount,
     "dismount",
     VerbChannel::Interaction,
     VerbPriority::Detachment,
     false,
     15,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Optional,
     Payload::Forbidden},
    {verbs::kCore,
     verbs::kCancel,
     "cancel",
     VerbChannel::Control,
     VerbPriority::Defense,
     false,
     1,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Required},
    {verbs::kHandling,
     verbs::kUse,
     "use",
     VerbChannel::Hands,
     VerbPriority::Commitment,
     true,
     6,
     Payload::Forbidden,
     Payload::Optional,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kMelee,
     "melee",
     VerbChannel::Hands,
     VerbPriority::Commitment,
     false,
     9,
     Payload::Required,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kGuard,
     "guard",
     VerbChannel::Hands,
     VerbPriority::Defense,
     true,
     6,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kThrow,
     "throw",
     VerbChannel::Hands,
     VerbPriority::Commitment,
     false,
     6,
     Payload::Optional,
     Payload::Optional,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kReload,
     "reload",
     VerbChannel::Hands,
     VerbPriority::Commitment,
     false,
     12,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kGrab,
     "grab",
     VerbChannel::Interaction,
     VerbPriority::Commitment,
     true,
     9,
     Payload::Forbidden,
     Payload::Required,
     Payload::Forbidden,
     Payload::Forbidden},
    {verbs::kHandling,
     verbs::kMount,
     "mount",
     VerbChannel::Interaction,
     VerbPriority::Commitment,
     false,
     15,
     Payload::Forbidden,
     Payload::Required,
     Payload::Required,
     Payload::Forbidden},
}};

// Every module verb shares one shape: a module ID selects its meaning.
inline constexpr VerbSpec kModuleVerbSpec{verbs::kModule,
                                          0,
                                          "module",
                                          VerbChannel::Module,
                                          VerbPriority::Motion,
                                          true,
                                          6,
                                          Payload::Optional,
                                          Payload::Optional,
                                          Payload::Optional,
                                          Payload::Optional};

// Returns the pinned spec, or null for an unknown namespace/verb. Module verbs
// (any non-zero verb) resolve to kModuleVerbSpec.
[[nodiscard]] constexpr const VerbSpec* FindVerbSpec(std::uint8_t verb_namespace,
                                                     std::uint8_t verb) noexcept {
    if (verb_namespace == verbs::kModule) {
        return verb == 0 ? nullptr : &kModuleVerbSpec;
    }
    for (const VerbSpec& spec : kVerbTable) {
        if (spec.verb_namespace == verb_namespace && spec.verb == verb) {
            return &spec;
        }
    }
    return nullptr;
}

// Dense index (0..11) of a core or handling verb, or -1. Module verbs have none.
[[nodiscard]] constexpr int VerbIndex(std::uint8_t verb_namespace, std::uint8_t verb) noexcept {
    for (std::size_t i = 0; i < kVerbTable.size(); ++i) {
        if (kVerbTable[i].verb_namespace == verb_namespace && kVerbTable[i].verb == verb) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// ---- Receipts ---------------------------------------------------------------

enum class EdgeStatus : std::uint8_t {
    Pending = 1,   // accepted, waiting; carries the deadline
    Started = 2,   // terminal: the action started (or the control edge applied)
    Cancelled = 3, // terminal
    Expired = 4,   // terminal: the window passed without a legal tick
    Refused = 5,   // terminal
};

[[nodiscard]] constexpr bool IsTerminal(EdgeStatus status) noexcept {
    return status != EdgeStatus::Pending;
}

enum class EdgeReason : std::uint8_t {
    None = 0,
    UnsupportedVerb = 1,
    InvalidPayload = 2,
    Overflow = 3,
    SequenceWindow = 4,
    ReleasedBeforeStart = 5,
    ExplicitCancel = 6,
    UnmatchedRelease = 7,
    NoCancelTarget = 8,
    HostRefused = 9,
};

// One receipt record. Pending is returned immediately at admission; exactly one
// terminal record follows per unique edge sequence.
struct EdgeReceipt {
    std::uint32_t sequence = 0;
    EdgeStatus status = EdgeStatus::Pending;
    EdgeReason reason = EdgeReason::None;
    std::uint8_t host_code = 0; // detail supplied by the host on HostRefused
    std::uint64_t tick = 0;     // admission tick (Pending) or resolution tick
    std::uint64_t deadline = 0; // last legal tick of the edge's window

    friend constexpr bool operator==(const EdgeReceipt&, const EdgeReceipt&) = default;
};

} // namespace luminumbra::body
