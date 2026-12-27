#pragma once

#include "animation/BodyConstraints.h"
#include "body/BodySweep.h"
#include "body/FeatureRegistry.h"

#include <optional>
#include <span>

namespace luminumbra::body {

// The grip and optional support socket select semantic limb chains. The
// immutable definition is supplied by the host, keyed by the carried identity.
struct GripSpec {
    std::uint16_t primary = 0;
    std::optional<std::uint16_t> support;
    std::uint32_t mass_g = 0;
    std::uint64_t moment_g_mm2 = 0;
    friend bool operator==(const GripSpec&, const GripSpec&) = default;
};

struct GripPoint {
    std::uint16_t chain = 0;
    Vec3i shoulder_mm;
    Vec3i contact_mm;
    std::int32_t reach_mm = 0;
};

struct GripBinding {
    GripPoint primary;
    std::optional<GripPoint> support;
    Vec3i forward_q15;
    SweepShapeSet solids; // standing body frame, in authored order
    bool shield = false;
    [[nodiscard]] unsigned free_hands() const {
        return support ? 0u : 1u;
    }
};

[[nodiscard]] SweepFault
CompileGrip(const RigGeometry& rig, const GripSpec& spec, GripBinding& out, WorkCounter& solids);
[[nodiscard]] bool WithinReach(const GripBinding& grip,
                               const SweepPose& carrier,
                               Vec3i posture_offset,
                               Vec3i target_mm);

// The float solve is a consumer of the integer goals. Its output never
// decides admission, collision, release or an authoritative transform.
[[nodiscard]] bool SolveGripPose(const GripBinding& grip,
                                 Vec3i posture_offset,
                                 const RigGeometry& rig,
                                 const animation::BodyRoleMap& roles,
                                 const animation::Skeleton& skeleton,
                                 animation::Pose& pose,
                                 std::vector<animation::BodyChainResult>& results);

inline constexpr std::uint16_t kHandsSchema = 1;
inline constexpr std::uint16_t kHandsBytes = 28;
inline constexpr std::uint8_t kMaxChargeTicks = 18;

// V1 throw is a press. These module edges address that press or the grab.
// Core cancel remains the ledger's cancel of a still-queued press.
enum class HandVerb : std::uint8_t {
    Release = 1,
    CancelCharge,
    Drop
};

struct HandState {
    BodyKey object;
    std::uint32_t grab = 0; // the press that took it
    std::uint32_t charge = 0;
    std::uint32_t pending_drop = 0;
    std::uint8_t ticks = 0;
    std::uint16_t obstruction = 0;
    void AdvanceCharge();
    friend bool operator==(const HandState&, const HandState&) = default;
};

// Acknowledged releases belong to the grip even across an input epoch change.
void RecordGrabRelease(HandState& hands, std::span<const BodyEdge> released);

// The graph owns the passive clock and slice codec. The fixed-step adapter
// uses the same clock once, after resolving addressed edges with the ledger.
class BodyHands final : public Feature {
public:
    explicit BodyHands(std::uint16_t module)
        : module_(module) {}
    [[nodiscard]] FeatureDesc describe() const override;
    FeatureStatus validate(const ResolvedFeature&, const RigGeometry&) const override;
    FeatureStatus initialize(const SpawnView&, StateBuffer&) const override;
    FeatureStatus
    propose(const TickView&, const StateView&, QueryGate&, FeatureProposal&) const override;
    FeatureStatus
    settle(const ResultView&, const StateView&, StateBuffer&, EventBuffer&) const override;
    FeatureStatus encode(const StateView&, StateBuffer&) const override;
    FeatureStatus restore(const StateView&, StateBuffer&, std::uint16_t&) const override;

    [[nodiscard]] static const ResolvedFeature* Select(const BodyProfile& profile);
    [[nodiscard]] static bool
    Read(const BodyProfile& profile, const BodyState& state, HandState& out);
    [[nodiscard]] static bool
    Write(const BodyProfile& profile, const HandState& hands, BodyState& state);

private:
    std::uint16_t module_;
};

} // namespace luminumbra::body
