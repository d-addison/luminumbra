#pragma once

// Which point light casts shadows this frame. One light at most: a campfire near the camera.

#include "RenderFrameTypes.h"
#include "ShadowAtlasBudget.h"

#include <array>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <span>

namespace Luminumbra::Rendering {

// The passes prepare shadow casters only this near to the camera, so the whole reach of a
// light that casts shadows has to lie inside.
inline constexpr float kLocalShadowRangeM = 40.0f;
inline constexpr std::uint32_t kLocalShadowSize = 512;

// Nothing nearer to the light than this casts a shadow.
inline constexpr float kLocalShadowNearM = 0.25f;

// One view along each axis: +X, -X, +Y, -Y, +Z, -Z. Together they cover every direction. The
// lighting shader picks the view of a surface by the largest axis of its offset from the light.
[[nodiscard]] std::array<glm::mat4, 6> LocalShadowFaces(const glm::vec3& light, float radius);

class LocalShadowChooser {
public:
    // The nearest eligible fire, or -1. Keep the current choice at similar distances
    // so that two fires do not take turns.
    [[nodiscard]] int
    Choose(std::span<const PointLight> lights, const glm::vec3& camera, const glm::vec3& forward);
    void Reset() {
        m_selector.reset_history();
    }

private:
    ShadowAtlasSelector m_selector{{.atlas_width = 3 * kLocalShadowSize,
                                    .atlas_height = 2 * kLocalShadowSize,
                                    .max_shadowed_lights = 1,
                                    .min_tile_size = kLocalShadowSize,
                                    .max_tile_size = kLocalShadowSize,
                                    .prefer_nearest = true}};
};

} // namespace Luminumbra::Rendering
