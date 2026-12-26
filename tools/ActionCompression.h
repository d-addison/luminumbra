#pragma once

#include "luminumbra_common/animation/ActionSet.h"

namespace Luminumbra::Authoring {

// Compare the imported channels to a candidate or a LANM readback in metres, using
// the actual sampler, hierarchy and sockets. Includes every joint, even unbound fingers.
bool ActionAccuracy(const luminumbra::animation::Skeleton& skeleton,
                    const luminumbra::animation::ActionClip& source,
                    const luminumbra::animation::AnimationClip& decoded,
                    float modelScale = luminumbra::animation::kMaxActionModelScale,
                    std::span<const luminumbra::animation::AnimationClip> movements = {});

void ReduceActionKeys(const luminumbra::animation::Skeleton& skeleton,
                      const luminumbra::animation::ActionSet& set,
                      const std::string& name,
                      luminumbra::animation::AnimClipAsset& asset,
                      std::span<const luminumbra::animation::AnimationClip> movements = {});

} // namespace Luminumbra::Authoring
