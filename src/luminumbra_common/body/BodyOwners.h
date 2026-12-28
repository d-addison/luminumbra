#pragma once

// Changes to a running group of bodies between two ticks. Every host of a joined session
// applies the same change, so nothing here depends on storage order, clocks or a renderer.

#include "body/BodyContinuation.h"

#include <cstdint>
#include <string>
#include <vector>

namespace luminumbra::body {

struct BodyOwnerChange {
    struct Added {
        BodyKey key;
        glm::vec3 anchor{0.0f}; // standing eye height, as AdmitSpawn expects it
        std::uint32_t session_epoch = 1;
    };
    struct InputReset {
        BodyKey key;
        // 0 keeps the session epoch and starts the next control epoch.
        std::uint32_t session_epoch = 0;
    };
    std::vector<BodyKey> removed;
    std::vector<InputReset> resets;
    std::vector<Added> added;
    // Every body after the change. This is the avatar order of the new plan.
    std::vector<BodyKey> order;
};

// Forgets all buffered and held input of one body, so that it stands still and refuses every
// command that was sealed before. What it holds stays in its hands, as if held since before the
// first press of the new epoch. Charging ends and an acknowledged drop survives. False when the
// epoch would not advance or the hands are unreadable.
[[nodiscard]] bool
ResetBodyInput(BodyEntry& entry, const BodyProfile& profile, std::uint32_t session_epoch);

// Removes `key` and every reference to it from the group. Shared items that it held come back
// in `dropped` at their last held place. False when the body is unknown or a state is
// unreadable. Work on copies: a refusal can leave the arguments partly changed.
[[nodiscard]] bool RemoveBodyOwner(const BodyProfile& profile,
                                   const BodyKey& key,
                                   BodyRegistry& roster,
                                   std::vector<HeldContinuation>& custody,
                                   std::vector<Luminumbra::world::GroundObject>& dropped);

} // namespace luminumbra::body
