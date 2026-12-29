#pragma once

#include "RenderResourceHandles.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <luminumbra/rendering/PropVariation.h>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;
namespace Rhi {
struct ImpostorImages {
    TextureHandle albedo, normal;
    void retire(RenderResourceRegistry& resources);
};
} // namespace Rhi

// Dense stands may exceed a single upload. Keep the three streams in
// lockstep with the allocation and split larger groups without truncation.
inline constexpr std::size_t kStaticInstanceCapacity = 131072;
inline constexpr std::size_t StaticInstanceBatchCapacity(bool moving) {
    return moving ? kStaticInstanceCapacity / 2 : kStaticInstanceCapacity;
}

// Divisor-one attributes 7, 9, 10 and 11 share one stream and base-instance offset.
struct StaticInstanceSurface {
    glm::vec3 tint{1};
    PropVariation variation{};
    Props::StoryState story{};
};
static_assert(sizeof(StaticInstanceSurface) == 32 &&
              offsetof(StaticInstanceSurface, variation) == 12 &&
              offsetof(StaticInstanceSurface, story) == 24 &&
              offsetof(Props::StoryState, flood_line) == 3 &&
              offsetof(Props::StoryState, damage) == 4 &&
              offsetof(Props::StoryState, reserved) == 6);

// The saved story keeps its padding zero. Only this GPU copy carries live fire
// there: char in the first byte, ember glow in the second.
inline void PackPropFire(StaticInstanceSurface& surface, float char_fraction, float ember_glow) {
    const std::array bytes{Props::StoryState::Quantize(char_fraction),
                           Props::StoryState::Quantize(ember_glow)};
    surface.story.reserved = std::bit_cast<std::uint16_t>(bytes);
}

struct ImpostorInstance {
    glm::mat4 model;
    glm::vec4 tint;
};
static_assert(sizeof(ImpostorInstance) == 80 && offsetof(ImpostorInstance, tint) == 64);

// Existing batches begin before traversal; batches inserted during traversal
// must also begin before selecting an ID or appending either instance stream.
template<class Batches>
auto& BeginStaticPropBatch(Batches& batches, std::uint64_t key) {
    auto [entry, inserted] = batches.try_emplace(key);
    if (inserted)
        entry->second.selection.Begin();
    return entry->second;
}

// Model matrices are translation * rotation * scale (no shear). Column lengths
// include reflected axes, so negative scales cannot shrink the culling radius.
inline float InstanceAxisScale(const glm::mat4& model) {
    return std::max({glm::length(glm::vec3(model[0])),
                     glm::length(glm::vec3(model[1])),
                     glm::length(glm::vec3(model[2]))});
}

inline glm::vec4
TransformInstanceSphere(const glm::mat4& model, const glm::vec4& sphere, float padding) {
    return glm::vec4(glm::vec3(model * glm::vec4(glm::vec3(sphere), 1.0f)),
                     sphere.w * InstanceAxisScale(model) * padding);
}

inline bool InstanceSphereCulled(const glm::vec4& sphere, const glm::vec4 (&planes)[6]) {
    for (const auto& plane : planes) {
        if (glm::dot(glm::vec4(glm::vec3(sphere), 1.0f), plane) < -sphere.w)
            return true;
    }
    return false;
}

} // namespace Luminumbra::Rendering
