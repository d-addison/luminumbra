#pragma once

#include "luminumbra_common/materials/DecalStamps.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

namespace Rhi {
struct DecalBoxInstance;
}

// A decal volume in world space. `box_to_world` maps the unit cube [-0.5, 0.5]^3 to the oriented
// box; +Z is the projection axis and points out of the surface the stamp sits on.
struct DecalWorldInstance {
    std::uint64_t id = 0; // Stable tie-break for the per-frame cap; unique per frame.
    std::uint32_t stamp_index = 0;
    glm::mat4 box_to_world{1.0f};
    float weight = 1.0f;
};

// World transform of one placed stamp on a part. Pure; the part transform may carry uniform scale.
[[nodiscard]] glm::mat4 StampBoxToWorld(const Materials::PlacedStamp& placed,
                                        const glm::mat4& part_to_world);

// Appends stamps derived from role, seed, retained keys and story channels. `id_base`
// namespaces the instance ids so two parts never share an id.
void AppendPartDecals(std::vector<DecalWorldInstance>& out,
                      const Materials::DecalManifest& manifest,
                      std::string_view role,
                      std::uint64_t seed,
                      std::span<const std::string_view> active_states,
                      const glm::mat4& part_to_world,
                      std::uint64_t id_base,
                      Props::StoryState story = {});

// Bounding sphere of the box, for the per-frame cull.
[[nodiscard]] Materials::DecalCandidate DecalCandidateFor(const DecalWorldInstance& instance);

// Fills the GPU block for a view: matrices in view space, atlas rect, tint, fades.
[[nodiscard]] Rhi::DecalBoxInstance MakeDecalBoxInstance(const Materials::DecalManifest& manifest,
                                                         const DecalWorldInstance& instance,
                                                         const glm::mat4& view);

} // namespace Luminumbra::Rendering
