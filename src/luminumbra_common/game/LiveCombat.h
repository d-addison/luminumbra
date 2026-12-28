#pragma once

#include "body/BodyRegistry.h"
#include "body/GroundActions.h"
#include "body/HeldMotion.h"
#include "body/RigGeometry.h"
#include "body/RoleContacts.h"
#include "game/BodyEffects.h"
#include "world/GroundObjectStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace luminumbra::game {

// One region of the body a strike can hurt, in the standing body frame.
struct HurtVolume {
    body::SweepShape shape;
    std::uint16_t region = 0;
};

// The compiled arms of one biped: what it carries, what it swings and what it
// guards with. The same volumes serve empty hands and every held item, because
// no item in the catalogue has a shape of its own yet.
struct CombatKit {
    body::GripSpec spec;
    body::GripBinding carry;
    body::GripBinding swing;
    body::GripBinding guard;
    std::vector<HurtVolume> hurts;
};

// Empty when the rig has no "grip", "swing" and "guard" socket.
[[nodiscard]] std::optional<CombatKit> CompileCombatKit(const body::RigGeometry& rig);

// A living creature a strike can reach. The host fills these in id order.
struct CombatTarget {
    std::uint64_t id = 0;
    std::array<std::int64_t, 3> feet_mm{};
    std::int32_t height_mm = 0;
    std::int32_t radius_mm = 0;
    std::uint32_t mass_g = 0;
};

// A loose prop that stands free and that a strike can reach, as an upright box.
struct CombatProp {
    std::uint64_t id = 0;
    std::array<std::int64_t, 3> center_mm{};
    body::Vec3i half_mm{};
    std::int32_t yaw = 0;
    std::uint32_t mass_g = 0;
};

// The loose props near the arms, and the bodies that carry or drag one.
struct CombatProps {
    std::vector<CombatProp> targets; // ascending by id
    std::vector<std::uint64_t> carriers;
    std::vector<std::uint64_t> held_props;
};

// A held item that disappears in this step: eaten or put away, say. The rules
// that ask for it live with the host.
struct CombatSpend {
    body::BodyKey owner;
    body::BodyKey object;
};

// An item on the ground that goes into a free hand in this step, without a reach: out
// of a chest, say. It stays on the ground for a hand that is not free.
struct CombatGift {
    body::BodyKey owner;
    std::uint64_t object = 0;
};

struct CreatureContact {
    std::array<std::int64_t, 3> from_mm{};
    std::array<std::int64_t, 3> at_mm{};
    bool missed = false; // A completed swing. An interruption returns no contact at all.
};

struct CreatureAttempt {
    std::uint64_t creature = 0;
    body::BodyKey target;
    std::uint64_t tick = 0;
};

// A creature may supply a fixed contact or decide where it lands after movement and
// hand strikes. Guards and damage follow the same rules as for a strike by hand.
struct CreatureStrike {
    std::uint64_t creature = 0; // the id of its CombatTarget
    body::BodyKey target;       // an avatar
    std::array<std::int64_t, 3> from_mm{};
    std::array<std::int64_t, 3> at_mm{}; // the point of contact
    std::uint32_t mass_g = 0;            // that moves with the jaw or the claw
    std::int32_t closing_mm_s = 0;
    std::uint16_t region = 0; // of the target: 0 body, 1 head, 2 legs
    body::ItemRegion item = body::ItemRegion::Blunt;
    std::uint8_t sector = 1; // the side it comes from, like that of a strike by hand
    std::function<std::optional<CreatureContact>(const body::BodyState&,
                                                 std::span<const body::BodyImpact>)>
        resolve{};
};

[[nodiscard]] bool ValidCreatureStrikeForce(const CreatureStrike& strike,
                                            const body::BodyState& target);
[[nodiscard]] bool
ValidCreatureContact(const CreatureStrike& strike,
                     const CreatureContact& contact,
                     const body::BodyState& target,
                     std::optional<std::array<std::int64_t, 3>> hunter_mm = std::nullopt);
[[nodiscard]] bool ValidCreatureStrike(const CreatureStrike& strike, const body::BodyState& target);

// What the arms may read from the world during one tick. Nothing here is
// written: the host applies the report after the step was published.
struct CombatWorld {
    std::function<std::optional<Luminumbra::world::GroundObject>(std::uint64_t)> ground;
    std::span<const CombatTarget> creatures;
    std::span<const CombatProp> props;
    // The bodies that carry or drag a loose prop, besides what is in their hand.
    std::span<const std::uint64_t> carriers;
    std::span<const std::uint64_t> held_props;
    // Skipped for a body that no longer holds that very item.
    std::span<const CombatSpend> spenders;
    std::span<const CombatGift> gifts;
    // Ground claims and gifts spend the same budget. Waiting drops already have a slot.
    const std::deque<Luminumbra::world::GroundObject>* waiting = nullptr;
    std::size_t take_limit = (std::numeric_limits<std::size_t>::max)();
    std::span<const CreatureStrike> strikes;
    std::vector<body::BodyKey> sheltered; // no strike reaches them
    std::function<bool(
        const body::BodyProfile&, const body::BodyState&, std::span<const body::BodyImpact>)>
        lethal{};
};

struct CombatTake {
    body::BodyKey owner;
    std::uint64_t object = 0;
    std::uint32_t sequence = 0;
    bool waiting = false;
    bool received = false; // From storage or another giver, rather than a reach.
};

struct CombatCarry {
    body::BodyKey owner;
    body::BodyKey object;
    body::SweepPose pose;
    std::array<std::int32_t, 3> velocity_mm_s{};
};

// The grab or throw key let go of a loose prop. The host moves the prop.
struct CombatPropRelease {
    body::BodyKey owner;
    bool thrown = false;
};

struct CombatSpent {
    body::BodyKey owner;
    body::BodyKey object;
    // What it was. The host fills this in when it applies the report.
    std::optional<Luminumbra::world::GroundObject> item;
};

// Valid only when the step was published. Takes come before transfers.
struct CombatReport {
    body::CustodyReport custody;
    std::vector<CombatTake> taken;
    std::vector<CombatCarry> carried;
    // A creature target has BodyKind::Creature, a loose prop BodyKind::Other.
    std::vector<body::BodyImpact> impacts;
    std::vector<CreatureAttempt> attempts;
    std::vector<CombatPropRelease> prop_releases;
    std::vector<CombatSpent> spent;
};

// The strike policy of the live game. An injured leg is part of the published impact:
// world/BodyHealth.h keeps it and heals it, so the clock of the arms does not store it too.
class LiveEffects final : public BodyEffects {};

// An acknowledged Up must survive even if no hand writer runs this tick.
using body::RecordGrabRelease;

[[nodiscard]] body::BodyKey GroundItemKey(std::uint64_t object);
[[nodiscard]] body::CarryObject HeldItem(const CombatKit& kit,
                                         const Luminumbra::world::GroundObject& object,
                                         const body::BodyKey& owner);

// Runs the custody and melee rules of StepCustody and StepMelee on a roster in
// which every body has its own profile, ground and actions. A problem with one
// pair of hands refuses or stops that action. It never refuses the whole step.
class LiveCombat {
public:
    class Fighter;

    LiveCombat();
    ~LiveCombat();
    LiveCombat(const LiveCombat&) = delete;
    LiveCombat& operator=(const LiveCombat&) = delete;

    void Begin(const CombatWorld& world);
    // Null when the profile has no arms or their state is unreadable. The
    // references must stay valid until End.
    [[nodiscard]] Fighter* Join(const body::BodyProfile& profile,
                                const CombatKit& kit,
                                body::BodyEntry& entry,
                                body::GroundActions& actions);
    // Takes a body back out, before any other call named it.
    void Leave(const Fighter& fighter);
    void End();
    [[nodiscard]] const CombatReport& report() const {
        return m_report;
    }

    // Pure reference check against the surviving items of this step.
    [[nodiscard]] bool KnownItem(const body::BodyKey& target) const;
    [[nodiscard]] body::LegalityVerdict Legal(Fighter& fighter, const body::LegalityQuery& query);
    [[nodiscard]] body::SweepFault Decide(Fighter& fighter,
                                          const body::DecideInput& in,
                                          body::BodyState& state,
                                          body::Decision& d);
    [[nodiscard]] body::SweepFault Posture(Fighter& fighter,
                                           const body::DecideInput& in,
                                           body::BodyState& state,
                                           body::SweepShapeSet& shapes,
                                           const body::CandidateSet& candidates,
                                           body::WorkBudget& budget);
    [[nodiscard]] body::SweepFault
    Attachments(Fighter& fighter, body::BodyState& state, body::SweepShapeSet& shapes);
    void Contacts(std::span<body::ContactBody> roster);
    bool KeepHeld(body::BodyState& state, body::SweepShapeSet& shapes, CombatReport& out);
    // Puts one fighter, and what the report holds, back as they are now. The
    // closure copies the whole fighter, so a member added later is covered; the
    // report is cut back to its current length. May be called any number of times.
    [[nodiscard]] std::function<void()> Checkpoint(Fighter& fighter);

private:
    [[nodiscard]] Fighter* Find(const body::BodyKey& key);
    [[nodiscard]] bool Acquire(Fighter& fighter, const CombatTake& take);
    [[nodiscard]] body::LegalityVerdict Claim(Fighter& fighter, const body::BodyEdge& edge);
    [[nodiscard]] body::LegalityVerdict Handle(Fighter& fighter, const body::BodyEdge& edge);
    void Release(Fighter& fighter, const body::BodyState& state, body::SweepShapeSet& shapes);
    void Spend(Fighter& fighter, body::SweepShapeSet& shapes);
    void Receive(Fighter& fighter);
    void Trace(Fighter& fighter, std::vector<body::RoleContact>& hits) const;
    void Resolve(std::span<const body::RoleContact> group);
    [[nodiscard]] body::BodyKey BodySource(const body::BodyKey& key) const;
    void Hurt(Fighter& target, const body::BodyImpact& impact, std::uint8_t sector) const;
    void StruckByCreatures();

    CombatWorld m_world;
    LiveEffects m_effects;
    std::vector<std::unique_ptr<Fighter>> m_fighters;
    // Keep contact traversal in join order and index lookups independently.
    std::vector<Fighter*> m_byKey;
    CombatReport m_report;
};

} // namespace luminumbra::game
