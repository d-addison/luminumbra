#version 450 core
#include "surface_weather.glsl"

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif
layout (location = 5) out vec4 gAuthoredSurface; // RGB emission, A material lane
// Same deferred layout as g_buffer.frag. Cut out the leaf before writing
// depth, material or diagnostic identity so background remains visible.
layout (location = 0) out vec3 gPosition;        // RGB16F: view-space position
layout (location = 1) out vec4 gNormalMaterial;  // RGBA8: octahedral normal + material id
layout (location = 2) out vec4 gAlbedoRoughness; // RGBA8: albedo + roughness
layout (location = 3) out vec2 gMetallicAO;      // RG16F: metallic + AO

in VS_OUT {
    vec3 FragPos;   // VIEW space
    vec3 Normal;    // VIEW space
    vec2 UV;
    vec3 Color;     // per-vertex albedo (genetic + seasonal)
} fs_in;

// Octahedral normal encoding (identical to g_buffer.frag).
vec2 octWrap(vec2 v) {
    return (1.0 - abs(v.yx)) * (step(0.0, v.xy) * 2.0 - 1.0);
}
vec2 encode_octahedral(vec3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    return n.z >= 0.0 ? n.xy : octWrap(n.xy);
}

// Render-only IDs for the timelapse material masks (tools/frame_defects.py).
// Keep the existing marker material and glow on zero-UV beacon geometry.
const int kLeafMaterial = 201;
const int kBarkMaterial = 202;
uniform mat4 u_view;
uniform int u_plantMaterialId = 3;
uniform float u_markerEmissive = 0.0;

float leafSurface(vec2 uv)
{
    // Taper from the attachment through a broad shoulder to a pointed tip.
    float x = abs(2.0 * uv.x - 1.0);
    float y = uv.y;
    float outline = 4.0 * y * (1.0 - y) * (1.12 - 0.30 * y);
    float alpha = outline - x;
    if (alpha < 0.0)
        discard;

    float midrib = 1.0 - smoothstep(0.012, 0.050, x);
    float veins = abs(fract(7.0 * y - 1.8 * x) - 0.5);
    float ribs = 1.0 - smoothstep(0.01, 0.09, veins);
    return 0.85 + 0.22 * y - 0.07 * x + 0.18 * midrib + 0.09 * ribs;
}

float barkSurface(vec2 uv)
{
    // Periodic angular coordinates meet at the ring seam. Meandering
    // grooves split into finer ridges, fading away below pixel scale.
    float angle = uv.x * 6.2831853;
    float grain = angle * 13.0 + sin(3.0 * angle + 9.0 * uv.y)
                + 0.4 * sin(7.0 * angle - 18.0 * uv.y);
    float detail = 1.0 - smoothstep(0.6, 3.0, fwidth(grain));
    float groove = smoothstep(0.45, 0.98, sin(grain));
    float ridges = sin(grain * 3.0 + sin(uv.y * 38.0));
    return 0.91 + 0.09 * uv.y + detail * (0.12 - 0.37 * groove + 0.09 * ridges);
}

void main()
{
    bool leaf = fs_in.UV.x > 0.5;
    bool bark = fs_in.UV.x < -0.5;
    vec2 uv = vec2(abs(fs_in.UV.x) - 1.0, fs_in.UV.y);
    vec3 albedo = fs_in.Color;
    float roughness = 0.70;
    int material = u_plantMaterialId;
    float emissive = 0.0;
    vec3 normal = normalize(fs_in.Normal);
    if (leaf) {
        albedo *= leafSurface(uv);
        roughness = 0.85;
        material = kLeafMaterial;
        if (!gl_FrontFacing)
            normal = -normal;
    } else if (bark) {
        albedo *= barkSurface(uv);
        roughness = 0.90;
        material = kBarkMaterial;
    } else {
        emissive = clamp(u_markerEmissive, 0.0, 1.0);
    }

    gAuthoredSurface = vec4(0.0);
    gPosition = fs_in.FragPos;
    gNormalMaterial = vec4(encode_octahedral(normal) * 0.5 + 0.5, emissive, float(material) / 255.0);
    gAlbedoRoughness = vec4(albedo, roughness);
    if (leaf || bark)
        applySurfaceWeather(gAlbedoRoughness, transpose(mat3(u_view)) * (fs_in.FragPos - u_view[3].xyz),
                            (transpose(mat3(u_view)) * normal).y, 1.0,
                            leaf ? u_surfaceGround[2] : u_surfaceResponse, 1.0, false);
    gMetallicAO = vec2(0.0, 1.0);
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
