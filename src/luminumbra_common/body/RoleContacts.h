#pragma once

#include "body/HeldMotion.h"
#include "body/MeleeClock.h"
#include "net/BodyPrediction.h"

namespace luminumbra::body {

enum class ContactLayer : std::uint8_t {
    World,
    Shield,
    Guard,
    Hurt
};
enum class ItemRegion : std::uint8_t {
    Edge,
    Blunt,
    Tip
};

struct RoleVolume {
    SweepCandidate shape;
    ContactLayer layer = ContactLayer::World;
    std::uint16_t region = 0;
    friend bool operator==(const RoleVolume&, const RoleVolume&) = default;
};

struct ReleasePath {
    BodyKey owner;
    SweepShapeSet item; // grip-local capsules
    std::array<ItemRegion, kMaxRigHeldShapes> labels{};
    std::array<SweepPose, kReleaseIntervals + 1> knots{};
};

struct RoleContact {
    BodyKey owner;
    SweepHit hit; // time is relative to the full tick
    ContactLayer layer = ContactLayer::World;
    ItemRegion item = ItemRegion::Edge;
    std::uint16_t region = 0;
    std::int32_t closing_mm_s = 0;
    bool glance = false;
    bool reduced = false;
    friend bool operator==(const RoleContact&, const RoleContact&) = default;
};

struct ImpactId {
    Luminumbra::Net::BodyEventId action;
    BodyKey target;
    GeometryId world;
    std::uint8_t ordinal = 0;
    friend bool operator==(const ImpactId&, const ImpactId&) = default;
};

struct BodyImpact {
    ImpactId id;
    std::uint64_t tick = 0;
    RoleContact contact;
    Defense defense = Defense::Open;
    Reaction reaction = Reaction::None;
    std::uint16_t damage = 0;
    std::uint16_t severity = 0;
    std::uint16_t guard_cost = 0;
    std::uint8_t duration = 0;
    std::uint8_t hold = 0;
    bool leg_injury = false;
    std::array<std::int32_t, 3> impulse_mm_s{};
    std::array<std::int32_t, 3> recoil_mm_s{};
    friend bool operator==(const BodyImpact&, const BodyImpact&) = default;
};

// Inputs for one attempt. Regions are authored on rig
// hurt shapes. Equipment and protection are frozen before the attempt.
struct MeleeEquipment {
    BodyKey owner;
    std::array<ItemRegion, kMaxRigHeldShapes> labels{};
    std::int32_t arc = 90 * 256;
    bool protected_body = false;
    bool braced = false;
};

struct EffectInput {
    const RoleContact& contact;
    Defense defense = Defense::Open;
    std::uint32_t mass_g = 0;
    std::uint32_t target_mass_g = 0;
    std::uint16_t stamina = 0;
    bool protected_body = false;
    bool braced = false;
};

struct MeleeReport {
    CustodyReport custody;
    std::vector<BodyImpact> impacts;
    WorkCounter hurt_shapes;
};

// Both callbacks run synchronously on the scratch transaction. The host
// owns policy and supplies the custody adapter. No game headers are required.
struct MeleeHooks {
    MeleeRules rules;
    std::function<bool(const EffectInput&, BodyImpact&)> evaluate;
    std::function<BodyStepResult(const CarryActions&, CustodyReport&)> step;
};

[[nodiscard]] BodyStepResult ResolveMelee(const BodyRegistry& registry,
                                          std::uint64_t tick,
                                          const CarryInputs& inputs,
                                          const CarryGraph& custody,
                                          const MeleeHooks& hooks,
                                          std::span<const MeleeEquipment> equipment,
                                          MeleeReport& report);

[[nodiscard]] bool ContactBefore(const RoleContact& a, const RoleContact& b);

// The supplied grips already contain resolved footwork, lean and parent turn.
// Arc is signed, in body yaw units. Each interval must turn at most 30 degrees.
[[nodiscard]] SweepFault BuildReleasePath(const MeleeClock& clock,
                                          const GripBinding& grip,
                                          SweepPose begin,
                                          SweepPose end,
                                          std::int32_t arc,
                                          ReleasePath& out);

// Charges include the initial overlap pass and at most one tangent resweep.
// An exhausted budget publishes no partial contact list.
[[nodiscard]] SweepFault SweepRoles(const ReleasePath& path,
                                    std::span<const RoleVolume> scene,
                                    HeldWork& held,
                                    WorkBudget& budget,
                                    std::vector<RoleContact>& contacts);
} // namespace luminumbra::body
