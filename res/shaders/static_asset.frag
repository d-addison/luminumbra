#version 450 core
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
in vec3 worldNormal;
in vec3 viewPosition;
in vec2 rawUv;
layout(binding = 5) uniform sampler2DArray u_matlib;
uniform int u_matlibFirst; // One-based. Zero selects the original 2D samplers.
uniform vec2 u_matlibStrip;
uniform sampler2D u_baseColor;
uniform sampler2D u_metallicRoughness;
uniform sampler2D u_normalMap;
uniform sampler2D u_occlusion;
uniform sampler2D u_emissive;
uniform mat3 u_uv[5];
uniform mat3 u_normalView;
uniform vec4 u_baseFactor;
uniform vec3 u_emissiveFactor;
uniform float u_metallicFactor;
uniform float u_roughnessFactor;
uniform float u_normalScale;
uniform float u_occlusionStrength;
uniform float u_alphaCutoff;
uniform int u_mask;
uniform int u_doubleSided;
uniform int u_hasNormal;
vec2 sampleUv(int index) { return (u_uv[index] * vec3(rawUv, 1.0)).xy; }
vec2 octahedral(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 signNotZero = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * signNotZero;
}
vec3 libraryMap(int role) {
    vec3 uv = vec3(rawUv, float(u_matlibFirst - 1 + role));
    if (u_matlibStrip.y < 1.0) {
        uv.y = u_matlibStrip.x + clamp(uv.y, 0.0, 1.0) * u_matlibStrip.y;
        return textureLod(u_matlib, uv, 0.0).rgb;
    }
    return texture(u_matlib, uv).rgb;
}
void main() {
    bool sharedTile = u_matlibFirst != 0;
    vec4 base = (sharedTile ? vec4(libraryMap(0), 1.0) : texture(u_baseColor, sampleUv(0))) * u_baseFactor;
    if (u_mask != 0 && base.a < u_alphaCutoff) discard;
    vec3 mr = sharedTile ? libraryMap(2) : texture(u_metallicRoughness, sampleUv(1)).rgb;
    vec3 normal = normalize(worldNormal);
    // Derive tangent orientation from the compiler-selected RAW UVs. Texture
    // offset/rotation/scale only controls sampling, never the surface tangent basis.
    if (u_hasNormal != 0) {
        vec3 tangentNormal = (sharedTile ? libraryMap(1) : texture(u_normalMap, sampleUv(2)).xyz) * 2.0 - 1.0;
        tangentNormal.xy *= u_normalScale;
        vec3 dp1 = dFdx(worldPosition), dp2 = dFdy(worldPosition);
        vec2 duv1 = dFdx(rawUv), duv2 = dFdy(rawUv);
        vec3 p2 = cross(dp2, normal), p1 = cross(normal, dp1);
        vec3 tangent = p2 * duv1.x + p1 * duv2.x;
        vec3 bitangent = p2 * duv1.y + p1 * duv2.y;
        float extent = max(dot(tangent, tangent), dot(bitangent, bitangent));
        if (extent > 1e-12) {
            float scale = inversesqrt(extent);
            vec3 mapped = tangent * tangentNormal.x * scale
                        + bitangent * tangentNormal.y * scale + normal * tangentNormal.z;
            if (dot(mapped, mapped) > 1e-12) normal = normalize(mapped);
        }
    }
    if (u_doubleSided != 0 && !gl_FrontFacing) normal = -normal;
    gPosition = viewPosition;
    gNormalMaterial = vec4(octahedral(normalize(u_normalView * normal)) * .5 + .5, 0.0, 0.0);
    gAlbedoRoughness = vec4(base.rgb, mr.g * u_roughnessFactor);
    float ao = mix(1.0, sharedTile ? mr.r : texture(u_occlusion, sampleUv(3)).r, u_occlusionStrength);
    gMetallicAO = vec2(mr.b * u_metallicFactor, ao);
    // The first static profile has no temporal history; its caller refuses TAAU.
    gMotionVector = vec2(0.0);
    gAuthoredSurface = vec4(sharedTile ? vec3(0.0) : texture(u_emissive, sampleUv(4)).rgb * u_emissiveFactor, 1.0);
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
