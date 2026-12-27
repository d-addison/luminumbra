#pragma once

#include "body/Buoyancy.h"
#include "body/FallRecovery.h"

namespace luminumbra::body {

// Module verbs for ground.actions. Cancel addresses an already-started
// sequence. Core cancel still targets presses pending in the ledger.
enum class GroundVerb : std::uint8_t {
    Slide = 1,
    Dive,
    Dolphin,
    Cancel
};

enum class GroundRefusal : std::uint8_t {
    Disabled = 1,
    Payload,
    Sprint,
    Clearance,
    Rearm,
    Committed,
    Stamina
};

inline constexpr std::uint16_t kGroundSchema = 1;
inline constexpr std::uint16_t kGroundBytes = 14;

struct GroundMemory {
    std::uint32_t sequence = 0;
    std::int16_t x = 0, z = 0; // pinned world dive heading, Q15
    std::uint8_t rearm = 0;
    std::uint8_t consecutive = 0;
    std::int32_t impact_mm_s = 0;
};

[[nodiscard]] bool
ReadGround(const BodyProfile& profile, const BodyState& state, GroundMemory& out);
[[nodiscard]] bool
WriteGround(const BodyProfile& profile, const GroundMemory& memory, BodyState& state);

// One instance per due body and attempt. The caller supplies a complete
// frozen gather (including standing clearance) and its charged work. Bind
// Legal to BodyEntry and the three stage callbacks to StepHooks. Only
// BodyState and the shapes committed by StepBodies survive a tick.
struct GroundActions {
    BipedModules biped;
    const BodyEntry& entry;
    const CandidateSet& frozen;
    WorkBudget work{};

    [[nodiscard]] SweepFault
    Prepare(const MediumView& view, const CollisionLease& lease, OwnerToken owner);
    [[nodiscard]] LegalityVerdict Legal(const LegalityQuery& query);
    [[nodiscard]] SweepFault Decide(const DecideInput& in, BodyState& proposed, Decision& out);
    // A forced posture replaces both the action and its saved heading.
    [[nodiscard]] bool Interrupt(BodyState& proposed);
    [[nodiscard]] SweepFault
    Candidates(const BodyState& proposed, CandidateSet& set, WorkBudget& budget);
    [[nodiscard]] SweepFault Posture(const DecideInput& in,
                                     BodyState& proposed,
                                     SweepShapeSet& shapes,
                                     const CandidateSet& candidates,
                                     WorkBudget& budget);

    GroundMemory memory{};
    SurfaceWater water{};
    BodyModifiers modifiers{};
    SweepShapeSet travel{};
    SweepFault fault = SweepFault::UnknownGeometry;
    std::int64_t incident_y_mm_s = 0;

    // Copyable snapshot of every mutable member so rollback restores in place
    // without ending this object's lifetime while pointers/references exist.
    struct Snapshot {
        BipedInput input{};
        WorkBudget work{};
        GroundMemory memory{};
        SurfaceWater water{};
        BodyModifiers modifiers{};
        SweepShapeSet travel{};
        SweepFault fault = SweepFault::UnknownGeometry;
        std::int64_t incident_y_mm_s = 0;
    };

    [[nodiscard]] Snapshot Save() const;
    void Restore(const Snapshot& saved);
};

} // namespace luminumbra::body
