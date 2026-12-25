#pragma once

// Which clip a character shows for how its body moves, and how fast it plays. Pure: no files,
// no scene. The clip names are the ones a character model publishes.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Luminumbra::Client {

enum class Move : std::uint8_t {
    Idle,
    Walk,
    Run,
    Crouch,
    CrouchWalk,
    Crawl,
    Grip,
    WallPull,
    Count
};

inline constexpr std::array<std::string_view, static_cast<std::size_t>(Move::Count)> kMoveClips{
    "idle", "walk", "run", "crouch", "crouch_walk", "crawl", "grip", "wall_pull"};

[[nodiscard]] constexpr std::string_view ClipOf(Move move) {
    return kMoveClips[static_cast<std::size_t>(move)];
}

struct MoveInput {
    float speed = 0.0f; // metres per second along the ground
    bool crouched = false;
    bool lying = false; // prone, or swimming
    bool holding = false;
    bool wall_ahead = false;
};

// The ground speeds at which the feet of each locomotion clip do not slide, from the body's
// own gait speeds.
struct MoveSpeeds {
    float walk = 3.6f;
    float run = 6.0f;
    float crouch = 1.8f;
    float crawl = 0.9f;
};

// Below this a body is standing still.
inline constexpr float kStillSpeed = 0.15f;

[[nodiscard]] Move ChooseMove(const MoveInput& input, const MoveSpeeds& speeds);

// The nearest move whose clip `has`, going from `wanted` down to idle. Empty when even idle is
// missing. A model without a crouch clip walks as it stands, one without a crawl clip crouches.
template<typename Has>
[[nodiscard]] std::optional<Move> ResolveMove(Move wanted, const Has& has) {
    static constexpr std::array<std::array<Move, 4>, static_cast<std::size_t>(Move::Count)> kChain{{
        {Move::Idle, Move::Idle, Move::Idle, Move::Idle},
        {Move::Walk, Move::Idle, Move::Idle, Move::Idle},
        {Move::Run, Move::Walk, Move::Idle, Move::Idle},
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

// How fast the clip plays: 1 is as authored. Locomotion follows the ground speed.
[[nodiscard]] float ClipRate(Move move, float speed, const MoveSpeeds& speeds);

// Seconds a change of clip takes to blend.
inline constexpr float kBlendSeconds = 0.2f;

} // namespace Luminumbra::Client
