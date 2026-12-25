#include "game/CharacterMotion.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace Luminumbra::Client {

namespace {

constexpr std::array<Move, 3> kGaits{Move::Walk, Move::Jog, Move::Run};

// The speed above which `upper` is shown instead of `lower`, two gaits the pack has.
float Boundary(Move lower, Move upper, const MoveSpeeds& speeds) {
    const float low = AuthoredSpeed(lower, speeds);
    const float high = AuthoredSpeed(upper, speeds);
    if (lower == Move::Walk && upper == Move::Jog)
        return std::clamp(kJogFromSpeed, low, high);
    if (lower == Move::Jog && upper == Move::Run)
        return 0.5f * (low + high); // halfway between the jog and the run
    // No jog: the walk until the run needs the smaller change of rate (equal ratios).
    return std::sqrt(low * high);
}

// The gait for a ground speed among the clips the pack has (authored speed above zero), with a
// band around each boundary that the speed must leave before the gait changes.
Move ChooseGait(float speed, Move previous, const MoveSpeeds& speeds) {
    std::array<Move, 3> have{};
    std::size_t count = 0;
    for (const Move gait : kGaits)
        if (AuthoredSpeed(gait, speeds) > 0.0f)
            have[count++] = gait;
    if (!count)
        return Move::Walk;
    std::size_t at = 0;
    bool known = false;
    for (std::size_t i = 0; i < count; ++i)
        if (have[i] == previous) {
            at = i;
            known = true;
        }
    const float band = known ? kGaitBand : 0.0f;
    if (!known)
        while (at + 1 < count && speed > Boundary(have[at], have[at + 1], speeds))
            ++at;
    while (at + 1 < count && speed > Boundary(have[at], have[at + 1], speeds) + band)
        ++at;
    while (at > 0 && speed < Boundary(have[at - 1], have[at], speeds) - band)
        --at;
    return have[at];
}

} // namespace

float AuthoredSpeed(Move move, const MoveSpeeds& speeds) {
    switch (move) {
        case Move::Walk:
            return speeds.walk;
        case Move::Jog:
            return speeds.jog;
        case Move::Run:
            return speeds.run;
        case Move::CrouchWalk:
            return speeds.crouch;
        case Move::Crawl:
            return speeds.crawl;
        default:
            return 0.0f;
    }
}

Move ChooseMove(const MoveInput& input, const MoveSpeeds& speeds) {
    const bool still = input.speed < kStillSpeed;
    if (input.lying)
        return Move::Crawl;
    if (input.crouched)
        return still ? Move::Crouch : Move::CrouchWalk;
    if (input.wall_ahead && input.speed < kWallPullBelowSpeed)
        return Move::WallPull;
    if (still)
        return input.holding ? Move::Grip : Move::Idle;
    return ChooseGait(input.speed, input.previous, speeds);
}

float ClipRate(Move move, float speed, const MoveSpeeds& speeds) {
    const float authored = AuthoredSpeed(move, speeds);
    if (authored <= 0.0f || !std::isfinite(speed))
        return 1.0f;
    // Lying still holds the pose.
    if (move == Move::Crawl && speed < kStillSpeed)
        return 0.0f;
    return std::clamp(speed / authored, kMinClipRate, kMaxClipRate);
}

} // namespace Luminumbra::Client
