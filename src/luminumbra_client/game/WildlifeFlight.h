#pragma once

// Which clip a flyer plays while it takes off, flies, circles, lands and folds its wings.
// It reads the flight mode the simulation has and keeps only its own playback time, so the
// drawn animal can never change a position, a save or a world hash.

#include "app/GaitRig.h"
#include "luminumbra_common/components/CreatureComponents.h"

#include <cstdint>

namespace Luminumbra::Client {

enum class FlightClip : std::uint8_t {
    None,
    Fold,
    Unfold,
    TakeOff,
    Fly,
    Glide,
    Land
};

// `None` plays the ground clips (idle and walk).
struct FlightPlayback {
    FlightClip clip = FlightClip::None;
    float time = 0.0f; // seconds into the clip
    bool seen = false; // a mode has been fed in
    Components::CreatureFlightMode mode = Components::CreatureFlightMode::Grounded;
};

// The clip of `clips` that `which` names. Null for None.
const luminumbra::animation::AnimationClip* FlightClipOf(const FlightClips& clips,
                                                         FlightClip which);

// Moves the playback on by `dt` seconds while the simulation has the animal in `mode`.
//
//   Grounded  the ground clips; the wings close (fold) when it has just landed
//   TakingOff the wings open (unfold), then the take-off clip, held at its last frame
//   Flying    fly, looping
//   Circling  glide, looping
//   Landing   land, held at its last frame
//
// A clip the species lacks falls back to its neighbour: unfold to take-off, take-off to fly,
// glide to fly, land to glide, and fold to the ground clips. A species with no flight clips at all
// stays on the ground clips, so the shared model is drawn as it always was. The first mode seen
// starts its steady clip, with no transition played for something that happened before.
void StepFlight(FlightPlayback& playback,
                const FlightClips& clips,
                Components::CreatureFlightMode mode,
                float dt);

} // namespace Luminumbra::Client
