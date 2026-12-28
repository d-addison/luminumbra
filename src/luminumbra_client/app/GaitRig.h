#pragma once

#include "luminumbra_common/animation/AnimationRuntime.h"

namespace Luminumbra::Client {

// The clips of a species that leaves the ground. Each is optional: a clip with no duration is
// absent, and the flight playback falls back to a neighbour (see game/WildlifeFlight.h).
struct FlightClips {
    luminumbra::animation::AnimationClip fold;     // wings close after landing
    luminumbra::animation::AnimationClip unfold;   // wings open before take-off
    luminumbra::animation::AnimationClip take_off; // the climb away
    luminumbra::animation::AnimationClip fly;      // flapping, loops
    luminumbra::animation::AnimationClip glide;    // wings held out, loops
    luminumbra::animation::AnimationClip land;     // the descent and touch down

    bool any() const {
        return fold.duration > 0.0f || unfold.duration > 0.0f || take_off.duration > 0.0f ||
               fly.duration > 0.0f || glide.duration > 0.0f || land.duration > 0.0f;
    }
};

// A skeleton with the clips to stand and to walk, and those to fly when the species has them.
// Whatever it animates keeps a pointer to it, so it must outlive them.
struct GaitRig {
    luminumbra::animation::Skeleton skeleton;
    luminumbra::animation::AnimationClip idle;
    luminumbra::animation::AnimationClip walk;
    FlightClips flight;
};

} // namespace Luminumbra::Client
