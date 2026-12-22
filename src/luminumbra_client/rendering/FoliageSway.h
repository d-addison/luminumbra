#pragma once

#include "MotionVectors.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <glm/geometric.hpp>
#include <glm/mat4x4.hpp>
#include <glm/packing.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

namespace Luminumbra::Rendering {

struct FoliageSwayParams {
    glm::vec2 wind{0.0f, 0.0f};
    float amplitude = 0.25f;
    float speed = 1.6f;
    float phase = 0.0f;
    float height = 1.0f;
    float sway_scale = 1.0f;
};

// Mirrors foliageSway() in res/shaders/foliage.vert verbatim.
// Evaluates wind displacement of an undisplaced vertex at time_seconds.
inline glm::vec3 EvaluateFoliageSway(const glm::vec3& undisplaced,
                                     float height_t,
                                     const FoliageSwayParams& params,
                                     float time_seconds) {
    const float bend = height_t * height_t;
    const float osc = std::sin(time_seconds * params.speed + params.phase);
    glm::vec2 wind_disp =
        params.wind * params.amplitude * params.sway_scale * bend * (0.6f + 0.4f * osc);
    const float max_bend = std::max(params.height, 0.0f) * 0.45f;
    const float len = glm::length(wind_disp);
    wind_disp *= std::min(1.0f, max_bend / std::max(len, 0.0001f));
    return {undisplaced.x + wind_disp.x, undisplaced.y, undisplaced.z + wind_disp.y};
}

struct TreeWindParams {
    glm::vec2 instance_origin_xz{0.0f, 0.0f};
    glm::vec4 wind_weights{0.0f, 0.0f, 0.0f, 0.0f}; // normalized trunk, branch, flutter, phase
    float local_y = 0.0f;
    float wind_strength = 0.0f;
    bool has_wind = false;
};

// Mirrors windSway() in res/shaders/instanced_mesh.vert verbatim.
inline glm::vec3 EvaluateTreeWindSway(const glm::vec3& undisplaced,
                                      const TreeWindParams& params,
                                      float time_seconds) {
    if (params.wind_strength <= 0.0f) {
        return undisplaced;
    }
    glm::vec3 displaced = undisplaced;
    if (params.has_wind) {
        const float gust = glm::dot(params.instance_origin_xz, glm::vec2(0.15f, 0.13f));
        const float branch = gust + params.wind_weights.w * 6.28318530718f;
        const float bend = 0.060f * params.wind_weights.x * std::sin(time_seconds * 1.3f + gust);
        const float sway = 0.018f * params.wind_weights.y * std::sin(time_seconds * 2.7f + branch);
        const float flutter =
            0.007f * params.wind_weights.z * std::sin(time_seconds * 10.1f + branch);
        const float amount = (bend + sway + flutter) * params.wind_strength;
        displaced.x += amount;
        displaced.z += 0.6f * amount;
        return displaced;
    }
    const float sway_height = std::max(params.local_y, 0.0f);
    const float phase = undisplaced.x * 0.15f + undisplaced.z * 0.13f;
    const float sway = (std::sin(time_seconds * 1.3f + phase) * 0.06f +
                        std::sin(time_seconds * 2.7f + phase * 1.7f) * 0.025f) *
                       sway_height * params.wind_strength;
    displaced.x += sway;
    displaced.z += sway * 0.6f;
    return displaced;
}

// Convert the Halton pixel offset (right/down from top-left) for a render
// resolution into the NDC jitter added to column 2 of a right-handed
// perspective projection (where clip.xy / w = unjittered_ndc - jitter_ndc).
inline glm::vec2 HaltonJitterNdc(std::uint64_t frame_index, glm::ivec2 render_size) {
    if (render_size.x <= 0 || render_size.y <= 0) {
        return glm::vec2(0.0f);
    }
    const glm::dvec2 px = Motion::JitterPixels(frame_index);
    return {static_cast<float>(-px.x * 2.0 / static_cast<double>(render_size.x)),
            static_cast<float>(px.y * 2.0 / static_cast<double>(render_size.y))};
}

// Apply NDC subpixel jitter to column 2 of a right-handed perspective matrix,
// matching RenderContext::set_gbuffer_depth_contract.
inline glm::mat4 ApplyJitterToPerspective(glm::mat4 projection, glm::vec2 jitter_ndc) {
    projection[2][0] += jitter_ndc.x;
    projection[2][1] += jitter_ndc.y;
    return projection;
}

// Remove perspective NDC jitter from a jittered clip-space vertex.
// Mirrors res/shaders/foliage.vert: vec4(clip.xy + u_jitter_ndc * clip.w, clip.zw).
inline glm::vec4 UnjitterPerspectiveClip(glm::vec4 jittered_clip, glm::vec2 jitter_ndc) {
    return {jittered_clip.x + jitter_ndc.x * jittered_clip.w,
            jittered_clip.y + jitter_ndc.y * jittered_clip.w,
            jittered_clip.z,
            jittered_clip.w};
}

// Convert a GPU RG16F motion vector (NDC delta: current - previous, right/up)
// into the luminumbra.motion_vectors.v1 wrapper pixel convention
// (previous - current in render pixels, right/down from top-left, RG16F quantized).
inline glm::vec2 NdcMotionToContractPixels(glm::vec2 ndc_curr_minus_prev, glm::ivec2 render_size) {
    const glm::dvec2 prev_minus_curr(-static_cast<double>(ndc_curr_minus_prev.x),
                                     -static_cast<double>(ndc_curr_minus_prev.y));
    const glm::dvec2 px = Motion::NdcDeltaToPixels(
        prev_minus_curr,
        {static_cast<double>(render_size.x), static_cast<double>(render_size.y)});
    return glm::unpackHalf2x16(glm::packHalf2x16(glm::vec2(px)));
}

// Inverse conversion from contract pixels (previous - current, right/down)
// into GPU NDC delta (current - previous, right/up).
inline glm::dvec2 ContractPixelsToNdcMotion(glm::dvec2 vector_px, glm::ivec2 render_size) {
    if (render_size.x <= 0 || render_size.y <= 0) {
        return glm::dvec2(0.0);
    }
    return {-vector_px.x * 2.0 / static_cast<double>(render_size.x),
            vector_px.y * 2.0 / static_cast<double>(render_size.y)};
}

} // namespace Luminumbra::Rendering
