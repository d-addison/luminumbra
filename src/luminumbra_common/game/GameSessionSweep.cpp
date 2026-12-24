#include "../world/GameSession.h"

#include "../body/BodyStep.h"
#include "../body/BodySweep.h"

#include <algorithm>

namespace Luminumbra::world {

std::optional<GameSession::BallSweep>
GameSession::SweepBall(const std::array<std::int64_t, 3>& from_mm,
                       const std::array<std::int32_t, 3>& delta_mm,
                       std::int64_t radius_mm) {
    constexpr std::int64_t kMarginMm = 50;
    body::PathBox box;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto to = from_mm[axis] + delta_mm[axis];
        box.min_mm[axis] = std::min(from_mm[axis], to) - radius_mm - kMarginMm;
        box.max_mm[axis] = std::max(from_mm[axis], to) + radius_mm + kMarginMm;
    }
    const Vec3 anchor(static_cast<float>(static_cast<double>(from_mm[0]) / 1000.0),
                      static_cast<float>(static_cast<double>(from_mm[1]) / 1000.0),
                      static_cast<float>(static_cast<double>(from_mm[2]) / 1000.0));
    body::CandidateSet scene;
    body::WorkBudget work;
    if (!SampleBodyScene(box, anchor, scene, work))
        return std::nullopt;
    body::SweepShapeSet ball;
    ball.count = 1;
    ball.shapes[0].radius = radius_mm;
    body::SweepMotion motion;
    motion.start.position_mm = from_mm;
    motion.delta_mm = delta_mm;
    body::CastResult cast;
    if (body::RelativeCast(ball, motion, scene.view(), work, cast) != body::SweepFault::None)
        return std::nullopt;
    BallSweep result;
    result.touched = cast.hit();
    for (std::size_t axis = 0; axis < 3; ++axis)
        result.position_mm[axis] =
            from_mm[axis] + (cast.hit() ? body::AtFraction(delta_mm[axis], cast.toi())
                                        : std::int64_t{delta_mm[axis]});
    if (cast.hit()) {
        result.terrain = cast.hits.front().priority == body::Obstruction::Terrain;
        result.up_q15 = cast.hits.front().normal[1];
    }
    return result;
}

} // namespace Luminumbra::world
