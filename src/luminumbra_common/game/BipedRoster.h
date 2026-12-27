#pragma once

#include "body/BodyProfile.h"
#include "body/BodyStep.h"
#include "body/GroundActions.h"
#include "body/RigGeometry.h"
#include "game/LiveCombat.h"
#include "game/RaceBodies.h"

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
    std::optional<CombatKit> arms; // empty: the profile has no hands or strikes
};

// The generated player rig and the shipped Balanced preset. Null on refusal.
[[nodiscard]] std::shared_ptr<const BipedPolicy>
CompileBalancedBiped(std::string& error, std::string_view server_restriction = {});

// The same body built from one race's stance heights, stride and, with `with_speeds`, gait
// speeds. The default race without speeds is exactly CompileBalancedBiped. Eye height and
// the other view fields are not part of the simulated body.
[[nodiscard]] std::shared_ptr<const BipedPolicy>
CompileRaceBiped(const RaceBody& race,
                 std::string& error,
                 std::string_view server_restriction = {},
                 bool with_speeds = true);

// The box a biped can reach or grow into during one tick, in millimetres:
// travel in any direction at the fastest action, stairs and standing headroom.
[[nodiscard]] body::PathBox BipedReach(const body::BodyEntry& entry, const BipedPolicy& policy);

// Prepare a held ledger result from canonical input, including an active grab Up.
[[nodiscard]] bool PrepareBipedHold(const body::BodyProfile& profile,
                                    const body::BodyState& begin,
                                    body::ResolvedTick& held);

// Composes gait, stance, ground actions, hands, strikes, stamina and buoyancy
// for one tick.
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

    // What the hands and strikes of this tick may read. Call it before Add.
    // Without it, no item can be picked up and no creature can be hit.
    void Enter(const CombatWorld& world) {
        m_combat.Begin(world);
    }
    // What the hands and strikes did. Apply it only after a published step.
    [[nodiscard]] const CombatReport& combat() const {
        return m_combat.report();
    }

    bool KeepHeld(body::BodyState& state, body::SweepShapeSet& shapes, CombatReport& out) {
        return m_combat.KeepHeld(state, shapes, out);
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
    // A host with fallible transfers validates commands against final destinations.
    void Bind(body::StepHooks& hooks, bool host_validates_transfers = false);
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
        LiveCombat::Fighter* fighter = nullptr;
    };
    [[nodiscard]] Seat* Find(const body::BodyKey& key);
    // The seat's modules and the shapes the registry holds for it, as they are now.
    [[nodiscard]] std::function<void()> Checkpoint(Seat& seat);

    std::vector<std::unique_ptr<Seat>> m_seats; // stable addresses, reused each tick
    std::size_t m_used = 0;
    LiveCombat m_combat;
};

} // namespace luminumbra::game
