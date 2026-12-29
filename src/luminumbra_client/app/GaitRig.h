#pragma once

#include "luminumbra_common/animation/AnimationRuntime.h"

namespace Luminumbra::Client {

// A skeleton with the clips to stand and to walk. Whatever it animates keeps a
// pointer to it, so it must outlive them.
struct GaitRig {
    luminumbra::animation::Skeleton skeleton;
    luminumbra::animation::AnimationClip idle;
    luminumbra::animation::AnimationClip walk;
};

} // namespace Luminumbra::Client
