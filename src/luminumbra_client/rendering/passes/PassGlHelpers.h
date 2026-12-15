#pragma once

// Shared inline GL helpers for the extracted render pass classes.
// These mirror the anonymous-namespace helpers in RenderPipeline.cpp, which
// keeps its own copies for the resources it still owns; the duplication is
// intentional so the extraction stays a mechanical move with zero behavior
// change.

#include <array>
#include <cstdint>
#include <glad/glad.h>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/glm.hpp>
#include <string>
#include <string_view>

// only ShadowMap is needed here (cascade-split helpers), so
// include the extracted header instead of the RenderPipeline god-object — this
// decouples every pass that includes PassGlHelpers from the pipeline.
#include "../ShadowMap.h"

namespace Luminumbra::Rendering::PassGl {

inline bool is_valid_gl_object_name(GLenum identifier, GLuint name) {
    switch (identifier) {
        case GL_BUFFER:
            return glIsBuffer(name) == GL_TRUE;
        case GL_FRAMEBUFFER:
            return glIsFramebuffer(name) == GL_TRUE;
        case GL_PROGRAM:
            return glIsProgram(name) == GL_TRUE;
        case GL_QUERY:
            return glIsQuery(name) == GL_TRUE;
        case GL_RENDERBUFFER:
            return glIsRenderbuffer(name) == GL_TRUE;
        case GL_TEXTURE:
            return glIsTexture(name) == GL_TRUE;
        case GL_VERTEX_ARRAY:
            return glIsVertexArray(name) == GL_TRUE;
        default:
            return true;
    }
}

inline void label_gl_object(GLenum identifier, GLuint name, const std::string& label) {
    if (name == 0) {
        return;
    }
#ifdef GL_VERSION_4_3
    if (glObjectLabel && is_valid_gl_object_name(identifier, name)) {
        glObjectLabel(identifier, name, -1, label.c_str());
    }
#else
    (void)identifier;
    (void)label;
#endif
}

// --- Nsight / RenderDoc debug-group markers -----------------
// KHR_debug command-stream groups so GPU-capture tools show named per-pass spans.
// Guarded on GL 4.3 + a non-null entry point (same discipline as label_gl_object);
// no-ops on contexts that lack KHR_debug, so they never affect rendered pixels.
// A shared depth counter lets a frame-end assert catch mismatched push/pop nesting
// (which would garble a capture even though it is invisible to a pixel diff).
inline int& debug_group_depth() {
    static int depth = 0; // one shared instance across TUs (inline fn local static)
    return depth;
}

inline void push_debug_group(const char* label) {
#ifdef GL_VERSION_4_3
    if (glPushDebugGroup && glPopDebugGroup) {
        glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0u, -1, label);
        ++debug_group_depth();
    }
#else
    (void)label;
#endif
}

inline void pop_debug_group() {
#ifdef GL_VERSION_4_3
    if (glPopDebugGroup && debug_group_depth() > 0) {
        glPopDebugGroup();
        --debug_group_depth();
    }
#endif
}

// Capture-only scopes for calls outside the frame graph and substeps of
// already timed passes. These must not issue a second set of timestamp queries.
struct ScopedDebugMarker {
    explicit ScopedDebugMarker(const char* label) {
        push_debug_group(label);
    }
    ~ScopedDebugMarker() {
        pop_debug_group();
    }
    ScopedDebugMarker(const ScopedDebugMarker&) = delete;
    ScopedDebugMarker& operator=(const ScopedDebugMarker&) = delete;
};

// Only the render thread borrows its pipeline between begin and end/discard.
// Keep the timing callbacks independent of KHR_debug entry point availability.
struct GroupTiming {
    void* owner = nullptr;
    std::size_t (*begin)(void*, std::string_view) = nullptr;
    void (*end)(void*, std::size_t) = nullptr;
    std::uint64_t attribution_frame = 0;
};

inline GroupTiming& group_timing() {
    static thread_local GroupTiming timing;
    return timing;
}

// RAII scoped group: balance is guaranteed even if a pass early-returns.
struct ScopedDebugGroup {
    explicit ScopedDebugGroup(const char* label) {
        push_debug_group(label);
        const auto& timing = group_timing();
        if (timing.owner)
            pass_ = timing.begin(timing.owner, label);
    }
    ~ScopedDebugGroup() {
        const auto& timing = group_timing();
        if (timing.owner)
            timing.end(timing.owner, pass_);
        pop_debug_group();
    }
    ScopedDebugGroup(const ScopedDebugGroup&) = delete;
    ScopedDebugGroup& operator=(const ScopedDebugGroup&) = delete;

private:
    std::size_t pass_ = static_cast<std::size_t>(-1);
};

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
