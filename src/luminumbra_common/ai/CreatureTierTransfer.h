#pragma once

// Moves body-controlled creatures between full, coarse and suspended simulation.
//
// Full: the common body step owns the creature in a BodyRegistry.
// Coarse: certified route segments move it, at a cadence, with no actions or contacts.
// Suspended: nothing moves and no clock runs. The body waits for its region or a slot.
//
// Every function works on ticks and integers and reads no global state. The session uses
// the plan. The pool moves wait for the common body step to drive creatures: see "Body tier
// transfer" in docs/creature-entities.md.

#include "ai/CreatureBodyCodec.h"
#include "body/BodyContinuation.h"
#include "body/BodyRegistry.h"

#include <entt/entity/fwd.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace luminumbra::ai {

struct CreatureTierRules {
    std::int64_t enter_mm = 48000;
    std::int64_t leave_mm = 64000;
    std::uint16_t leave_ticks = 30;
    // Groups in the same bin rank by identity, so small steps do not swap owners.
    std::int64_t bin_mm = 8000;
    // Ticks until the plan runs again. Closing speed over it widens both distances.
    std::uint32_t cadence_ticks = 30;
    // Systems::PhysicsSystem::kSimulationOwnerBudget, less the owners players hold.
    std::size_t owner_budget = 64;
};

struct CreatureTierCandidate {
    const CreatureBodyComponent* body = nullptr;
    // The creature's region is active and due this tick.
    bool region_active = false;
    // An interaction reservation: controlled, reacting, attacking or threatened.
    bool interaction = false;
    std::int64_t distance_mm = 0; // to the nearest participant
    std::int32_t closing_mm_s = 0;
};

struct CreatureTierDecision {
    body::BodyKey key;
    CreatureBodyTier tier = CreatureBodyTier::Suspended;
    std::uint16_t outside_ticks = 0;
    // The group needs full simulation and found no room. Ask again next plan.
    bool deferred = false;
    friend bool operator==(const CreatureTierDecision&, const CreatureTierDecision&) = default;
};

// No action, queued edge, held input or impulse, and at rest on a support: the only state
// that coarse time can hold.
[[nodiscard]] bool CreatureBodySettled(const CreatureBodyComponent& body);

// One decision per candidate, in ascending key order, whatever the input order. A linked
// group is decided as one unit. Throws std::invalid_argument on duplicate or unsound input.
[[nodiscard]] std::vector<CreatureTierDecision>
PlanCreatureTiers(std::span<const CreatureTierCandidate> candidates,
                  const CreatureTierRules& rules);

enum class CreatureTransfer : std::uint8_t {
    Moved,
    // Not a sound whole group, or a body is in the wrong tier. A caller error.
    Invalid,
    // Coarse time is owed up to `tick`. Advance the creature first.
    Stale,
    // The group must finish its action or land before it can leave full simulation.
    Unsettled,
    // The pose overlaps the world, or its support is gone. Keep the tier, find a route.
    Blocked,
    Unsupported
};

// All of these move a whole group or change nothing. `tick` is the last committed tick, so
// a promoted body takes its first step at tick + 1.

// `scenes` holds one finalized scene per member, without the members of this group.
[[nodiscard]] CreatureTransfer
PromoteCreatureGroup(body::BodyRegistry& pool,
                     std::span<CreatureBodyComponent* const> group,
                     std::span<const std::span<const body::SweepCandidate>> scenes,
                     std::uint64_t tick);
// Takes the group out of the pool. `to` is Coarse, which needs a settled group, or
// Suspended, which keeps any state and is always allowed between ticks.
[[nodiscard]] CreatureTransfer DemoteCreatureGroup(body::BodyRegistry& pool,
                                                   std::span<CreatureBodyComponent* const> group,
                                                   CreatureBodyTier to,
                                                   std::uint64_t tick);
// Between Coarse and Suspended. The suspended gap is skipped, never simulated.
[[nodiscard]] CreatureTransfer SuspendCoarseCreature(CreatureBodyComponent& body,
                                                     std::uint64_t tick);
[[nodiscard]] CreatureTransfer ResumeCoarseCreature(CreatureBodyComponent& body,
                                                    std::uint64_t tick);
// Copies the state of a full body into its durable component.
[[nodiscard]] bool CaptureCreatureBody(const body::BodyRegistry& pool, CreatureBodyComponent& body);

// Why travel may not enter a segment.
enum class CreatureRouteEdge : std::uint8_t {
    Open = 0,
    Frozen = 1,      // the region beyond is not active: wait here
    Unverified = 2,  // no certificate
    Forbidden = 3,   // a medium this species may not enter
    Interaction = 4, // another body or a player is near
};

struct CreatureRouteSegment {
    CreatureRouteEdge edge = CreatureRouteEdge::Unverified;
    std::array<std::int64_t, 3> end_mm{};
    body::SupportFrame support;
    std::uint8_t medium = 0;
    std::int32_t yaw = 0;
};

// A certified path. Segments run along X first and then along Z, and are split where the
// support, medium or region changes. Height follows the segment in a straight line.
struct CreatureRoute {
    std::array<std::int64_t, 3> start_mm{};
    std::vector<CreatureRouteSegment> segments;
};
inline constexpr std::size_t kMaxCreatureRouteSegments = 256;
inline constexpr std::int64_t kMaxCreatureSegmentMm = 512000;
inline constexpr std::uint32_t kMaxCoarseSpeedMmS = 100000;

// Zero for a route that is not sound. The edge states may change without a new route.
[[nodiscard]] std::uint64_t CreatureRouteDigest(const CreatureRoute& route);
// Needs a coarse body that stands on the start of the route.
[[nodiscard]] bool BeginCreatureRoute(CreatureBodyComponent& body, const CreatureRoute& route);

enum class CoarseTravel : std::uint8_t {
    Invalid, // nothing changed
    Idle,    // no route
    Moving,
    Arrived,
    Waiting,       // at a frozen boundary; continues once the edge opens
    NeedsPromotion // full simulation must cross this edge
};
// Spends every tick from the body's last tick to `tick` exactly once. Time that is spent
// waiting is not saved up as distance.
[[nodiscard]] CoarseTravel AdvanceCoarseCreature(CreatureBodyComponent& body,
                                                 const CreatureRoute* route,
                                                 std::uint32_t speed_mm_s,
                                                 std::uint64_t tick);

// Writes a body into the creature components that mirror it. A float that already stands
// for the body's integer keeps its exact bits, so repeated transfers cannot drift.
void PublishCreatureBody(entt::registry& registry, entt::entity entity);

} // namespace luminumbra::ai
