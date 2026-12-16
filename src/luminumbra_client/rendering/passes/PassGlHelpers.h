#pragma once

#include "../ShadowMap.h"
#include "../rhi/DebugGroups.h"
#include "../rhi/gl/LegacyLabels.h"

#include <array>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/glm.hpp>

namespace Luminumbra::Rendering::PassGl {

// Keep the pass call sites and scope names stable during the command migration.
using Rhi::debug_group_depth;
using Rhi::group_timing;
using Rhi::pop_debug_group;
using Rhi::push_debug_group;
using Rhi::ScopedDebugGroup;
using Rhi::ScopedDebugMarker;
using Rhi::Gl::label_gl_object;

enum class ClipDepth {
    ReversedZeroToOne,
    NegativeOneToOne
};

inline void ExtractFrustumPlanes(const glm::mat4& m,
                                 glm::vec4 planes[6],
                                 ClipDepth depth = ClipDepth::ReversedZeroToOne) {
    planes[0] =
        glm::vec4(m[0][3] + m[0][0], m[1][3] + m[1][0], m[2][3] + m[2][0], m[3][3] + m[3][0]);
    planes[1] =
        glm::vec4(m[0][3] - m[0][0], m[1][3] - m[1][0], m[2][3] - m[2][0], m[3][3] - m[3][0]);
    planes[2] =
        glm::vec4(m[0][3] + m[0][1], m[1][3] + m[1][1], m[2][3] + m[2][1], m[3][3] + m[3][1]);
    planes[3] =
        glm::vec4(m[0][3] - m[0][1], m[1][3] - m[1][1], m[2][3] - m[2][1], m[3][3] - m[3][1]);
    planes[4] =
        glm::vec4(m[0][3] + m[0][2], m[1][3] + m[1][2], m[2][3] + m[2][2], m[3][3] + m[3][2]);
    planes[5] =
        glm::vec4(m[0][3] - m[0][2], m[1][3] - m[1][2], m[2][3] - m[2][2], m[3][3] - m[3][2]);
    if (depth == ClipDepth::ReversedZeroToOne) {
        // 0 <= clip.z <= clip.w: near is row 3 - row 2; far is row 2.
        planes[4] = planes[5];
        planes[5] = glm::vec4(m[0][2], m[1][2], m[2][2], m[3][2]);
    }
    for (int i = 0; i < 6; ++i) {
        float inv_len = 1.0f / glm::length(glm::vec3(planes[i]));
        planes[i] *= inv_len;
    }
}

// World-space corners of one shadow cascade's frustum. Under reversed-Z the near
// plane is clip z = 1 and the far plane is clip z = 0, so the NDC z endpoints are
// 1 and 0 rather than the conventional -1 and 1. Shared by the production cascade
// builder and its regression so the endpoints cannot drift apart.
inline std::array<glm::vec4, 8> cascade_frustum_corners_world(const glm::mat4& projection,
                                                              const glm::mat4& view) {
    const glm::mat4 inverse_view_projection = glm::inverse(projection * view);
    std::array<glm::vec4, 8> corners{};
    std::size_t index = 0;
    for (int x = 0; x < 2; ++x)
        for (int y = 0; y < 2; ++y)
            for (int z = 0; z < 2; ++z) {
                const glm::vec4 point =
                    inverse_view_projection * glm::vec4(2.0f * static_cast<float>(x) - 1.0f,
                                                        2.0f * static_cast<float>(y) - 1.0f,
                                                        1.0f - static_cast<float>(z),
                                                        1.0f);
                corners[index++] = point / point.w;
            }
    return corners;
}

// Bounds are signed light-view coordinates. GLM's right-handed orthographic
// projection takes distances along -Z, so the closest plane is -maximum.z.
inline glm::mat4 shadow_projection_from_bounds(const glm::vec3& minimum, const glm::vec3& maximum) {
    return glm::orthoRH_NO(minimum.x, maximum.x, minimum.y, maximum.y, -maximum.z, -minimum.z);
}

inline void set_default_shadow_cascade_splits(ShadowMap& shadow_map) {
    shadow_map.cascade_splits.resize(ShadowMap::CASCADE_COUNT + 1);
    shadow_map.cascade_splits[0] = 0.1f;
    shadow_map.cascade_splits[1] = 15.0f;
    shadow_map.cascade_splits[2] = 40.0f;
    shadow_map.cascade_splits[3] = 100.0f;
    shadow_map.cascade_splits[4] = 250.0f;
}

inline bool has_valid_shadow_cascade_splits(const ShadowMap& shadow_map) {
    return shadow_map.cascade_splits.size() >= ShadowMap::CASCADE_COUNT + 1;
}

} // namespace Luminumbra::Rendering::PassGl
