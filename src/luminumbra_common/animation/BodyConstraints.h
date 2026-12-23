#pragma once

// Plant and reach constraints for the ordered body pose (BodyPose.h).
//
// Constraints run after the pose layers and before globals and the skin palette:
//
// * Analytic two-link IK bends the middle joint toward the mapped pole and clamps an
//   unreachable goal explicitly. Longer chains use a fixed number of reaching passes and report
//   a clamp when the goal stays farther than kBodyReachTolerance.
// * A shared integer gait phase advances from resolved support-relative travel divided by the
//   stride. A support effector is frozen in support-local space from touchdown to lift-off, the
//   pelvis drops within a clearance bound when a planted foot would overreach, and one contact
//   event is admitted per foot and cycle.
// * With a clip, the clip's stride is warped toward the rig stride by at most 0.8 to 1.2 and the
//   remaining reach is filled by the constraints.
//
// Goals solve in a pinned order (supports, seats, grips, eyes; then by joint), independent of
// the order the caller stores them. Work limits follow the body controller count budgets: eight
// IK chains with four passes each per detailed rig. Excess declarations are refused, never
// skipped. Neutral engine code: no client, renderer or gameplay header is included.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "AnimationRuntime.h"
#include "BodyPose.h"

namespace luminumbra::body {
struct RigGeometry;
} // namespace luminumbra::body

namespace luminumbra::animation {

inline constexpr size_t kMaxBodyIkChains = 8;
inline constexpr uint32_t kMaxBodyIkPasses = 4;
inline constexpr float kBodyReachTolerance = 0.02f; // metres
inline constexpr float kBodyStrideWarpMin = 0.8f;
inline constexpr float kBodyStrideWarpMax = 1.2f;
inline constexpr int64_t kBodyGaitCycle = 1'000'000; // phase units per gait cycle

// Solve order, lowest first.
enum class BodyConstraintKind : uint8_t {
    Support, // a foot or paw, planted or in swing
    Seat,
    Grip,
    Eye
};

struct BodyChainGoal {
    BodyConstraintKind kind = BodyConstraintKind::Grip;
    std::vector<int32_t> joints; // root to effector, each a strict ancestor of the next, >= 3
    BodyVec3 goal{};             // model-space effector position
    BodyVec3 pole{};             // model-space bend direction
    uint32_t passes = kMaxBodyIkPasses; // chains longer than two links
};

struct BodyChainResult {
    bool clamped = false;  // the goal is out of reach, or still farther than the tolerance
    float residual = 0.0f; // effector to goal distance after the solve
    uint32_t passes = 0;
};

struct BodyConstraintCounts {
    uint64_t attempted = 0;
    uint64_t accepted = 0;
    uint64_t rejected = 0;
    uint64_t clamped = 0;
    uint64_t peak = 0;
};

// Solve every goal in the pinned order. results (optional) follows the caller's order. Refuses,
// leaving pose untouched, more than kMaxBodyIkChains goals, more than kMaxBodyIkPasses passes, a
// chain shorter than three joints, a joint list that is not an ancestor chain, two goals on one
// effector, a degenerate pole and any non-finite input.
bool ApplyBodyConstraints(const Skeleton& skeleton,
                          std::span<const BodyChainGoal> goals,
                          Pose& pose,
                          std::vector<BodyChainResult>* results = nullptr,
                          BodyConstraintCounts* counts = nullptr,
                          std::string* error = nullptr);

// Admits one contact per foot and cycle. A repeated or older cycle is refused.
class BodyContactLedger {
public:
    void Reset(size_t feet);
    bool Admit(size_t foot, int64_t cycle);
    uint64_t Attempted() const {
        return m_attempted;
    }
    uint64_t Accepted() const {
        return m_accepted;
    }
    uint64_t Rejected() const {
        return m_attempted - m_accepted;
    }

private:
    std::vector<int64_t> m_last;
    std::vector<uint8_t> m_seen;
    uint64_t m_attempted = 0;
    uint64_t m_accepted = 0;
};

struct BodyGaitFoot {
    std::vector<int32_t> joints; // support chain, root to effector
    int64_t phase = 0;           // start of stance in [0, kBodyGaitCycle)
    int64_t stance = 0;          // stance length in (0, kBodyGaitCycle)
    BodyVec3 pole{0.0f, 0.0f, 1.0f};
    BodyVec3 rest{};          // model-space sole point under the effector at bind
    float effectorHeight = 0; // effector height above the sole at bind
};

struct BodyGaitConfig {
    int64_t strideUm = 0;     // rig stride per cycle, micrometres
    int64_t clipStrideUm = 0; // stride the base clip was authored with, or 0 without a clip
    float liftHeight = 0.08f; // swing apex above the support plane
    float maxPelvisDrop = 0.05f;
    int32_t pelvis = -1; // joint lowered when a planted foot would overreach, or -1
    std::vector<BodyGaitFoot> feet;
};

// Build a gait from a compiled rig: the support chains, phase offsets and stance intervals of
// gait group `group`, the chain poles and the bind sole points of the effectors.
bool BuildBodyGaitConfig(const body::RigGeometry& geometry,
                         const BodyRoleMap& roles,
                         const Skeleton& skeleton,
                         size_t group,
                         BodyGaitConfig& out,
                         std::string* error = nullptr);

// Clip stride warp toward the rig stride, clamped to [0.8, 1.2].
float BodyStrideWarp(int64_t clipStrideUm, int64_t strideUm, bool* clamped = nullptr);

struct BodyFrame {
    BodyVec3 position{};
    BodyQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
};

// One pose sample: where the body root and its support are in the world. The support plane is
// the support frame's local y = 0.
struct BodyGaitSample {
    BodyFrame body;
    BodyFrame support;
};

struct BodyContactEvent {
    uint16_t foot = 0;
    int64_t cycle = 0;
    BodyVec3 position{}; // support-local sole point
};

struct BodyGaitReport {
    int64_t phase = 0;    // absolute gait phase, kBodyGaitCycle per cycle
    int64_t strideUm = 0; // effective stride after warp
    float warp = 1.0f;
    bool warpClamped = false;
    float pelvisDrop = 0.0f;
    std::vector<uint8_t> planted; // per foot
    std::vector<BodyContactEvent> contacts;
    std::vector<BodyChainResult> chains; // per foot
};

class BodyGait {
public:
    // Validates the config and plants the stance feet of the starting phase. Body-local +z is
    // forward and support-local +y is the support plane normal.
    bool
    Reset(const BodyGaitConfig& config, const BodyGaitSample& sample, std::string* error = nullptr);

    // Advance from support-relative travel since the last sample, update plants, drop the pelvis
    // within its bound and solve the support chains on pose (the layered base). A planted foot
    // offers a contact every sample and the ledger admits one per foot and cycle. Refuses, leaving
    // pose and state untouched, before Reset or on a skeleton or pose that does not fit the config.
    bool Evaluate(const Skeleton& skeleton,
                  const BodyGaitSample& sample,
                  Pose& pose,
                  BodyGaitReport& report,
                  std::string* error = nullptr);

    int64_t Phase() const {
        return m_phase;
    }
    const BodyContactLedger& Contacts() const {
        return m_ledger;
    }

private:
    struct FootState {
        bool planted = false;
        int64_t cycle = 0;
        BodyVec3 plant{}; // support-local sole point while planted
        BodyVec3 lift{};  // support-local sole point at lift-off
    };

    BodyVec3 Landing(size_t foot, const BodyGaitSample& sample, int64_t sinceTouchdown) const;

    BodyGaitConfig m_config;
    bool m_ready = false;
    int64_t m_phase = 0;
    int64_t m_remainder = 0;
    int64_t m_stride = 0;
    float m_warp = 1.0f;
    bool m_warpClamped = false;
    BodyVec3 m_lastLocal{};
    std::vector<FootState> m_feet;
    BodyContactLedger m_ledger;
};

} // namespace luminumbra::animation
