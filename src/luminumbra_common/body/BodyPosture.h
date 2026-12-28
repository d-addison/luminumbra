#pragma once

#include "body/BodyStep.h"

#include <optional>

namespace luminumbra::body {

enum class Stance : std::uint8_t {
    Stand,
    Crouch,
    Prone
};

// Phase runs continuously from stand (0) through crouch to prone. Reversing
// changes direction without snapping to either end of the current interval.
struct BodyPosture {
    std::uint8_t phase = 0;
    std::uint8_t goal = 0;
    std::int16_t trim_mm = 0;
    std::int16_t lean_quarters = 0; // quarter mm, avoids accumulating 62.5 mm rounding
    std::int16_t look_yaw = 0;
    std::int16_t look_pitch = 0;
    std::uint8_t recenter = 0;
    std::uint8_t blocked = 0;
    [[nodiscard]] std::int32_t lean_mm() const;
    [[nodiscard]] std::int32_t roll() const;
};

inline constexpr std::uint8_t kBlockedStance = 1;
inline constexpr std::uint8_t kBlockedTrim = 2;
inline constexpr std::uint8_t kBlockedLean = 4;

// The fixture declares matching, foot-anchored capsules in stance order.
// The three moving upper volumes follow the evaluated stance height. Carried
// volumes are expressed in the standing body frame and include roll clearance.
struct BipedStances {
    std::array<SweepShapeSet, 3> sets{};
    std::array<std::int32_t, 3> heights_mm{};
    SweepShapeSet upper;
    std::int32_t trim_limit_mm = 100;
    std::int32_t stride_um = 0; // absent gait leaves phase to the animation owner
    // Top speeds (mm/s) for walking, sprinting, crouching and crawling. Zero keeps the
    // preset's own, so only a body that was composed with its own speeds sets them.
    std::array<std::int32_t, 4> speeds_mm_s{};
};

struct PostureRequest {
    std::optional<Stance> target;
    bool lean_lock = false;
    std::span<const SweepShape> carried;
};

// The upper volumes follow the torso. The carried volumes after them may sit higher.
[[nodiscard]] Vec3i
TorsoOffset(const BipedStances& rig, const SweepShapeSet& shapes, std::size_t carried);

// Low stances tuck the grip up against the torso, clear of the supporting slope.
[[nodiscard]] Vec3i CarryOffset(std::span<const SweepShape> carried, Vec3i offset);

[[nodiscard]] SweepFault CompileStances(const RigGeometry& rig, BipedStances& out);
void AdvanceFreeLook(BodyPosture& pose, const TickInput& input, bool allowed);

[[nodiscard]] SweepFault AdvancePosture(const BipedStances& stances,
                                        std::array<int, 2> durations,
                                        const ResolvedTick& tick,
                                        const PostureRequest& request,
                                        BodyPosture& pose,
                                        BodyState& state,
                                        SweepShapeSet& shapes,
                                        const CandidateSet& candidates,
                                        WorkBudget& budget);
} // namespace luminumbra::body
