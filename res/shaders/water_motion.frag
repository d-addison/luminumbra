#version 450 core

layout (location = 0) out vec2 o_motion_vector;

in VS_OUT {
    vec3 world_pos;
    vec3 prev_wave_world_pos;
} fs_in;

uniform sampler2D u_opaque_depth;
uniform sampler2D u_flow_map; // R,G for flow direction, B for foam mask, A for speed

uniform mat4 u_inverse_view;
uniform mat4 u_inverse_projection;
uniform mat4 u_unjittered_view_projection;
uniform mat4 u_prev_view_projection;
uniform vec3 u_camera_pos;
uniform vec2 u_screen_size;
uniform float u_delta_time;
uniform float u_flow_scale;
uniform vec2 u_flow_velocity;
uniform int u_reject_history;

// Documented reject-history sentinel (kWaterRejectHistoryNdc in WaterMotion.h).
const vec2 kRejectHistoryNdc = vec2(4.0, 4.0);

vec2 motionPixels(vec2 currentMinusPrevious)
{
    return currentMinusPrevious * vec2(-0.5, 0.5) * u_screen_size;
}

bool has_opaque_depth(float depth)
{
    return depth > 0.0;
}

vec3 world_pos_from_depth(float depth, vec2 screen_uv)
{
    vec4 clip_space_pos = vec4(screen_uv * 2.0 - 1.0, depth, 1.0);
    vec4 view_space_pos = u_inverse_projection * clip_space_pos;
    view_space_pos /= view_space_pos.w;
    vec4 world_pos = u_inverse_view * view_space_pos;
    return world_pos.xyz;
}

void main()
{
    vec2 screen_uv = gl_FragCoord.xy / u_screen_size;

    // Match water.frag's submerged-water discard so occluded triangles under
    // dry ground never overwrite terrain motion vectors.
    float background_depth = texture(u_opaque_depth, screen_uv).r;
    if (has_opaque_depth(background_depth)) {
        vec3 background_world_pos = world_pos_from_depth(background_depth, screen_uv);
        float water_depth = max(0.0, fs_in.world_pos.y - background_world_pos.y);
        if (u_camera_pos.y > fs_in.world_pos.y && water_depth <= 0.0) {
            discard;
        }
    }

    // Keep u_flow_map active on every layout validation pass.
    vec4 flow_data = texture(u_flow_map, fs_in.world_pos.xz * 0.05);

    if (u_reject_history != 0) {
        o_motion_vector = motionPixels(kRejectHistoryNdc);
        return;
    }

    vec2 flow_vector = (flow_data.rg * 2.0 - 1.0) * flow_data.a;
    vec2 surface_velocity_xz = u_flow_velocity - flow_vector * u_flow_scale;
    vec3 prev_world_pos =
        fs_in.prev_wave_world_pos -
        vec3(surface_velocity_xz.x, 0.0, surface_velocity_xz.y) * u_delta_time;

    vec4 curr_clip = u_unjittered_view_projection * vec4(fs_in.world_pos, 1.0);
    vec4 prev_clip = u_prev_view_projection * vec4(prev_world_pos, 1.0);
    if (curr_clip.w <= 1e-5 || prev_clip.w <= 1e-5) {
        o_motion_vector = motionPixels(kRejectHistoryNdc);
        return;
    }

    vec2 curr_ndc = curr_clip.xy / curr_clip.w;
    vec2 prev_ndc = prev_clip.xy / prev_clip.w;
    vec2 motion_ndc = curr_ndc - prev_ndc;
    if (any(isnan(motion_ndc)) || any(isinf(motion_ndc))) {
        o_motion_vector = motionPixels(kRejectHistoryNdc);
        return;
    }

    o_motion_vector = motionPixels(motion_ndc);
}
