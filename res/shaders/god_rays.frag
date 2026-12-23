#version 450 core
// Render-optimization / fidelity (reference-loop, storm_moor): screen-space
// crepuscular rays (god rays). Radially marches the post-sky scene toward the sun's
// screen position, accumulating BRIGHT (sky) pixels with exponential decay — where
// occluders (clouds, terrain, hills) block the bright sky, shafts of light fan out
// around them. Composited ADDITIVELY over the lit scene. Render-only; gated off when
// the sun is below the horizon or off-screen (zero contribution). Reads a separate
// scene snapshot (no framebuffer feedback).
layout (location = 0) out vec4 FragColor;
layout (location = 1) out float outReactive;
layout (location = 2) out float outComposition;

in vec2 TexCoords;

uniform sampler2D u_scene;   // post-sky scene snapshot (scene-linear HDR)
uniform sampler2D u_sceneDepth; // opaque depth: only cleared pixels supply sky light
uniform vec2 u_sunUV;        // sun screen-space position [0,1]
uniform float u_sunVisible;  // 0..1 master gate (above horizon + on screen)
uniform float u_strength;    // overall intensity

const int SAMPLES = 24; // radial blur stays smooth at 24; keeps the pass cheap

void main() {
    outReactive = outComposition = 0.0;
    if (u_sunVisible <= 0.0 || texture(u_sceneDepth, TexCoords).r > 0.0 ||
        texture(u_sceneDepth, u_sunUV).r > 0.0) {
        FragColor = vec4(0.0);
        return;
    }
    // March from this pixel toward the sun, sampling the scene along the ray.
    vec2 delta = (u_sunUV - TexCoords) / float(SAMPLES) * 0.9;
    vec2 uv = TexCoords;
    float w = 0.5;
    const float decay = 0.955;
    vec3 accum = vec3(0.0);
    for (int i = 0; i < SAMPLES; ++i) {
        uv += delta;
        vec2 sampleUV = clamp(uv, 0.0, 1.0);
        vec3 s = texture(u_scene, sampleUV).rgb;
        // Scene depth rejects bright terrain as a light source. Ordinary blue
        // sky is below the old 0.5 luminance threshold; a smooth response lets
        // it produce shafts in air while dark clouds still interrupt the rays.
        float lum = dot(s, vec3(0.2126, 0.7152, 0.0722));
        float bright = texture(u_sceneDepth, sampleUV).r <= 0.0 ? lum / (lum + 0.2) : 0.0;
        accum += s * bright * w;
        w *= decay;
    }
    accum /= float(SAMPLES);
    // Radial falloff so the shafts concentrate around the sun, fade across frame.
    float radial = 1.0 - smoothstep(0.0, 1.1, length(u_sunUV - TexCoords));
    FragColor = vec4(accum * u_sunVisible * u_strength * radial, 1.0);
    outComposition = clamp(max(max(FragColor.r, FragColor.g), FragColor.b), 0.0, 1.0);
    outReactive = min(1.0, 4.0 * outComposition);
}
