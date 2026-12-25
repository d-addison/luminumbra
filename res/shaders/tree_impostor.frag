#version 450 core
#include "leaf_light.glsl"
#include "lod_fade.glsl"
#include "specular_aa.glsl"
#include "surface_weather.glsl"
layout (location = 5) out vec4 gAuthoredSurface; // RGB emission, A material lane
//  far-field tree impostor fragment. Selects the octahedral atlas tile from the world view
// direction (matching OctaImpostor.h / OctaEncode), samples the albedo + normal atlases, applies
// the silhouette cutout (atlas alpha), and writes the SAME deferred G-buffer attachments as
// g_buffer.frag so the impostor lights + depth-sorts exactly like the real tree geometry it replaces.

layout (location = 0) out vec3 gPosition;        // RGB16F: view-space position
layout (location = 1) out vec4 gNormalMaterial;  // RGB10A2: octahedral normal + material id
layout (location = 2) out vec4 gAlbedoRoughness; // RGBA8: albedo + roughness
layout (location = 3) out vec2 gMetallicAO;      // RG16F: metallic + AO
layout (location = 4) out vec2 gMotionVector;    // RG16F: camera motion in right/down pixels

in vec2 vQuadUV;
in vec3 vViewDir;
in vec4 vPrevClip;
in vec4 vCurrClip;
uniform vec2 u_render_size;
in vec3 vViewPos;
flat in mat3 vObjectToWorld;
flat in vec3 vTint;
uniform mat4 u_view;

uniform sampler2D u_albedo;   // impostor albedo atlas (linear; alpha = silhouette mask)
uniform sampler2D u_normal;   // octahedral object normal (RG), roughness (B), AO (A)
// Trees whose leaves pass light: B holds the share, and roughness is a mean per material.
uniform vec4 u_farLeafLight = vec4(1.0, 1.0, 1.0, 0.0); // tint, on
uniform vec2 u_farRoughness = vec2(1.0);               // leaves, bark
uniform float u_grid;         // tiles per axis
uniform float u_materialId;   // tree material id (0..1, == id/255), for gNormalMaterial.a

// Octahedral normal ENCODE for the G-buffer (must match g_buffer.frag encode_octahedral).
vec2 octWrap(vec2 v) { return (1.0 - abs(v.yx)) * (step(0.0, v.xy) * 2.0 - 1.0); }
vec2 encode_octahedral(vec3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    return n.z >= 0.0 ? n.xy: octWrap(n.xy);
}

vec3 octaDecode(vec2 encoded) {
    vec2 oct = encoded * 2.0 - 1.0;
    vec3 n = vec3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    if (n.z < 0.0) n.xy = octWrap(n.xy);
    return normalize(n);
}

// Full-sphere view direction, matching OctaImpostor.h.
vec2 octaEncode(vec3 d) {
    float l1 = abs(d.x) + abs(d.y) + abs(d.z);
    vec2 p = vec2(d.x, d.z) / max(l1, 1e-5);
    if (d.y < 0.0) p = (1.0 - abs(p.yx)) * (step(0.0, p.xy) * 2.0 - 1.0);
    return p * 0.5 + 0.5;
}

void main() {
    gAuthoredSurface = vec4(0.0);
    // Pick the octa tile for this view direction, then sample within it at the billboard UV. A half-texel
    // inset keeps bilinear filtering from bleeding into neighbouring tiles.
    vec2 tuv = clamp(octaEncode(normalize(vViewDir)), 0.0, 1.0);
    vec2 tile = clamp(floor(tuv * u_grid), vec2(0.0), vec2(u_grid - 1.0));
    float edge = float(textureSize(u_albedo, 0).x);
    // The 12 by 12 bake occupies 2040 of 2048 pixels, even after mip eviction.
    float activeUV = u_grid == 12.0 && mod(edge, u_grid) != 0.0 ? 2040.0 / 2048.0 : 1.0;
    float tileRes = edge * activeUV / u_grid;
    vec2 scaleUV = vQuadUV * activeUV / u_grid;
    float lod = clamp(textureQueryLod(u_albedo, scaleUV).x, 0.0, max(0.0, log2(tileRes / 8.0)));
    float inset = (activeUV < 1.0 ? 1.5 : 0.5) * exp2(ceil(lod)) / tileRes;
    vec2 uvInTile = clamp(vQuadUV, inset, 1.0 - inset);
    vec2 atlasUV = (tile + uvInTile) * activeUV / u_grid;

    vec4 alb = textureLod(u_albedo, atlasUV, lod);
    if (alb.a < 0.5) discard; // silhouette + leaf-gap cutout

    // Empty texels are transparent black in both atlases. Divide by coverage
    // before decoding material values so leaf edges acquire no background tint.
    vec4 normalSample = clamp(textureLod(u_normal, atlasUV, lod) / alb.a, 0.0, 1.0);
    if (lodMasked()) discard;
    vec3 objectN = octaDecode(normalSample.rg);
    vec3 worldN = normalize(vObjectToWorld * objectN);
    // A texel covers several leaves but keeps one direction, so the glossy leaf
    // roughness turns it into a mirror and low sun leaves white dots. Recover the
    // spread from the surrounding texels: the mean of their unit normals shortens
    // as they disagree. Coverage weights keep the empty background out.
    vec3 meanN = objectN * alb.a;
    float covered = alb.a;
    float texel = exp2(lod) / tileRes;
    for (int i = 0; i < 4; ++i) {
        vec2 side = vec2(float(i & 1), float(i >> 1)) * 2.0 - 1.0;
        vec2 uv = (tile + clamp(uvInTile + side * texel, inset, 1.0 - inset)) * activeUV / u_grid;
        float weight = textureLod(u_albedo, uv, lod).a;
        if (weight <= 0.0) continue;
        vec2 encoded = clamp(textureLod(u_normal, uv, lod).rg / weight, 0.0, 1.0);
        meanN += octaDecode(encoded) * weight;
        covered += weight;
    }
    float share = u_farLeafLight.a > 0.0 ? normalSample.b : 0.0;
    float baseRoughness = u_farLeafLight.a > 0.0
        ? (share >= 0.5 / 31.0 ? u_farRoughness.x : u_farRoughness.y) : normalSample.b;
    // No screen derivatives here: neighbours past the cutout have no normal.
    float roughness =
        filteredRoughness(baseRoughness, vec3(0.0), length(meanN) / covered, true);
    vec3 viewN = normalize(mat3(u_view) * worldN);

    gPosition = vViewPos;
    gNormalMaterial = vec4(encode_octahedral(viewN) * 0.5 + 0.5, 0.0, u_materialId);
    writeLeafLight(u_farLeafLight.rgb, share, gNormalMaterial, gAuthoredSurface);
    gAlbedoRoughness = vec4((alb.rgb / alb.a) * vTint, roughness);
    gMetallicAO = vec2(0.0, normalSample.a);
    applySurfaceWeather(gAlbedoRoughness, transpose(mat3(u_view)) * (vViewPos - u_view[3].xyz),
                        worldN.y, normalSample.a, u_surfaceResponse, 1.0, false);
    gMotionVector = vec2(0.0);
    if (vPrevClip.w > 1e-5 && vCurrClip.w > 1e-5) {
        vec2 delta = vPrevClip.xy / vPrevClip.w - vCurrClip.xy / vCurrClip.w;
        gMotionVector = delta * vec2(0.5, -0.5) * u_render_size;
    }
}
