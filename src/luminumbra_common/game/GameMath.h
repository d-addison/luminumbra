#pragma once

// game.math: the ONE shared pure-float helper set for the game libraries.
//
// One definition of the [0,1] clamp, so the headers in game/ can share a translation
// unit without private copies colliding.
//
// DETERMINISM CONTRACT. float compares and returns only — no libm, no rng, no
// state. Bit-stable on every platform; safe for any sim-adjacent caller.

namespace luminumbra::game {

inline float Clamp01(float v) {
    if (v < 0.0f)
        return 0.0f;
    if (v > 1.0f)
        return 1.0f;
    return v;
}

} // namespace luminumbra::game
