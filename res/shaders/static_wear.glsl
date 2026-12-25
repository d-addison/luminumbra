// Shared wear for static kit and prefab meshes. Included once by static_asset.frag
// just before the G-buffer write. The baked channel arrives as wearData:
// x convex, y concave, z cavity (1 = open), w relief (128/255 = flat).
// Authored layering needs both a bake and an enabled material.
uniform vec3 u_propVariation;
uniform bool u_hasWearBake;
uniform int u_wearActive;
uniform vec4 u_wearEdge;    // edge_gain, edge_threshold, grime_gain, grime_threshold
uniform vec4 u_wearLayer;   // layer_contrast, layer_height_influence, cavity_ao, macro_amplitude
uniform vec4 u_wearSurface; // macro_scale, layer_roughness, layer_metallic, grime_roughness
uniform vec3 u_wearLayerAlbedo;
uniform vec3 u_wearGrimeColor;
in vec4 wearData;

float wearHash(vec3 p) {
    p = fract(p * 0.3183099 + 0.1);
    p *= 17.0;
    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));
}

// Smooth value noise in [0, 1].
float wearNoise(vec3 x) {
    vec3 cell = floor(x);
    vec3 f = fract(x);
    f = f * f * (3.0 - 2.0 * f);
    float n000 = wearHash(cell);
    float n100 = wearHash(cell + vec3(1.0, 0.0, 0.0));
    float n010 = wearHash(cell + vec3(0.0, 1.0, 0.0));
    float n110 = wearHash(cell + vec3(1.0, 1.0, 0.0));
    float n001 = wearHash(cell + vec3(0.0, 0.0, 1.0));
    float n101 = wearHash(cell + vec3(1.0, 0.0, 1.0));
    float n011 = wearHash(cell + vec3(0.0, 1.0, 1.0));
    float n111 = wearHash(cell + vec3(1.0, 1.0, 1.0));
    return mix(mix(mix(n000, n100, f.x), mix(n010, n110, f.x), f.y),
               mix(mix(n001, n101, f.x), mix(n011, n111, f.x), f.y), f.z);
}

void applyStaticWear(vec3 variation, inout vec3 albedo, inout float roughness,
                     inout float metallic, inout float ao) {
    float convex = wearData.x;
    float concave = wearData.y;
    float cavity = wearData.z;
    float height = clamp((wearData.w * 255.0 - 128.0) / 127.0, -1.0, 1.0) * 0.5 + 0.5;

    // Layer two (exposed material) covers convex edges, height blended so raised
    // areas wear through first and the contrast sharpens the border.
    float edgeGain = u_wearEdge.x + variation.z;
    float edgeMask = clamp(edgeGain * smoothstep(u_wearEdge.y, 1.0, convex), 0.0, 1.0);
    float coverage = edgeMask * (1.0 + u_wearLayer.y * (height - 0.5));
    float layer = clamp((coverage - 0.5) * u_wearLayer.x + 0.5, 0.0, 1.0);
    albedo = mix(albedo, u_wearLayerAlbedo, layer);
    roughness = mix(roughness, u_wearSurface.y, layer);
    metallic = mix(metallic, u_wearSurface.z, layer);

    // Crevice grime sits in concave seams and closed cavities, never on the exposed layer.
    float closed = max(concave, 1.0 - cavity);
    float grimeGain = u_wearEdge.z + variation.y;
    float grime = clamp(grimeGain * smoothstep(u_wearEdge.w, 1.0, closed), 0.0, 1.0)
                * (1.0 - layer);
    albedo = mix(albedo, albedo * u_wearGrimeColor, grime);
    roughness = clamp(roughness + u_wearSurface.w * grime, 0.0, 1.0);
    ao = mix(ao, ao * cavity, u_wearLayer.z);
}

void applyMacroTint(vec3 worldPos, inout vec3 albedo) {
    // World-space macro tint: luminance mottling plus a small warm/cool shift,
    // at most 1.5 * macro_amplitude per channel.
    if (u_wearLayer.w > 0.0) {
        vec3 p = worldPos * u_wearSurface.x;
        float s = (wearNoise(p) * 0.65 + wearNoise(p * 2.3 + 17.0) * 0.35) * 2.0 - 1.0;
        float h = (wearNoise(p * 0.7 + 41.0) * 2.0 - 1.0) * 0.5;
        albedo *= max(vec3(0.0), 1.0 + u_wearLayer.w * vec3(s + h, s, s - h));
    }
}

// Close-up relief: weave, wood grain, hide or stone pores. Layer, repeats per
// UV unit, normal scale and roughness scale, then mip bias, depth in tile UV,
// parallax steps and fade. A negative layer is off. docs/prop-kit-contract.md
// holds the model and SurfaceDetail.h fills both vectors.
layout(binding = 15) uniform sampler2DArray u_grain;
uniform vec4 u_grainDetail = vec4(-1.0, 0.0, 0.0, 0.0);
uniform vec4 u_grainRelief = vec4(0.0);

void applyGrain(sampler2DArray tiles, vec4 grain, vec4 relief, vec2 uvMetres, vec3 tangentView,
                inout vec3 tangentNormal, inout float roughness) {
    vec2 uv = uvMetres * grain.y;
    vec2 dx = dFdx(uv) * exp2(relief.x);
    vec2 dy = dFdy(uv) * exp2(relief.x);
    if (grain.x < 0.0 || relief.w <= 0.0) return;
    int steps = clamp(int(relief.z), 0, 24);
    if (steps > 0 && tangentView.z > 0.0) {
        vec2 ray = tangentView.xy * (relief.y / max(tangentView.z, 0.2));
        for (int i = 0; i < steps; ++i) {
            float h = textureGrad(tiles, vec3(uv, grain.x), dx, dy).a;
            if (float(i) / float(steps) >= 1.0 - h) break;
            uv -= ray / float(steps);
        }
    }
    vec3 data = textureGrad(tiles, vec3(uv, grain.x), dx, dy).rgb * 2.0 - 1.0;
    vec3 mapped = tangentNormal + vec3(data.xy * (grain.z * relief.w), 0.0);
    if (dot(mapped, mapped) > 0.0) tangentNormal = normalize(mapped);
    roughness = clamp(roughness + data.z * grain.w * relief.w, 0.0, 1.0);
}
