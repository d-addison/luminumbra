#pragma once

#include "body/BodyNavigation.h"
#include "body/BodyStep.h"

namespace luminumbra::body {

// Core jump and traverse are the shared player/AI requests. The feature's
// module verbs select a particular action or cancel a started sequence.
// Up releases a ladder or climb. Core cancel still addresses the FIFO.
enum class Traversal : std::uint8_t {
    None,
    Jump,
    Vault,
    Mantle,
    Ladder,
    Climb,
    Cancel
};

inline constexpr std::uint16_t kTraversalSchema = 1;
inline constexpr std::uint16_t kTraversalBytes = 114;
inline constexpr std::int32_t kJumpSpeedMmS = 5000;
inline constexpr std::uint16_t kVaultDebit = 800; // hundredths of a point
inline constexpr std::int64_t kTraversalGap = kDistanceSlackMm + kContactGapMm;
// Stay above the downward support cast until the final exit step.
inline constexpr std::int64_t kRailExitGap = kTraversalGap + 1;
inline constexpr std::int64_t kRailCrossingGap = 2 * kRailExitGap;
inline constexpr std::int64_t kTraversalClearance = 120;

[[nodiscard]] constexpr bool RootLed(Traversal action) {
    return action == Traversal::Vault || action == Traversal::Mantle;
}

[[nodiscard]] constexpr int TraversalTicks(Traversal action) {
    return action == Traversal::Vault ? 12 : 21;
}

[[nodiscard]] constexpr int CommitTick(Traversal action) {
    return action == Traversal::Vault ? 3 : 5;
}

// Cumulative local displacement at each boundary from zero to TraversalTicks.
// Admission and root motion sweep the same chords between these points.
[[nodiscard]] Vec3i TraversalPoint(Traversal action, Vec3i end, std::int64_t apex, int tick);

// A descriptor names a solid face. The existing V1 target field addresses
// the solid by provider, subshape and generation. No array indices on wire.
[[nodiscard]] BodyKey TraversalKey(const GeometryId& id);

// The host freezes the whole approach, obstacle and exit corridor at Read.
// Limits include effective hand reach. Optional routed requests must pass
// the navigation query again, in addition to the physical tests below.
struct TraversalView {
    const BodyProfile& profile;
    const CandidateSet& candidates;
    std::span<const TraversalDescriptor> descriptors;
    NavigationLimits limits;
    const ai::NavGrid* grid = nullptr;
    const NavigationLink* link = nullptr;
    bool free_hands = true;
    bool contextual = true;
};

struct TraversalAdmission {
    Traversal action = Traversal::None;
    BodyKey target{};
    Vec3i rail{}; // aligned body origin on the outward side
    Vec3i landing{};
    std::int64_t top = 0;
    std::int64_t bottom = 0;
    std::uint64_t support = 0;
    std::uint16_t debit = 0;
    RouteReason reason = RouteReason::None;
    SweepFault fault = SweepFault::None;
};

// 'active' pins a previously admitted verb and target during follow.
// The same budget must accompany the subsequent body sweep and posture.
[[nodiscard]] TraversalAdmission AdmitTraversal(const TraversalView& view,
                                                const BodyState& state,
                                                const SweepShapeSet& shapes,
                                                const BodyEdge& edge,
                                                std::uint8_t grace,
                                                WorkBudget& budget,
                                                Traversal active = Traversal::None);

} // namespace luminumbra::body
