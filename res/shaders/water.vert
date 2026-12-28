#version 450 core

layout (location = 0) in vec3 a_pos;
layout (location = 1) in vec3 a_normal;

// Uniforms for transforming the chunk mesh
uniform mat4 u_model;
uniform mat4 u_view;
uniform mat4 u_projection;
uniform vec3 u_camera_pos;
uniform float u_time; // shared with the fragment stage (set once on the program)

// Outputs for the fragment shader
out VS_OUT {
    vec3 world_pos;
    vec3 world_normal;
    float body; // 1 on open water, falling to 0 on a film too thin to stand
} vs_out;

// Gerstner swells move the rendered silhouette. The fragment shader adds the
// finer ripples. Neither changes the water level used for collision or depth queries.
// Accumulate displacement and normal partials for unit direction D in XZ,
// wavelength L, amplitude A, steepness Q and phase speed.
void gerstner_wave(vec2 D, float L, float A, float Q, float speed,
                   vec2 base_xz, float t,
                   inout vec3 disp, inout vec3 nrm)
{
    float w = 6.2831853 / L;
    float phase = w * dot(D, base_xz) + speed * w * t;
    float c = cos(phase);
    float s = sin(phase);
    float WA = w * A;

    // Horizontal pinch toward the crest + vertical lift.
    disp.x += Q * A * D.x * c;
    disp.z += Q * A * D.y * c;
    disp.y += A * s;

    // Analytic surface normal partials (GPU Gems 1, ch. 1).
    nrm.x -= D.x * WA * c;
    nrm.z -= D.y * WA * c;
    nrm.y -= Q * WA * s;
}

void main()
{
    // Position in world space (for lighting and world-based effects).
    vec4 world_pos_4 = u_model * vec4(a_pos, 1.0);
    vec2 base_xz = world_pos_4.xz;

    vec3 disp = vec3(0.0);
    vec3 nrm = vec3(0.0, 1.0, 0.0); // start from the flat up-normal; partials below

    // A small calm swell spectrum: one long primary swell + two shorter
    // cross-swells for natural interference. Directions spread around the
    // compass so the pattern does not read as a single marching ridge.
    gerstner_wave(normalize(vec2( 1.00,  0.22)), 26.0, 0.16, 0.16, 0.55, base_xz, u_time, disp, nrm);
    gerstner_wave(normalize(vec2( 0.55, -0.84)), 17.0, 0.095, 0.22, 0.72, base_xz, u_time, disp, nrm);
    gerstner_wave(normalize(vec2(-0.72,  0.50)), 11.0, 0.055, 0.26, 0.95, base_xz, u_time, disp, nrm);

    // The mesher marks thin films in the normal's X. A swell on a film a few
    // centimetres deep would lift its straight cell edges clear of the ground.
    vs_out.body = 1.0 - clamp(a_normal.x, 0.0, 1.0);
    // Sea level is zero. Use the undisturbed world height so a passing crest
    // cannot change its own amplitude. Keep the same fades in water_motion.vert.
    float inland = smoothstep(0.15, 0.85, world_pos_4.y);
    float far_sheet = smoothstep(60.0, 140.0, distance(u_camera_pos.xz, base_xz));
    float swell = vs_out.body * (1.0 - far_sheet) * mix(1.0, 0.18, inland);
    disp *= swell;
    nrm = mix(vec3(0.0, 1.0, 0.0), nrm, swell);

    world_pos_4.xyz += disp;
    vs_out.world_pos = world_pos_4.xyz;

    // The Gerstner normal is computed in world space already; fold in the mesh's
    // model rotation only if present (water chunks use a pure translation model,
    // so the analytic normal is world-space as-is). Normalize for safety.
    vs_out.world_normal = normalize(nrm);

    // Final clip-space position from the DISPLACED world position.
    gl_Position = u_projection * u_view * world_pos_4;
}
