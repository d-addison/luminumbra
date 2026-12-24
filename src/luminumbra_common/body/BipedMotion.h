#pragma once

#include "body/BodyPosture.h"
#include "body/BodyResources.h"

namespace luminumbra::body {

// Select one versioned motion feature on the compiled profile. Absent stamina
// and injury features are neutral. No default host installs these hooks.
enum class BipedPreset : std::uint8_t {
    Balanced,
    Agile,
    Milsim
};

struct BipedTuning {
    std::array<int, 4> speeds; // walk, sprint, crouch, prone (mm/s)
    // Full gait cycle (two steps) at each of those speeds, relative to the rig's
    // stride. It shortens towards kSlowStridePpm as the body slows.
    std::array<int, 4> strides_ppm;
    int acceleration;
    int braking;
    std::array<int, 2> yaw_degrees;
    std::array<int, 2> stance_ticks;
};

[[nodiscard]] const BipedTuning& Tuning(BipedPreset preset);
[[nodiscard]] std::optional<BipedPreset> MotionPreset(const BodyProfile& profile);

struct VelocitySegment {
    std::array<std::int32_t, 2> start{};
    std::array<std::int32_t, 2> target{};
    std::array<std::int32_t, 2> last{};
    std::int32_t last_speed = 0;
    std::uint8_t elapsed = 0;
    std::uint8_t duration = 0;
    std::uint8_t braking = 0;
};

struct BipedMemory {
    VelocitySegment segment;
    std::int16_t yaw_rate = 0;
    std::int16_t aim_offset = 0;
    std::uint8_t turning = 0;
    BodyResources clocks;
    BodyPosture pose;
};

inline constexpr std::uint16_t kBipedSchema = 1;
inline constexpr std::uint16_t kBipedBytes = 52;

// Read the motion feature's little-endian ModuleSlice, also after DecodeState.
[[nodiscard]] bool ReadBiped(const BodyProfile& profile, const BodyState& state, BipedMemory& out);

// For a composed step to commit a cleared action stance to the same scratch slice.
[[nodiscard]] bool
WriteBiped(const BodyProfile& profile, const BipedMemory& memory, BodyState& state);

struct BipedInput {
    BodyLoad load;
    PostureRequest posture;
    std::int32_t turn_cap = kLookDeltaMax; // lowest active action/handling constraint
};

// Immutable per-body Read data, valid for the duration of StepBodies.
struct BipedModules {
    const BodyProfile& profile;
    const BipedStances& stances;
    BipedInput input{};

    [[nodiscard]] SweepFault
    Decide(const DecideInput& in, BodyState& proposed, Decision& out) const;
    [[nodiscard]] SweepFault Posture(const DecideInput& in,
                                     BodyState& proposed,
                                     SweepShapeSet& shapes,
                                     const CandidateSet& candidates,
                                     WorkBudget& budget) const;
};

} // namespace luminumbra::body
