#version 450 core

layout (location = 0) in vec3 a_pos;
layout (location = 1) in vec3 a_normal;

uniform mat4 u_model;
uniform mat4 u_view;
uniform mat4 u_projection;
uniform vec3 u_camera_pos;
uniform vec3 u_prev_camera_pos;
uniform float u_time;
uniform float u_prev_time;
uniform float u_wave_scale;

out VS_OUT {
    vec3 world_pos;
    vec3 prev_wave_world_pos;
} vs_out;

// Keep the Gerstner swell spectrum identical to water.vert and WaterMotion.h so
// raster coverage and wave motion vectors stay in exact correspondence.
void gerstner_displacement(vec2 D, float L, float A, float Q, float speed,
                           vec2 base_xz, float t, inout vec3 disp)
{
    float w = 6.2831853 / L;
    float phase = w * dot(D, base_xz) + speed * w * t;
    float c = cos(phase);
    float s = sin(phase);
    disp.x += Q * A * D.x * c;
    disp.z += Q * A * D.y * c;
    disp.y += A * s;
}

vec3 water_wave_displacement(vec2 base_xz, float t, float scale)
{
    if (scale == 0.0) {
        return vec3(0.0);
    }
    vec3 disp = vec3(0.0);
    gerstner_displacement(normalize(vec2( 1.00,  0.22)), 26.0, 0.16, 0.16, 0.55, base_xz, t, disp);
    gerstner_displacement(normalize(vec2( 0.55, -0.84)), 17.0, 0.095, 0.22, 0.72, base_xz, t, disp);
    gerstner_displacement(normalize(vec2(-0.72,  0.50)), 11.0, 0.055, 0.26, 0.95, base_xz, t, disp);
    return disp * scale;
}

void main()
{
    vec4 base_world = u_model * vec4(a_pos, 1.0);
    vec2 base_xz = base_world.xz;

    // Both time samples use the same undisturbed surface and fades as water.vert.
    float body = 1.0 - clamp(a_normal.x, 0.0, 1.0);
    float inland = smoothstep(0.15, 0.85, base_world.y);
    float far_sheet = smoothstep(60.0, 140.0, distance(u_camera_pos.xz, base_xz));
    float wave_scale = u_wave_scale * body * (1.0 - far_sheet) * mix(1.0, 0.18, inland);
    vec3 curr_world = base_world.xyz + water_wave_displacement(base_xz, u_time, wave_scale);
    float prev_far = smoothstep(60.0, 140.0, distance(u_prev_camera_pos.xz, base_xz));
    float prev_scale = u_wave_scale * body * (1.0 - prev_far) * mix(1.0, 0.18, inland);
    vec3 prev_world = base_world.xyz + water_wave_displacement(base_xz, u_prev_time, prev_scale);

    vs_out.world_pos = curr_world;
    vs_out.prev_wave_world_pos = prev_world;

    gl_Position = u_projection * u_view * vec4(curr_world, 1.0);
}
