#version 450 core
#include "gbuffer_finish.glsl"
#include "prop_variation.glsl"
#include "specular_aa.glsl"
#include "static_wear.glsl"
#include "surface_weather.glsl"
layout(location = 0) out vec3 gPosition;
layout(location = 1) out vec4 gNormalMaterial;
layout(location = 2) out vec4 gAlbedoRoughness;
layout(location = 3) out vec2 gMetallicAO;
layout(location = 4) out vec2 gMotionVector;
layout(location = 5) out vec4 gAuthoredSurface;

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif
in vec3 worldPosition;
in vec3 previousWorldPosition;
in vec3 worldNormal;
in vec3 viewPosition;
in vec2 rawUv;
layout(binding = 5) uniform sampler2DArray u_matlibBase;
layout(binding = 6) uniform sampler2DArray u_matlibData;
uniform int u_matlibEntry; // One-based. Zero selects the original 2D samplers.
uniform vec2 u_matlibStrip;
uniform sampler2D u_baseColor;
uniform bool u_mipDebug = false;
uniform float u_snowCover = 0.0; // the lighting pass snows only surfaces without authored data
uniform bool u_temporal = false;
uniform mat4 u_prev_view_proj;
uniform vec2 u_inv_screen_size;
uniform mat4 u_current_view_proj;
uniform float u_firstMip;
uniform vec4 u_propState = vec4(0.0); // live char, ember glow, grime darkening, grime matting
uniform sampler2D u_metallicRoughness;
uniform sampler2D u_normalMap;
uniform sampler2D u_occlusion;
uniform sampler2D u_emissive;
uniform mat3 u_uv[5];
uniform mat3 u_normalView;
uniform vec4 u_baseFactor;
uniform vec3 u_emissiveFactor;
uniform float u_glowResponse;
uniform vec3 u_propStory;
uniform vec4 u_propMarks;
uniform float u_metallicFactor;
uniform float u_roughnessFactor;
uniform float u_normalScale;
uniform float u_occlusionStrength;
uniform float u_alphaCutoff;
uniform int u_mask;
uniform int u_doubleSided;
uniform int u_hasNormal;
uniform int u_finishKind;
uniform float u_finishF0;
uniform vec4 u_finishLayer;
vec2 sampleUv(int index) { return (u_uv[index] * vec3(rawUv, 1.0)).xy; }
vec2 octahedral(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 signNotZero = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * signNotZero;
}
vec3 libraryMap(sampler2DArray tiles, int layer) {
    vec3 uv = vec3(rawUv, float(layer));
    if (u_matlibStrip.y < 1.0) {
        uv.y = u_matlibStrip.x + clamp(uv.y, 0.0, 1.0) * u_matlibStrip.y;
        return textureLod(tiles, uv, 0.0).rgb;
    }
    return texture(tiles, uv).rgb;
}

// The two unused static normal bytes plus eight exact integer bits in the
// half-float authored tag. Tags 0 (world) and 1 (legacy static) stay intact.
// No extra MRT, sampler, motion-vector or emissive RGB channel is needed.
uint quantize(float value, uint top) {
    return uint(round(clamp(value, 0.0, 1.0) * float(top)));
}

vec3 brushAxis(vec3 normal, inout float strength) {
    vec3 dx = dFdx(worldPosition), dy = dFdy(worldPosition);
    vec2 du = dFdx(rawUv), dv = dFdy(rawUv);
    vec3 t = dx * dv.y - dy * du.y;
    vec3 v = dy * du.x - dx * dv.x;

    // Longitude collapses at a UV pole. Fade to isotropic before normalizing
    // the spinning tangent. Both partials carry the same UV determinant, so
    // their ratio is independent of distance, scale and camera orientation.
    float aspect = length(t) / max(length(v), 1e-16);
    // A flat strip or cylinder can also have stretched UVs, but its normals
    // sweep no solid angle. Compensate for the shrinking U span when
    // measuring that angle so even finely tessellated caps fade out.
    float uvArea = abs(du.x * dv.y - du.y * dv.x);
    float normalArea = length(cross(dFdx(worldNormal), dFdy(worldNormal)));
    float curved = smoothstep(0.0, .1, normalArea / max(uvArea * aspect, 1e-16));
    strength *= mix(1.0, smoothstep(.20, .80, aspect), curved);

    t -= normal * dot(normal, t);
    if (dot(t,t) < 1e-16) {
        vec3 axis = abs(normal.z) < .9 ? vec3(0,0,1) : vec3(0,1,0);
        t = cross(axis, normal);
    }
    t = normalize(t);
    vec3 b = cross(normal, t);
    if (dot(b, v) < 0.0) b = -b;
    float angle = u_finishLayer.y;
    return t * cos(angle) + b * sin(angle);
}

void writeFinish(vec3 normal) {
    vec4 layer = u_finishLayer;
    float reflectance = u_finishF0 * 10.0;
    uint bits = quantize(reflectance, 255u);
    if (u_finishKind == 2) { // Coat, including cornea
        bits |= (quantize(layer.x, 255u) << 8) | (quantize(layer.y, 255u) << 16);
    } else if (u_finishKind == 3) { // Pearl: F0, strength, film IOR, thickness
        bits = quantize(reflectance, 63u) | (quantize(layer.x, 63u) << 6)
             | (quantize((layer.y - 1.2) / .6, 15u) << 12)
             | (quantize((layer.z - 100.0) / 700.0, 255u) << 16);
    } else if (u_finishKind == 4 || u_finishKind == 8) {
        // RGB555 and a five-bit scalar (sheen/roughness or attenuation/transmission).
        bits = quantize(layer.r, 31u) | (quantize(layer.g, 31u) << 5)
             | (quantize(layer.b, 31u) << 10) | (quantize(layer.a, 31u) << 15)
             | (quantize(reflectance, 15u) << 20);
    } else if (u_finishKind == 5) {
        bits |= quantize(layer.x, 255u) << 8;
    } else if (u_finishKind == 7) { // Brushed: octahedral tangent and strength
        vec2 axis = octahedral(u_normalView * brushAxis(normal, layer.x)) * .5 + .5;
        bits = quantize(layer.x, 255u) | (quantize(axis.x, 255u) << 8)
             | (quantize(axis.y, 255u) << 16);
    }
    gNormalMaterial.ba = vec2((bits >> 8) & 255u, bits >> 16) / 255.0;
    // Binary16 spacing doubles at 2048. Use even tags for subsurface so
    // the low tint bit round-trips just like the existing layers.
    uint stride = u_finishKind == 8 ? 2u : 1u;
    gAuthoredSurface.a = float(u_finishKind * 256) + float((bits & 255u) * stride);
}

void main() {
    bool sharedTile = u_matlibEntry != 0;
    int entry = u_matlibEntry - 1;
    vec4 base = (sharedTile ? vec4(libraryMap(u_matlibBase, entry), 1.0)
                            : texture(u_baseColor, sampleUv(0))) * u_baseFactor;
    vec3 mr = sharedTile ? libraryMap(u_matlibData, 2 * entry + 1)
                         : texture(u_metallicRoughness, sampleUv(1)).rgb;
    vec3 normal = normalize(worldNormal);
    // Derive tangent orientation from the compiler-selected RAW UVs. Texture
    // offset/rotation/scale only controls sampling, never the surface tangent basis.
    float texelLength = 1.0;
    float baseRoughness = mr.g * u_roughnessFactor;
    bool grained = u_grainDetail.x >= 0.0 && u_grainRelief.w > 0.0;
    if (u_hasNormal != 0 || grained) {
        vec3 tangentNormal = vec3(0.0, 0.0, 1.0);
        if (u_hasNormal != 0) {
            tangentNormal = (sharedTile ? libraryMap(u_matlibData, 2 * entry)
                                        : texture(u_normalMap, sampleUv(2)).xyz) * 2.0 - 1.0;
            // BC5 kit normals store XY only, so their rebuilt Z is unit length and
            // only the screen-space term of specular AA widens them.
            if (!sharedTile && u_hasNormal == 2)
                tangentNormal.z = sqrt(max(0.0, 1.0 - dot(tangentNormal.xy, tangentNormal.xy)));
            // Mip-filtered normals shorten where texels disagree (Toksvig).
            texelLength = length(tangentNormal);
            tangentNormal.xy *= u_normalScale;
        }
        vec3 dp1 = dFdx(worldPosition), dp2 = dFdy(worldPosition);
        vec2 duv1 = dFdx(rawUv), duv2 = dFdy(rawUv);
        vec3 p2 = cross(dp2, normal), p1 = cross(normal, dp1);
        vec3 tangent = p2 * duv1.x + p1 * duv2.x;
        vec3 bitangent = p2 * duv1.y + p1 * duv2.y;
        float extent = max(dot(tangent, tangent), dot(bitangent, bitangent));
        if (grained) {
            vec3 toEye = transpose(u_normalView) * -normalize(viewPosition);
            float across = max(dot(tangent, tangent), 1e-24), along = max(dot(bitangent, bitangent), 1e-24);
            vec3 tangentView = vec3(dot(toEye, tangent) * inversesqrt(across),
                                    dot(toEye, bitangent) * inversesqrt(along), dot(toEye, normal));
            applyGrain(u_grain, u_grainDetail, u_grainRelief, rawUv, tangentView, tangentNormal,
                       baseRoughness);
        }
        if (extent > 1e-12) {
            float scale = inversesqrt(extent);
            vec3 mapped = tangent * tangentNormal.x * scale
                        + bitangent * tangentNormal.y * scale + normal * tangentNormal.z;
            if (dot(mapped, mapped) > 1e-12) normal = normalize(mapped);
        }
    }
    if (u_doubleSided != 0 && !gl_FrontFacing) normal = -normal;
    // Specular AA: widen roughness by the normal variance inside the pixel.
    // Derivatives run before the alpha-mask discard so the quad stays complete.
    float roughness = filteredRoughness(baseRoughness, normal, texelLength,
                                        u_hasNormal != 0 || grained);
    vec3 worldDx = dFdx(worldPosition), worldDy = dFdy(worldPosition);
    gPosition = viewPosition;
    gNormalMaterial = vec4(octahedral(normalize(u_normalView * normal)) * .5 + .5, 0.0, 0.0);
    vec3 albedo = base.rgb;
    float metallic = mr.b * u_metallicFactor;
    float ao = mix(1.0, sharedTile ? mr.r : texture(u_occlusion, sampleUv(3)).r, u_occlusionStrength);
    vec3 variation = propWear(u_propVariation, u_propStory);
    tintProp(variation, albedo);
    propStamps(rawUv, u_propStory, u_propMarks, albedo, roughness);
    if (u_wearActive != 0 && u_hasWearBake) {
        applyStaticWear(variation, albedo, roughness, metallic, ao);
    } else if (variation.y > 0.0 || variation.z > 0.0) {
        float edge = u_hasWearBake ? wearData.x : propBevel(worldDx, worldDy, worldNormal);
        float dirt = u_hasWearBake ? max(wearData.y, 1.0 - wearData.z) : 1.0 - 0.5 * ao;
        applyPropPatina(variation, edge, dirt, albedo, roughness);
    }
    if (u_wearActive != 0) applyMacroTint(worldPosition, albedo);
    float side = u_doubleSided != 0 && !gl_FrontFacing ? -1.0 : 1.0;
    propDeposits(worldPosition, side * normalize(worldNormal).y, ao, metallic,
                 u_propStory, u_propMarks, albedo, roughness);
    albedo *= 1.0 - u_propState.z;
    roughness += (1.0 - roughness) * u_propState.w;
    vec3 ember = propFire(worldPosition, u_propState.xy, albedo, roughness, metallic);
    if (propContact(worldPosition, side * normalize(worldNormal).y, albedo, roughness, metallic,
                    normal) > 0.0)
        gNormalMaterial.xy = octahedral(normalize(u_normalView * normal)) * .5 + .5;
    gAlbedoRoughness = vec4(albedo, roughness);
    gMetallicAO = vec2(metallic, ao);
    applySurfaceWeather(gAlbedoRoughness, worldPosition,
                        normalize(worldNormal).y * (u_doubleSided != 0 && !gl_FrontFacing ? -1.0 : 1.0),
                        ao, u_surfaceResponse, 1.0, false);
    applyFrozenWater(gAlbedoRoughness, gMetallicAO.x, worldPosition, side * normal.y);
    // Same colour, slope and roof rules as snow on the ground in lighting_pass.frag.
    float snow = u_snowCover > 0.001 ? localSnowCover(u_snowCover, worldPosition, normal.y) : 0.0;
    if (snow > 0.0) {
        gAlbedoRoughness = mix(gAlbedoRoughness, vec4(0.88, 0.91, 0.96, 0.95), snow);
        gMetallicAO.x *= 1.0 - snow;
    }
    if (u_mipDebug) {
        float mip = sharedTile ? (u_matlibStrip.y < 1.0 ? 0.0
                                                         : textureQueryLod(u_matlibBase, rawUv).x)
                               : textureQueryLod(u_baseColor, sampleUv(0)).x;
        float t = clamp(floor(max(mip, 0.0) + u_firstMip) / 8.0, 0.0, 1.0);
        gAlbedoRoughness.rgb = vec3(t, 1.0 - abs(2.0 * t - 1.0), 1.0 - t);
    }
    // TAAU reprojects to the previous sample in right/down render pixels.
    gMotionVector = vec2(0.0);
    if (u_temporal) {
        vec4 current = u_current_view_proj * vec4(worldPosition, 1.0);
        vec4 previous = u_prev_view_proj * vec4(previousWorldPosition, 1.0);
        if (previous.w > 1e-5 && current.w > 1e-5 &&
            all(greaterThan(u_inv_screen_size, vec2(0.0)))) {
            vec2 delta = previous.xy / previous.w - current.xy / current.w;
            gMotionVector = delta * vec2(0.5, -0.5) / u_inv_screen_size;
        }
    }
    gAuthoredSurface = vec4(sharedTile ? vec3(0.0) : texture(u_emissive, sampleUv(4)).rgb * u_emissiveFactor + ember * (1.0 - snow),
                            authoredTag(SurfaceFinish(0u, 0u)) + u_glowResponse);
    // A finish tag replaces the glow response lane; finish materials keep the authored factor.
    // Under settled snow the coat, film or sheen is buried.
    if (u_finishKind != 0 && snow < 0.5) writeFinish(normal);
    if (u_mask != 0 && base.a < u_alphaCutoff) discard;
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
