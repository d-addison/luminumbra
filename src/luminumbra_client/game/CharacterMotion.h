#pragma once

// Which clip a character shows for how its body moves, and how fast it plays. Pure: no files,
// no scene. The clip names are the ones a character model publishes.

#include "luminumbra_common/body/BipedGaits.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Luminumbra::Client {

enum class Move : std::uint8_t {
    Idle,
    Walk,
    Jog, // optional: a pack may have no jog clip
    Run,
    Crouch,
    CrouchWalk,
    Crawl,
    Grip,
    WallPull,
    Count
};

inline constexpr std::array<std::string_view, static_cast<std::size_t>(Move::Count)> kMoveClips{
    "idle", "walk", "jog", "run", "crouch", "crouch_walk", "crawl", "grip", "wall_pull"};

[[nodiscard]] constexpr std::string_view ClipOf(Move move) {
    return kMoveClips[static_cast<std::size_t>(move)];
}

struct MoveInput {
    float speed = 0.0f; // metres per second along the ground
    bool crouched = false;
    bool lying = false; // prone, or swimming
    bool holding = false;
    bool wall_ahead = false;
    // The gait shown on the last frame of this body, for the hysteresis between gaits. Idle:
    // none (standing still, or the first frame).
    Move previous = Move::Idle;
};

// The ground speed in metres per second at which each locomotion clip was authored, so that the
// feet of the clip do not slide when it plays at ground speed / authored speed. A pack lists them
// (`clip_speeds_m_s`); 0 means the pack has no such clip. They are not the body's gait speeds: the
// walk clip is a slow walk, the body's 3.6 m/s is shown with the jog clip and 6 m/s with the run.
struct MoveSpeeds {
    float walk = 1.25f;
    float jog = 3.6f;
    float run = 6.0f;
    float crouch = static_cast<float>(luminumbra::body::kBalancedSpeedsMmS[2]) / 1000.0f;
    float crawl = static_cast<float>(luminumbra::body::kBalancedSpeedsMmS[3]) / 1000.0f;
};

// The speed a locomotion clip was authored at, 0 for any other move.
[[nodiscard]] float AuthoredSpeed(Move move, const MoveSpeeds& speeds);

// The walk clip is used below this, the jog above it (kept between the two authored speeds).
inline constexpr float kJogFromSpeed = 2.0f;
// A gait changes only when the speed is this far past the boundary, so that a speed that sits on
// a boundary does not flicker between two clips.
inline constexpr float kGaitBand = 0.15f;
// A body this slow and close to a wall pulls on it instead of walking.
inline constexpr float kWallPullBelowSpeed = 1.8f;
// The clip rate is held between these. The gaits are chosen so that movement from the slowest
// walk the body can show up to the top run stays inside; the limits only keep a broken speed from
// freezing or racing a clip.
inline constexpr float kMinClipRate = 0.1f;
inline constexpr float kMaxClipRate = 2.5f;

// Below this a body is standing still.
inline constexpr float kStillSpeed = 0.15f;

[[nodiscard]] constexpr bool CanPlantAction(float speed, bool lying, bool permitted) {
    return permitted && !lying && speed < kStillSpeed;
}

[[nodiscard]] constexpr bool IsStepCycle(Move move) {
    return move == Move::Walk || move == Move::Jog || move == Move::Run ||
           move == Move::CrouchWalk;
}

[[nodiscard]] Move ChooseMove(const MoveInput& input, const MoveSpeeds& speeds);

// The nearest move whose clip `has`, going from `wanted` down to idle. Empty when even idle is
// missing. A model without a crouch clip walks as it stands, one without a crawl clip crouches. A
// missing jog goes to the run, then the walk.
template<typename Has>
[[nodiscard]] std::optional<Move> ResolveMove(Move wanted, const Has& has) {
    static constexpr std::array<std::array<Move, 4>, static_cast<std::size_t>(Move::Count)> kChain{{
        {Move::Idle, Move::Idle, Move::Idle, Move::Idle},
        {Move::Walk, Move::Idle, Move::Idle, Move::Idle},
        {Move::Jog, Move::Run, Move::Walk, Move::Idle},
        {Move::Run, Move::Jog, Move::Walk, Move::Idle},
        {Move::Crouch, Move::Idle, Move::Idle, Move::Idle},
        {Move::CrouchWalk, Move::Walk, Move::Idle, Move::Idle},
        {Move::Crawl, Move::CrouchWalk, Move::Walk, Move::Idle},
        {Move::Grip, Move::Idle, Move::Idle, Move::Idle},
        {Move::WallPull, Move::Grip, Move::Idle, Move::Idle},
    }};
    for (const Move move : kChain[static_cast<std::size_t>(wanted)])
        if (has(move))
            return move;
    return std::nullopt;
}

// Whether the move is one of the three gaits (walk, jog, run), whose step phase carries over.
[[nodiscard]] constexpr bool IsGait(Move move) {
    return move == Move::Walk || move == Move::Jog || move == Move::Run;
}

// How fast the clip plays: 1 is as authored. Locomotion plays at ground speed divided by the
// speed the clip was authored at, so the feet stay put on the ground.
[[nodiscard]] float ClipRate(Move move, float speed, const MoveSpeeds& speeds);

// Seconds a change of clip takes to blend.
inline constexpr float kBlendSeconds = 0.2f;

} // namespace Luminumbra::Client
