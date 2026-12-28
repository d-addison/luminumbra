#pragma once

#include "../body/BodySweep.h"
#include "../body/IntentLedger.h"

#include <entt/entity/fwd.hpp>

#include <cstdint>
#include <memory>
#include <optional>

namespace luminumbra::body {
struct BodyEntry;
struct BodyProfile;
struct NavigationFollower;
} // namespace luminumbra::body

namespace luminumbra::ai {

enum class WishBase : std::uint8_t {
    Brain,
    Instinct
};

enum class WishStatus : std::uint8_t {
    Ready,
    InvalidProfile,
    InvalidWish,
    Capacity,
    UnsupportedEdge,
    RenewEpoch,
    AdmissionFailed,
};

// A runtime binding for a transient actor in the shared body roster. A null
// profile leaves command production to the external controller. Only the server
// selects a profile and a base wish. Prediction consumes the sealed command.
struct BodyWishSource {
    explicit BodyWishSource(body::BodyKey owner)
        : key(owner) {}

    body::BodyKey key;
    std::shared_ptr<const body::BodyProfile> profile;
    WishBase base = WishBase::Brain;
    // Gaze, holds and discrete requests for the next tick. The final world wish
    // supplies strafe, forward and pace. No action outcome crosses this seam.
    body::PollInput requests;
    body::BodyIntentV1 sealed;
    WishStatus status = WishStatus::Ready;
    body::WorkCounter edges;
    // Retained only while a route adds an arrival check to the host's verdict.
    std::optional<body::LegalityFn> host_legality;
    std::uint64_t mirrored_tick = 0;
    std::uint64_t mirrors = 0;
};

// The axes and pace that walk with this world velocity (m/s). False when it is not finite or
// far too large; `poll` is then unchanged.
[[nodiscard]] bool
WalkInput(const body::BodyState& state, float wish_x, float wish_z, body::PollInput& poll);
// Seals `poll` for the tick after `state`, for a producer that lives next to the ledger and
// has no commands in flight.
[[nodiscard]] WishStatus SealLocalInput(const body::BodyProfile& profile,
                                        const body::BodyState& state,
                                        const body::PollInput& poll,
                                        body::BodyIntentV1& out);

// Use the typed body key, then the simulation identity for ordinary neighbours.
// Unstamped scenery ties are broken by the sampled values at the call site.
[[nodiscard]] body::BodyKey BodyDecisionKey(const entt::registry& registry, entt::entity e);

// Submit the final world velocity and optional route to the shared ledger.
// A refused step can reuse exactly the same sealed packet.
[[nodiscard]] bool SubmitBodyWish(BodyWishSource& source,
                                  float wish_x,
                                  float wish_z,
                                  bool inert,
                                  body::NavigationFollower* follower,
                                  body::BodyEntry& entry);

} // namespace luminumbra::ai
