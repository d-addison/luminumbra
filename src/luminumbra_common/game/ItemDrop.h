#pragma once

namespace luminumbra::game {

/// Tracks whether the last seed-drop sample can arm a new press.
struct FarmDropSeedEdge {
    bool previous = false;
    bool eligible = false;

    /// Discard a release if ownership changed between frame samples.
    void Invalidate() {
        eligible = false;
    }
};

/// Sample every frame. Only an eligible release followed by an eligible press fires.
inline bool FarmDropSeedPressed(bool down, bool gameplay, bool allowed, FarmDropSeedEdge& edge) {
    const bool eligible = gameplay && allowed;
    const bool pressed = eligible && edge.eligible && down && !edge.previous;
    edge.previous = down;
    edge.eligible = eligible;
    return pressed;
}

} // namespace luminumbra::game
