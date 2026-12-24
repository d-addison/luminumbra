#pragma once

#include "body/BodyProfile.h"
#include "body/BodyStep.h"
#include "body/GroundActions.h"
#include "body/RigGeometry.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {

// The immutable modules one biped owner runs. Shared by every host.
struct BipedPolicy {
    body::RigGeometry rig;
    std::shared_ptr<const body::BodyProfile> profile;
    body::BipedStances stances;
    body::MotionProfile motion;
};

// The generated player rig and the shipped Balanced preset. Null on refusal.
[[nodiscard]] std::shared_ptr<const BipedPolicy>
CompileBalancedBiped(std::string& error, std::string_view server_restriction = {});

// The box a biped can reach or grow into during one tick, in millimetres:
// travel in any direction at the fastest action, stairs and standing headroom.
[[nodiscard]] body::PathBox BipedReach(const body::BodyEntry& entry, const BipedPolicy& policy);

// Composes gait, stance, ground actions, stamina and buoyancy for one tick.
// The registry must not be resized between Begin and End. Bodies that were not
// added keep the host's own hooks, so every key has exactly one motion writer.
class BipedRoster {
public:
    using Gather = std::function<body::SweepFault(
        const body::PathBox&, body::CandidateSet&, body::WorkBudget&)>;

    BipedRoster() = default;
    BipedRoster(const BipedRoster&) = delete;
    BipedRoster& operator=(const BipedRoster&) = delete;
    ~BipedRoster() {
        End();
    }

    // False leaves the body out: the host must hold it at its last state.
    [[nodiscard]] bool Add(body::BodyEntry& entry,
                           std::shared_ptr<const BipedPolicy> policy,
                           const body::BodyLoad& load,
                           const body::MediumView& medium,
                           const body::CollisionLease& lease,
                           body::OwnerToken token,
                           const Gather& gather);
    // Routes the added keys and forwards all others to the hooks already set.
    void Bind(body::StepHooks& hooks);
    void End();
    [[nodiscard]] std::size_t size() const {
        return m_used;
    }

private:
    struct Seat {
        body::BodyKey key;
        std::shared_ptr<const BipedPolicy> policy;
        body::BodyEntry* entry = nullptr;
        body::CandidateSet set;
        std::optional<body::GroundActions> actions;
    };
    [[nodiscard]] body::GroundActions* Find(const body::BodyKey& key);

    std::vector<std::unique_ptr<Seat>> m_seats; // stable addresses, reused each tick
    std::size_t m_used = 0;
};

} // namespace luminumbra::game
