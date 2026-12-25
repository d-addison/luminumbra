#include "game/CharacterMotion.h"

#include <algorithm>

namespace Luminumbra::Client {

Move ChooseMove(const MoveInput& input, const MoveSpeeds& speeds) {
    const bool still = input.speed < kStillSpeed;
    if (input.lying)
        return Move::Crawl;
    if (input.crouched)
        return still ? Move::Crouch : Move::CrouchWalk;
    if (input.wall_ahead && input.speed < 0.5f * speeds.walk)
        return Move::WallPull;
    if (still)
        return input.holding ? Move::Grip : Move::Idle;
    return input.speed > 0.5f * (speeds.walk + speeds.run) ? Move::Run : Move::Walk;
}

float ClipRate(Move move, float speed, const MoveSpeeds& speeds) {
    const auto follow = [&](float reference) {
        return reference > 0.0f ? std::clamp(speed / reference, 0.4f, 2.0f) : 1.0f;
    };
    switch (move) {
        case Move::Walk:
            return follow(speeds.walk);
        case Move::Run:
            return follow(speeds.run);
        case Move::CrouchWalk:
            return follow(speeds.crouch);
        case Move::Crawl:
            // Lying still holds the pose.
            return speed < kStillSpeed || speeds.crawl <= 0.0f
                       ? 0.0f
                       : std::clamp(speed / speeds.crawl, 0.4f, 2.0f);
        default:
            return 1.0f;
    }
}

} // namespace Luminumbra::Client
