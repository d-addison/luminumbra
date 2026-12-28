#pragma once

#include "body/BipedMotion.h"
#include "body/BodyHands.h"

namespace luminumbra::body {

inline constexpr std::uint32_t kHeldCastBudget = 16;
inline constexpr std::uint32_t kHeldPairBudget = 128;
inline constexpr std::uint32_t kReleaseIntervals = 4;

struct HeldWork {
    WorkCounter solids;
    WorkCounter casts;
    WorkCounter pairs;

    // Also charge casts made by the common movement and posture passes
    // whenever their shape set included this attachment.
    [[nodiscard]] SweepFault
    Charge(std::size_t shapes, std::size_t candidates, std::uint32_t count = 1);
};

struct ThrowProfile {
    std::int32_t speed_mm_s = 0;
    std::uint32_t reference_mass_g = 0;
};

struct HeldPath {
    SweepPose pose;
    std::array<std::int32_t, 3> velocity_mm_s{};
    std::uint16_t obstruction = 0;
    [[nodiscard]] bool clear() const {
        return obstruction == 0;
    }
};

// Use the same clearance above the feet for the socket and its attached shapes.
[[nodiscard]] inline Vec3i GripOffset(const GripBinding& grip, Vec3i torso) {
    return CarryOffset({grip.solids.shapes.data(), grip.solids.count}, torso);
}

// Applied once to the resolved parent. A body pose uses the feet as origin,
// a detached object uses its primary socket.
[[nodiscard]] SweepPose GripPose(const GripBinding& grip, Vec3i offset, const BodyState& state);
[[nodiscard]] SweepShapeSet DetachedShapes(const GripBinding& grip);

// All paths use one frozen gather. An ordinary blockage retains custody.
// A typed fault aborts publication of the entire tick.
[[nodiscard]] SweepFault LiftToGrip(const GripBinding& grip,
                                    const SweepPose& from,
                                    const CandidateSet& scene,
                                    WorkBudget& budget,
                                    HeldWork& work,
                                    HeldPath& path);
[[nodiscard]] SweepFault PlaceHeld(const GripBinding& grip,
                                   const CandidateSet& scene,
                                   WorkBudget& budget,
                                   HeldWork& work,
                                   HeldPath& path);
[[nodiscard]] SweepFault ReleaseHeld(const GripBinding& grip,
                                     const ThrowProfile& profile,
                                     std::uint32_t mass_g,
                                     std::uint8_t ticks,
                                     const CandidateSet& scene,
                                     WorkBudget& budget,
                                     HeldWork& work,
                                     HeldPath& path);

// Test an incoming path against the actual moving volumes. A contact later
// than the first exposed region cannot cover it. Guard policy belongs to the game.
[[nodiscard]] SweepFault ShieldCoverage(const SweepBody& shield,
                                        const SweepBody& incoming,
                                        std::uint16_t region_toi,
                                        WorkBudget& budget,
                                        HeldWork& work,
                                        std::optional<SweepHit>& contact);

// Isolated host fixture. A catalogue object uses Other and its persistent
// ground ID. A downed proxy keeps the avatar/creature key and has type zero.
// Its independent motion writer is suspended for the duration of proxy use.
struct CarryObject {
    BodyKey key;
    std::uint32_t type = 0;
    GripSpec grip;
    BodyKey parent;
    SweepPose pose;
    bool in_flight = false;
    std::array<std::int32_t, 3> velocity_mm_s{};
    friend bool operator==(const CarryObject&, const CarryObject&) = default;
};

struct CarryGraph {
    std::vector<CarryObject> objects;
    [[nodiscard]] const CarryObject* Find(const BodyKey& key) const;
    [[nodiscard]] bool WouldCycle(BodyKey parent, BodyKey child) const;
};

enum class CustodyReason : std::uint8_t {
    None,
    Unknown,
    Claimed,
    Cycle,
    HandsBusy,
    OutOfReach,
    Overload,
    Blocked,
    NotHeld,
    InvalidAction,
    Storage
};

struct CustodyEvent {
    std::uint64_t tick = 0;
    BodyKey owner;
    BodyKey object;
    std::uint32_t sequence = 0;
    SweepPose socket;
    SweepPose destination;
    std::array<std::int32_t, 3> velocity_mm_s{};
    bool thrown = false;
    friend bool operator==(const CustodyEvent&, const CustodyEvent&) = default;
};

struct CustodyTrace {
    BodyKey owner;
    HeldWork held;
    WorkBudget budget;
    std::uint32_t mass_g = 0;
    CustodyReason reason = CustodyReason::None;
};

struct CustodyReport {
    std::vector<CustodyTrace> traces;
    std::vector<CustodyEvent> transfers; // published only, in typed owner order
};

// Optional handling adapter inside the same scratch transaction. A null
// legality result leaves the edge to custody. All references expire at Publish.
struct CarryActions {
    std::function<std::optional<LegalityVerdict>(
        const BodyKey&, const HandState&, const GripBinding*, const LegalityQuery&)>
        legal;
    std::function<SweepFault(BipedModules, const DecideInput&, BodyState&, Decision&)> decide;
    std::function<SweepFault(BipedModules,
                             const DecideInput&,
                             BodyState&,
                             SweepShapeSet&,
                             const CandidateSet&,
                             WorkBudget&)>
        posture;
    std::function<void(
        const BodyKey&, const CarryObject*, const GripBinding&, Vec3i, CustodyTrace&)>
        pose;
    std::function<SweepFault(std::span<ContactBody>, BodyKey&)> contacts;
};

struct CarryInputs {
    const BodyProfile& profile;
    const RigGeometry& rig;
    const BipedStances& stances;
    ThrowProfile throwing;
    // Complete frozen gather for this fixture, including external occupants.
    // The adapter adds the roster and other cargo to placement checks.
    std::span<const SweepCandidate> obstacles;
    BodyLoad load{}; // other equipment and inventory only
    std::function<bool(const BodyKey&, const BodyState&)> settle;
    // Optional handling constraints and end-pose response, both in scratch.
    std::function<SweepFault(const DecideInput&, const CarryObject*, BipedModules&)> handling{};
    std::function<SweepFault(
        BodyState&, HandState&, const CarryObject*, const CandidateSet&, CustodyTrace&)>
        response{};
    const CarryActions* actions = nullptr;
};

// The host owns the backing records. These operations only touch scratch
// storage and must be discarded together with the graph on refusal.
struct CarryStorage {
    std::function<bool(CarryObject&)> locate;
    std::function<bool(const CarryObject&)> claim;
    std::function<bool(const CarryObject&, const SweepPose&)> place;
};

[[nodiscard]] BodyStepResult StepCarriers(BodyRegistry& registry,
                                          std::uint64_t tick,
                                          const CarryInputs& inputs,
                                          CarryGraph& scratch,
                                          const CarryStorage& storage,
                                          CustodyReport& report);
} // namespace luminumbra::body
