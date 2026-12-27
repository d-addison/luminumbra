#pragma once

#include "MotionVectors.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <glm/packing.hpp>

namespace Luminumbra::Rendering {

// Documented reject-history sentinel in NDC motion space (curr_ndc - prev_ndc).
// Finite and exact in binary16, strictly outside the [-2, 2] on-screen displacement range:
// - The shader writes the corresponding pixel displacement to RG16F before resolve.
// - WaterMotionNdcToPixels yields (-2 * W, +2 * H) pixels, so Motion::PreviousUv lands
//   strictly outside [0, 1)^2 and rejects history.
inline constexpr glm::vec2 kWaterRejectHistoryNdc{4.0f, 4.0f};

// Matches ripple_gradient() in res/shaders/water.frag (p += flow * t * 0.35).
inline constexpr float kWaterFlowAdvectionScale = 0.35f;

// Largest continuous frame step admitted for wave/flow correspondence (seconds).
// Larger jumps (e.g. pause, hitch, clock reset) reject history instead of extrapolating.
inline constexpr float kMaxWaterMotionDeltaSeconds = 1.0f;

// Explicit classification for why a water surface can or cannot emit correspondence vectors.
// Unservable surfaces fall back to kWaterRejectHistoryNdc, never a silent zero vector.
enum class WaterMotionPolicy : std::uint8_t {
    EmitVectors,            // Valid wave displacement + flow + camera correspondence.
    RejectInvalidHistory,   // First frame, reset, or missing/invalid previous view-projection.
    RejectInvalidTimeStep,  // Non-finite time, negative dt, or dt > kMaxWaterMotionDeltaSeconds.
    RejectInvalidTransform, // Non-finite current transform, wave scale, or flow parameters.
    RejectUnservableSurface // Surface explicitly unservable (e.g. turbulent veil / missing shader).
};

struct WaterMotionParameters {
    glm::mat4 unjittered_view_proj{1.0f};
    glm::mat4 prev_view_proj{1.0f};
    float time_seconds = 0.0f;
    float prev_time_seconds = 0.0f;
    float wave_scale = 1.0f;
    float flow_scale = kWaterFlowAdvectionScale;
    glm::vec2 flow_velocity{0.0f};
    bool history_valid = false;
    bool surface_servable = true;
    glm::vec3 eye{0.0f};
    glm::vec3 prev_eye = eye;
};

struct GerstnerWaveSpec {
    glm::vec2 direction;
    float wavelength;
    float amplitude;
    float steepness;
    float speed;
};

// Keep the Gerstner swell spectrum identical to res/shaders/water.vert and
// res/shaders/water_motion.vert so raster coverage and wave vectors match.
inline constexpr std::array<GerstnerWaveSpec, 3> kWaterGerstnerWaves{{
    {{1.00f, 0.22f}, 26.0f, 0.16f, 0.16f, 0.55f},
    {{0.55f, -0.84f}, 17.0f, 0.095f, 0.22f, 0.72f},
    {{-0.72f, 0.50f}, 11.0f, 0.055f, 0.26f, 0.95f},
}};

inline bool IsFiniteMatrix4(const glm::mat4& matrix) {
    bool any_nonzero = false;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            const float value = matrix[col][row];
            if (!std::isfinite(value)) {
                return false;
            }
            if (value != 0.0f) {
                any_nonzero = true;
            }
        }
    }
    return any_nonzero;
}

inline WaterMotionPolicy EvaluateWaterMotionPolicy(const WaterMotionParameters& params) {
    if (!params.surface_servable) {
        return WaterMotionPolicy::RejectUnservableSurface;
    }
    if (!params.history_valid || !IsFiniteMatrix4(params.prev_view_proj)) {
        return WaterMotionPolicy::RejectInvalidHistory;
    }
    if (!IsFiniteMatrix4(params.unjittered_view_proj) || !std::isfinite(params.wave_scale) ||
        !std::isfinite(params.flow_scale) || !std::isfinite(params.flow_velocity.x) ||
        !std::isfinite(params.flow_velocity.y)) {
        return WaterMotionPolicy::RejectInvalidTransform;
    }
    if (!std::isfinite(params.time_seconds) || !std::isfinite(params.prev_time_seconds)) {
        return WaterMotionPolicy::RejectInvalidTimeStep;
    }
    const float dt = params.time_seconds - params.prev_time_seconds;
    if (!std::isfinite(dt) || dt < 0.0f || dt > kMaxWaterMotionDeltaSeconds) {
        return WaterMotionPolicy::RejectInvalidTimeStep;
    }
    return WaterMotionPolicy::EmitVectors;
}

inline glm::vec3
EvaluateWaterWaveDisplacement(glm::vec2 base_xz, float time_seconds, float wave_scale = 1.0f) {
    if (wave_scale == 0.0f) {
        return glm::vec3(0.0f);
    }
    glm::vec3 disp(0.0f);
    for (const auto& wave : kWaterGerstnerWaves) {
        const glm::vec2 dir = glm::normalize(wave.direction);
        const float w = 6.2831853f / wave.wavelength;
        const float phase = w * glm::dot(dir, base_xz) + wave.speed * w * time_seconds;
        const float c = std::cos(phase);
        const float s = std::sin(phase);
        disp.x += wave.steepness * wave.amplitude * dir.x * c;
        disp.z += wave.steepness * wave.amplitude * dir.y * c;
        disp.y += wave.amplitude * s;
    }
    return disp * wave_scale;
}

inline glm::vec2 DecodeWaterFlowMapSample(glm::vec4 rgba) {
    return (glm::vec2(rgba.x, rgba.y) * 2.0f - glm::vec2(1.0f)) * rgba.w;
}

inline glm::vec2
WaterSurfaceVelocityXz(glm::vec2 flow_map_vector, float flow_scale, glm::vec2 explicit_velocity) {
    // water.frag advances ripple sampling via p += flow * t * 0.35, so a constant
    // surface feature translates at -flow * flow_scale in world XZ.
    return explicit_velocity - flow_map_vector * flow_scale;
}

inline bool IsWaterRejectHistoryNdc(glm::vec2 motion_ndc) {
    return !std::isfinite(motion_ndc.x) || !std::isfinite(motion_ndc.y) ||
           std::abs(motion_ndc.x) > 2.0f || std::abs(motion_ndc.y) > 2.0f;
}

// Compute the reference NDC motion vector (curr_ndc - prev_ndc, right/up) for a water
// surface point, matching res/shaders/water_motion.vert + water_motion.frag.
inline glm::vec2 ComputeWaterMotionNdc(glm::vec3 base_world_pos,
                                       glm::vec2 flow_map_vector,
                                       const WaterMotionParameters& params) {
    if (EvaluateWaterMotionPolicy(params) != WaterMotionPolicy::EmitVectors) {
        return kWaterRejectHistoryNdc;
    }
    const glm::vec2 base_xz(base_world_pos.x, base_world_pos.z);
    // Match the elevation fade on open water in both vertex shaders.
    const float inland = glm::smoothstep(0.15f, 0.85f, base_world_pos.y);
    const auto scale = [&](glm::vec3 eye) {
        const float distance = glm::length(glm::vec2(eye.x, eye.z) - base_xz);
        const float distance_fade = glm::smoothstep(60.0f, 140.0f, distance);
        return params.wave_scale * (1.0f - distance_fade) * glm::mix(1.0f, 0.18f, inland);
    };
    const glm::vec3 curr_world =
        base_world_pos +
        EvaluateWaterWaveDisplacement(base_xz, params.time_seconds, scale(params.eye));
    const float dt = params.time_seconds - params.prev_time_seconds;
    const glm::vec2 velocity_xz =
        WaterSurfaceVelocityXz(flow_map_vector, params.flow_scale, params.flow_velocity);
    const glm::vec3 prev_world =
        base_world_pos +
        EvaluateWaterWaveDisplacement(base_xz, params.prev_time_seconds, scale(params.prev_eye)) -
        glm::vec3(velocity_xz.x, 0.0f, velocity_xz.y) * dt;
    const glm::vec4 curr_clip = params.unjittered_view_proj * glm::vec4(curr_world, 1.0f);
    const glm::vec4 prev_clip = params.prev_view_proj * glm::vec4(prev_world, 1.0f);
    if (curr_clip.w <= 1e-5f || prev_clip.w <= 1e-5f) {
        return kWaterRejectHistoryNdc;
    }
    const glm::vec2 curr_ndc = glm::vec2(curr_clip.x, curr_clip.y) / curr_clip.w;
    const glm::vec2 prev_ndc = glm::vec2(prev_clip.x, prev_clip.y) / prev_clip.w;
    const glm::vec2 delta = curr_ndc - prev_ndc;
    if (!std::isfinite(delta.x) || !std::isfinite(delta.y)) {
        return kWaterRejectHistoryNdc;
    }
    return glm::unpackHalf2x16(glm::packHalf2x16(delta));
}

// Convert the reference NDC delta (curr_ndc - prev_ndc, right/up)
// to the v1 reconstruction pixel convention (prev_px - curr_px, right/down).
inline glm::vec2 WaterMotionNdcToPixels(glm::vec2 motion_ndc, glm::dvec2 render_size) {
    const glm::dvec2 delta_px =
        Motion::NdcDeltaToPixels(glm::dvec2(-motion_ndc.x, -motion_ndc.y), render_size);
    return glm::unpackHalf2x16(glm::packHalf2x16(glm::vec2(delta_px)));
}

} // namespace Luminumbra::Rendering
