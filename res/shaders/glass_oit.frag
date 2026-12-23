#version 450 core
#include "lod_fade.glsl"
// the WBOIT glass accumulation. Each pane writes its
// premultiplied color weighted by the McGuire-Bavoil depth weight (OitModel.h -
// the GLSL mirror) into ACCUM (blend ONE/ONE) and its coverage into REVEAL
// (blend ZERO/ONE_MINUS_SRC_ALPHA -> reveal = product of (1 - a_i)).
//
// All layers sample the lit pre-water snapshot. Extension-free meshes and
// legacy panes keep their original tint and highlight. Refractive meshes
// project the slab displacement, filter the snapshot and attenuate it.
layout (location = 0) out vec4 outAccum;
layout (location = 1) out vec4 outReveal;

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif

in vec2 vUv;
in vec3 vWorldPos;
in vec3 vWorldNormal;
in float vViewDepth;

uniform sampler2D u_opaqueScene; // lighting.opaque_color (the pre-water snapshot)
uniform vec2 u_screenSize;
uniform vec3 u_cameraPos;
uniform bool u_mesh;
uniform bool u_runtimeBase;
uniform bool u_runtimeEmission;
uniform bool u_runtimeMesh; // Standalone LMS4 maps use baked UVs.
uniform sampler2D u_baseColor;
uniform sampler2D u_emissive;
uniform vec4 u_baseFactor;
uniform vec3 u_emissiveFactor;
uniform mat3 u_uv[7];
uniform mat4 u_view;
uniform mat4 u_projection;
in float vSlabScale;
uniform vec4 u_glass; // transmission (zero selects legacy glass), IOR, thickness, attenuation distance
uniform vec3 u_attenuation;
uniform float u_roughnessFactor;
uniform sampler2D u_metallicRoughness;
uniform sampler2D u_thicknessMap;
uniform sampler2D u_transmissionMap;
uniform vec3 u_tint;       // unit-thickness transmission (GlassTintModel)
uniform float u_thickness;
uniform float u_refractionStrength; // screen-space offset scale (pixels-ish)

uniform float u_opacity = 0.85;

#include "glass_motion.glsl"

vec3 sceneAt(vec2 uv, vec2 offset) {
    checkRefraction(uv, offset);
    return texture(u_opaqueScene, clamp(uv + offset, vec2(0.001), vec2(0.999))).rgb;
}

// A bounded binomial blur over the existing single-level HDR snapshot.
// Fade the whole footprint to the local sharp sample before any tap leaves
// the screen. No screen-border streaks or recursive glass reads.
vec3 filteredScene(vec2 uv, vec2 offset, float roughness) {
    float stride = 3.0 * roughness * roughness;
    vec2 center = uv + offset;
    vec2 margin = min(center, 1.0 - center) * u_screenSize - 2.0 * stride;
    float valid = smoothstep(0.5, 3.0, min(margin.x, margin.y));
    if (valid <= 0.0) return sceneAt(uv, vec2(0.0));

    vec3 result = vec3(0.0);
    if (stride < 0.25) {
        result = sceneAt(uv, offset);
    } else {
        const float weights[5] = float[5](1.0, 4.0, 6.0, 4.0, 1.0);
        for (int y = -2; y <= 2; ++y) {
            for (int x = -2; x <= 2; ++x) {
                vec2 tap = offset + vec2(x, y) * stride / u_screenSize;
                result += sceneAt(uv, tap) * (weights[x + 2] * weights[y + 2] / 256.0);
            }
        }
    }
    if (valid < 1.0) return mix(sceneAt(uv, vec2(0.0)), result, valid);
    return result;
}

vec3 slabColor(vec2 uv, vec3 N, vec3 V, vec3 stain) {
    float roughness = u_roughnessFactor;
    float thickness = u_glass.z * vSlabScale;
    float transmission = u_glass.x;
    if (!u_runtimeMesh) {
        vec3 coords = vec3(vUv, 1.0);
        roughness *= texture(u_metallicRoughness, (u_uv[1] * coords).xy).g;
        thickness *= texture(u_thicknessMap, (u_uv[5] * coords).xy).g;
        transmission *= texture(u_transmissionMap, (u_uv[6] * coords).xy).r;
    }
    float ior = u_glass.y;
    vec3 viewNormal = mat3(u_view) * N;
    bool ortho = u_projection[3][3] != 0.0;
    vec3 incident = ortho ? vec3(0.0, 0.0, -1.0) : mat3(u_view) * V;
    if (dot(viewNormal, incident) > 0.0) viewNormal = -viewNormal;
    vec2 projected = vec2(u_projection[0][0], u_projection[1][1]) * 0.5;
    vec2 offset = viewNormal.xy * projected * thickness * (1.0 - 1.0 / ior);
    if (!ortho) offset /= max(vViewDepth, 0.001);

    // Beer-Lambert. Omitted distance is infinite. Avoid pow(0,0) for a
    // zero-width texel, including completely absorbing stained channels.
    vec3 absorption = vec3(1.0);
    if (thickness > 0.0 && u_glass.w > 0.0)
        absorption = pow(u_attenuation, vec3(thickness / u_glass.w));
    float f = (ior - 1.0) / (ior + 1.0);
    float grazing = 1.0 - clamp(-dot(viewNormal, incident), 0.0, 1.0);
    float reflection = mix(f * f, 1.0, pow(grazing, 5.0));
    checkRefraction(uv, offset);
    vec3 refracted = filteredScene(uv, offset, roughness) * stain * absorption;
    // Standalone meshes return the untransmitted fraction as surface light.
    // Kit transmission maps retain their existing absorption-mask semantics.
    vec3 surface = u_runtimeMesh ? vec3(0.35) * stain : vec3(0.0);
    return mix(mix(surface, refracted, transmission), vec3(0.35), reflection);
}

void main() {
    vec2 uv = gl_FragCoord.xy / u_screenSize;
    vec3 V = normalize(vWorldPos - u_cameraPos);
    vec3 N = normalize(vWorldNormal);
    if (dot(N, V) > 0.0) { N = -N; }
    float alpha = clamp(u_opacity, 0.0, 1.0);
    vec3 tint;
    vec3 emission = vec3(0.0);
    if (u_mesh) {
        vec4 base = u_baseFactor;
        emission = u_emissiveFactor;
        if (!u_runtimeMesh) {
            base *= texture(u_baseColor, (u_uv[0] * vec3(vUv, 1.0)).xy);
            emission *= texture(u_emissive, (u_uv[4] * vec3(vUv, 1.0)).xy).rgb;
        } else {
            if (u_runtimeBase) base *= texture(u_baseColor, vUv);
            if (u_runtimeEmission) emission *= texture(u_emissive, vUv).rgb;
        }
        alpha = base.a;
        if (alpha <= 0.0) discard;
        tint = base.rgb;
    } else {
        tint = pow(clamp(u_tint, 0.0, 1.0), vec3(max(u_thickness, 0.0)));
    }

    vec3 color;
    if (u_mesh && u_glass.x > 0.0) {
        color = slabColor(uv, N, V, tint) + emission;
    } else {
        vec2 offset = N.xy * u_refractionStrength / max(vViewDepth, 1.0);
        float fresnel = 0.04 + 0.96 * pow(1.0 - abs(dot(N, -V)), 5.0);
        color = sceneAt(uv, offset) * tint + vec3(fresnel) * 0.35 + emission;
    }

    // McGuire-Bavoil depth weight - mirrors OitModel::DepthWeight exactly.
    float d = max(vViewDepth, 1e-2) / 200.0;
    float w = clamp(0.03 / (1e-5 + d * d * d * d), 1e-2, 3e3) * alpha;

    if (alpha <= 0.0) discard;
    if (lodMasked()) discard;
    outDivergence = glassDivergence(uv);
    outAccum = vec4(color * alpha * w, alpha * w);
    outReveal = vec4(0.0, 0.0, 0.0, alpha); // ZERO/ONE_MINUS_SRC_ALPHA -> product
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
