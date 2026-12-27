#pragma once

namespace Luminumbra::Client::KeyMode {
// Modes in which a binding can claim a press. A shared plant key yields to an
// interaction prompt. Jump and stance keys double as vertical motion controls.
inline constexpr unsigned Ground = 1u << 0;
inline constexpr unsigned GroundPrompt = 1u << 1;
inline constexpr unsigned Vertical = 1u << 2; // climbing or flying
inline constexpr unsigned VerticalPrompt = 1u << 3;
inline constexpr unsigned Camera = 1u << 4;
inline constexpr unsigned PauseMenu = 1u << 5;
inline constexpr unsigned PackMenu = 1u << 6;
inline constexpr unsigned Swim = 1u << 7;
inline constexpr unsigned SwimPrompt = 1u << 8;

inline constexpr unsigned OnFoot = Ground | GroundPrompt;
inline constexpr unsigned ClimbOrFly = Vertical | VerticalPrompt;
inline constexpr unsigned Swimming = Swim | SwimPrompt;
inline constexpr unsigned Play = OnFoot | ClimbOrFly | Swimming;
inline constexpr unsigned PlayAndCamera = Play | Camera;
inline constexpr unsigned NoPrompt = Ground | Vertical | Swim;
inline constexpr unsigned Prompt = GroundPrompt | VerticalPrompt | SwimPrompt;
} // namespace Luminumbra::Client::KeyMode
