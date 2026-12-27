#version 450 core
#include "far_world_position.glsl"
#include "config_constants.gen.glsl"
#include "gbuffer_finish.glsl"
#include "surface_weather.glsl"
#ifdef LUMIN_DIAG_CONTRIBUTIONS
layout(location = 0)
#endif
out vec4 FragColor;
#ifdef LUMIN_DIAG_CONTRIBUTIONS
layout(location = 1) out vec4 DiagnosticContribution;
uniform int u_contributionMode;
vec3 diagnosticLightSpecular = vec3(0.0);
#endif

in vec2 TexCoords;

// G-Buffer samplers (match g_buffer.frag output names)
uniform sampler2D gPosition;          // RGB16F: full view-space position
uniform sampler2D gNormalMaterial;    // RGBA8: Oct normal, marker emissivity, material ID
uniform sampler2D gAlbedoRoughness;   // RGBA8: RGB albedo + roughness
uniform sampler2D gMetallicAO;        // RG16F: Metallic + AO
uniform sampler2D u_ssao;
uniform sampler2D u_environmentBrdf;
uniform sampler2D u_sceneDepth;
uniform sampler2D u_authoredSurface;
uniform int u_authoredEnabled = 0;
uniform float u_authoredModulation = 0.0;
uniform int u_staticStudio = 0;
uniform int u_studioReflections = 0;
uniform vec3 u_studioBackground = vec3(0.02, 0.025, 0.03);

// Material lookup (256 x 4 rows; row 2 holds emissive_intensity/scale)
uniform sampler2D u_materialLUT;
// derive row-center v-coords from a single row count (must match
// RenderPipeline::init_material_lut ROWS and g_buffer.frag LUT_ROWS).
const int LUT_ROWS = 4;
float lutRowV(int row) { return (float(row) + 0.5) / float(LUT_ROWS); }
// Rescales the normalized emissive_intensity LUT column back to world units.
// Must match RenderPipeline::kEmissiveLutScale.
uniform float u_emissiveLutScale = 8.0;

// Aetheric scalar field emissive tap. The field (R32F, extent x extent
// cells) is sampled at the fragment's world XZ and adds an additive emissive
// glow. GATED by u_aetherActive (0 when no field is uploaded -> zero contribution
// -> pixel-identical, so shipped render paths stay RenderHealth-neutral until
// game content drives sparse aether sources). Engine knows only "emissive scalar
// field"; the glow color/intensity is an engine default game content can refine.
uniform sampler2D u_aetherField;
uniform vec2 u_aetherFieldWorldOrigin;   // world XZ of the grid's (0,0) corner
uniform float u_aetherFieldInvWorldSpan; // 1 / (extent * cell_size_m)
uniform float u_aetherActive = 0.0;      // 0 = no field uploaded (no glow)
uniform vec3 u_aetherGlowColor = vec3(0.30, 0.55, 0.95);
uniform float u_aetherGlowIntensity = 2.0;
//  ( -6): emissive-MATERIAL modulation by the local
// aether — crystalGlow scales by (1 + aether * modulation). Default 0.0 is a
// multiply by exactly 1.0, so the untouched path is pixel-identical even with
// an active field tap; luminance is monotonic non-decreasing in the uniform.
uniform float u_aetherMaterialModulation = 1.0;
//  ( -8): Lumin/Umbra polarity tint. When the RG32F
// dual tap is live (u_aetherPolarityActive = 1), the field's G channel in
// [-1, 1] mixes the glow color toward the matching pole by |polarity|.
// Default 0.0 (single-channel/no upload) leaves the glow color untouched —
// pixel-identical by construction.
uniform float u_aetherPolarityActive = 0.0;
uniform vec3 u_aetherPolarityColorPos = vec3(0.95, 0.85, 0.55); // Lumin pole
uniform vec3 u_aetherPolarityColorNeg = vec3(0.45, 0.30, 0.85); // Umbra pole
//  ( snow cover): render-only snow ground cover [0,1]. 0.0 (the default)
// is byte-identical; >0 blends UP-FACING surfaces toward snow white + full rough.
uniform float u_snowCover = 0.0;

// The colours WaterPass gives the live surface.
const vec3 WATER_SHALLOW = vec3(0.06, 0.16, 0.13);
const vec3 WATER_DEEP = vec3(0.015, 0.065, 0.095);
const float WATER_REFLECTION = 0.92;

// G-Buffer decoding functions
vec2 octWrap(vec2 v) {
    return (1.0 - abs(v.yx)) * (step(0.0, v.xy) * 2.0 - 1.0);
}

vec3 decode_octahedral(vec2 encoded) {
    vec2 e = encoded * 2.0 - 1.0;
    vec3 v = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0) v.xy = octWrap(v.xy);
    return normalize(v);
}

// Shadow and other uniforms
uniform sampler2DArray u_shadowCascades;
uniform mat4 u_lightSpaceMatrices[4];
uniform vec4 u_cascadeSplits;
// the tinted-transmission cascade. WHITE where no glass
// occludes the key light, the accumulated Beer-Lambert product where it does
// (shadow_tint.frag). u_shadowTintEnabled==0 skips the sampling entirely - the
// same-build A/B lever (off vs on-with-white must FLIP to exactly 0.0).
uniform sampler2DArray u_shadowTintCascades;
uniform int u_shadowTintEnabled;

// Texture and world uniforms
uniform sampler2DArray u_terrainTextures;
uniform float u_time;

uniform vec3 u_terrainOrigin;
uniform vec3 u_viewPos;
uniform int u_orthographic;
uniform mat4 u_inverseView;
uniform vec3 u_skyAmbientColor;
uniform vec3 u_waterSky = vec3(0.45, 0.68, 0.95); // water.frag u_sky_color
uniform vec3 u_waterLight = vec3(1.0);            // water.frag u_incident_light
struct SunLight {
    vec3 direction;
    vec3 color;
};
uniform SunLight u_sun;

// Mirrors the direct-mapped FarWorldTerrainCoverage::SunTiles prefix.
layout(std430, binding = 6) readonly buffer FarSun {
    vec4 farOrigins[320];
    uint farHeights[81920];
    float farVisibility[81920];
};
uniform int u_farSunEnabled = 0;

float farSunVisibility(vec3 position) {
    vec3 ray = normalize(position - u_viewPos);
    float result = 1.0;
    bool found = false;
    // During handoff multiple tiers can cover an XZ column. Prefer the finest
    // matching surface, but any ceiling vetoes shadowing across all tiers.
    for (int tier = 0; tier < 5; ++tier) {
        float edge = float(512 << tier);
        // Both position backends include a half-sample view-ray depth bias.
        vec3 p = position - ray * (edge / 256.0);
        ivec2 key = ivec2(floor(p.xz / edge));
        int slot = tier * 64 + (key.x & 7) + 8 * (key.y & 7);
        vec4 tile = farOrigins[slot];
        if (tile.w != edge || any(notEqual(tile.xz, vec2(key) * edge))) continue;
        vec2 local = (p.xz - tile.xz) * (16.0 / edge);
        ivec2 xy = ivec2(floor(local));
        if (any(lessThan(xy, ivec2(0))) || any(greaterThanEqual(xy, ivec2(16)))) return 1.0;
        int cell = xy.y * 16 + xy.x;
        uint bounds = farHeights[slot * 256 + cell];
        if (bounds == 65534u) return 1.0;
        if (bounds == 65535u || found) continue;
        vec2 heights = tile.y + vec2(bounds & 65535u, bounds >> 16) * (edge / 8192.0);
        if (p.y < heights.x - 1.0 || p.y > heights.y + 1.0) continue;
        result = farVisibility[slot * 256 + cell];
        found = true;
    }
    return result;
}

// Moon ray travel direction from m_moonLightDir, shared with the night cascades.
uniform vec3 u_moonDir;
//  rendering: lunar illumination [0,1] -> the "two night modes". 1 = full
// moon (bright, navigable night + crisp moon shadows); ~0 = new moon (dark, wants a torch).
uniform float u_moonIllum = 1.0;
// Photo mode may override the diffuse wrap independently of cast shadows.
uniform float u_moonWrapFloor = 0.09;
uniform int u_nightDetail = 0;
//  rendering (, ): the moon's OWN radiance channel — the cool key
// colour, set from C++ (RenderContext.moon_radiance) instead of a hardcoded shader const,
// so the moon can be calibrated/tuned independently of the sun. Default == the prior
// hardcoded kMoonColor so an unset value is byte-identical.
uniform vec3 u_moonRadiance = LUMIN_MOONLIGHT_COLOR;

#define MAX_POINT_LIGHTS 32
struct PointLight {
    vec3 position;
    float radius;
    vec3 color;
    float intensity;
};
uniform PointLight u_pointLights[MAX_POINT_LIGHTS];
uniform int u_pointLightCount;
uniform int u_strikeLightCount;

// One light may cast shadows. Six square views around it, in the order +X, -X, +Y, -Y, +Z
// and -Z, are the layers of one depth image.
layout(binding = 14) uniform sampler2DArray u_localShadow;
uniform mat4 u_localShadowMatrices[6];
uniform int u_localShadowLight = -1; // its place among the point lights, or -1 for none

// The share of that light that reaches a surface.
float localShadow(vec3 surface, vec3 normal, vec3 light, float viewDepth) {
    int size = textureSize(u_localShadow, 0).x;
    vec3 away = abs(surface - light);
    float texel = 2.0 * max(max(away.x, away.y), away.z) / float(size);
    // No sample lies further out than two texels on each axis. Lifting the point by as
    // much keeps a flat surface clear of its own depth at any angle. The last term covers
    // the precision of the position, which falls with the distance to the camera.
    surface += normal * (2.0 * texel * dot(abs(normal), vec3(1.0)) + 0.001 * viewDepth);

    vec3 ray = surface - light;
    away = abs(ray);
    int axis = away.x >= away.y && away.x >= away.z ? 0 : (away.y >= away.z ? 1 : 2);
    int face = 2 * axis + (ray[axis] < 0.0 ? 1 : 0);
    vec4 clip = u_localShadowMatrices[face] * vec4(surface, 1.0);
    if (clip.w <= 0.0) return 1.0;
    vec3 at = clip.xyz / clip.w * 0.5 + 0.5;

    // Four by four samples whose outer weights slide with the point, so that an edge moves
    // smoothly. Samples stop at the edge of the view.
    vec2 place = at.xy * float(size) - 0.5;
    ivec2 base = ivec2(floor(place)) - 1;
    vec2 part = fract(place);
    float lit = 0.0;
    for (int y = 0; y < 4; ++y) {
        float wy = y == 0 ? 1.0 - part.y : (y == 3 ? part.y : 1.0);
        for (int x = 0; x < 4; ++x) {
            float wx = x == 0 ? 1.0 - part.x : (x == 3 ? part.x : 1.0);
            ivec2 pixel = clamp(base + ivec2(x, y), ivec2(0), ivec2(size - 1));
            vec2 uv = (vec2(pixel) + 0.5) / float(size);
            float depth = textureLod(u_localShadow, vec3(uv, float(face)), 0.0).r;
            lit += min(at.z, 1.0) > depth ? 0.0 : wx * wy;
        }
    }
    return lit / 9.0;
}

// --- Cave / sky-visibility ambient occlusion (render-only, enabled by default) ---
// SSAO uses a ~0.8m radius, so a fragment deep in a cave still receives the FULL
// daylight sky-ambient and reads as flat-lit grey, swamping any point light placed
// there. This term marches a short ray from the fragment toward the sky through the
// view-space G-buffer; if geometry blocks the upward ray the fragment is occluded
// from the sky and its AMBIENT (sky+ground-bounce) fades toward u_caveAmbientFloor.
// Sun/moon/point lights are NOT touched, so a lamp in a now-dark cave reads naturally.
// GATED by u_caveAmbientOcclusion (0 = OFF => skyVis==1 => pixel-identical to pre-fix).
uniform float u_caveAmbientOcclusion;  // master gate: 0 = OFF (C++ sets the shipping default to 1)
uniform float u_caveSkyMaxDist;        // metres of upward ray to probe
uniform int   u_caveSkySteps;          // march samples
uniform vec3 u_ambientLook = vec3(1.0); // requested ambient tint and shadow fill
uniform float u_caveAmbientFloor;      // residual ambient deep inside (0..1)
uniform float u_caveThickness;         // m: occluder depth band
uniform mat4  u_projection;            // view -> clip, to step the ray in screen space
uniform vec2  u_screenSize;            // pixels

// wind-advected cloud cast-shadow uniforms. The coverage field is a
// pure function of replicated weather state + tick + wind, evaluated render-side;
// nothing here writes back into the sim (regression contract, one-way). directSun is
// scaled by (1 - cloudShadow(worldPos)) so cloud cores throw crawling terrain
// shadows that drift with the SAME wind scroll as the sky-dome clouds. The fbm/
// hash/cloudCoverageAt trio below is byte-identical to skybox.frag so the
// dome cloud and its ground shadow stay registered (GLSL has no shared includes).
//   u_cloudShadowEnabled  - 0 disables the sample entirely (zero added cost)
//   u_cloudScrollOffset   - wind * tick-phase, world metres (matches the dome)
//   u_cloudCoverageAmount - [0,1] weather sky-cover fraction
//   u_cloudBiomeVariation - biome coverage bias
//   u_cloudPlaneHeight    - world Y of the cloud sheet
//   u_cloudShadowStrength - [0,1] max darkening the cloud sheet applies to the sun
//   u_cloudSunDir         - sun TRAVEL direction (same as u_sun.direction)
uniform int   u_cloudShadowEnabled = 0;
uniform vec2  u_cloudScrollOffset = vec2(0.0);
uniform float u_cloudCoverageAmount = 0.45;
uniform float u_cloudBiomeVariation = 0.0;
uniform float u_cloudPlaneHeight = 900.0;
uniform float u_cloudShadowStrength = 0.0;
uniform vec3  u_cloudSunDir = vec3(0.0, -1.0, 0.0);

const float PI = 3.14159265359;

// ---  cloud coverage field (MUST match skybox.frag verbatim) ---
float cloud_hash(vec2 p) {
    // Integer lattice hash (pcg2d). The noise lattice is integer valued, so this is
    // exact: the same corner always hashes to the same value whichever cell asks for
    // it. The previous fract(sin(dot(p, k)) * 43758.5) hash was ill-conditioned: the
    // same corner reached from two neighbouring cells could differ, and with every
    // octave sharing the lattice line at p = 0 the errors stacked into a hard vertical
    // seam in the dome clouds and zig-zag steps elsewhere (issue 1536).
    uvec2 v = uvec2(ivec2(floor(p)));
    v = v * 1664525u + 1013904223u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    return float(v.x >> 8u) * (1.0 / 16777216.0);
}
float cloud_noise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f*f*(3.0-2.0*f);
    float a = cloud_hash(i + vec2(0.,0.));
    float b = cloud_hash(i + vec2(1.,0.));
    float c = cloud_hash(i + vec2(0.,1.));
    float d = cloud_hash(i + vec2(1.,1.));
    return mix(mix(a,b,f.x), mix(c,d,f.x), f.y);
}
float cloud_fbm(vec2 p, int octaves) {
    float value = 0.0;
    float amplitude = 0.5;
    float frequency = 1.0;
    for(int i = 0; i < octaves; i++) {
        value += amplitude * cloud_noise(p * frequency);
        amplitude *= 0.5;
        frequency *= 2.0;
    }
    return value;
}
float cloudCoverageAt(vec2 worldXZ) {
    // larger cloud clusters (~2400 m feature scale, was 1200) for bolder,
    // more pronounced cloud masses + their cast shadows. MUST stay identical to
    // skybox.frag::cloudCoverageAt so the dome cloud and its ground
    // shadow remain registered.
    vec2 p = (worldXZ + u_cloudScrollOffset) * (1.0 / 2400.0);
    float base = cloud_fbm(p, 5);
    float detail = cloud_fbm(p * 2.7 + vec2(11.3, 4.7), 3);
    float field = base * 0.72 + detail * 0.28;
    float cov = clamp(u_cloudCoverageAmount + u_cloudBiomeVariation, 0.0, 1.0);
    float lo = mix(0.62, 0.30, cov);
    float hi = mix(0.82, 0.55, cov);
    return smoothstep(lo, hi, field);
}

// Projected cloud cast shadow at a world position: walk from the fragment up the
// sun ray to the cloud plane, sample the coverage at that XZ, return the [0,1]
// shadow amount. The projection along the sun direction is what makes the shadow
// CRAWL across terrain as the sun moves / the clouds drift -- a real cast shadow,
// not a screen-space overlay.
float cloudShadow(vec3 worldPos) {
    if (u_cloudShadowEnabled == 0 || u_cloudShadowStrength <= 0.0) return 0.0;
    // toward-sun = -travel direction. Skip when the sun is at/below the horizon.
    vec3 toSun = -u_cloudSunDir;
    if (toSun.y < 0.05) return 0.0;
    float dh = u_cloudPlaneHeight - worldPos.y;
    if (dh <= 0.0) return 0.0;
    float t = dh / toSun.y;                 // distance along the sun ray to the plane
    vec2 hitXZ = worldPos.xz + toSun.xz * t;
    // Soft PENUMBRA: average the coverage over a small kernel at the cloud plane so
    // the cast shadow has soft edges instead of a hard decal. Only paid when cloud
    // shadows are enabled (early-out above), so the common in-game path is free.
    const float r = 70.0; // metres at the cloud plane
    float coverage = cloudCoverageAt(hitXZ) * 0.40
                   + cloudCoverageAt(hitXZ + vec2( r, 0.0)) * 0.15
                   + cloudCoverageAt(hitXZ + vec2(-r, 0.0)) * 0.15
                   + cloudCoverageAt(hitXZ + vec2(0.0,  r)) * 0.15
                   + cloudCoverageAt(hitXZ + vec2(0.0, -r)) * 0.15;
    return clamp(coverage * u_cloudShadowStrength, 0.0, 1.0);
}

// ---: exposure / irradiance transfer ---
// The diffuse BRDF below divides albedo by PI (kD * albedo / PI), the
// energy-conserving Lambert term. For that to render an albedo faithfully, the
// incoming SUN radiance must be the surface IRRADIANCE, i.e. ~PI for a unit-
// color overhead sun: outgoing = albedo/PI * irradiance -> albedo when
// irradiance = PI. The pipeline authors u_sun.color as a unit-ish sun COLOR
// (noon ~ (1.0, 0.95, 0.85)); feeding it directly left every lit surface dark
// by a factor of ~PI (the unmatched 1/PI division ate the luminance). An 18%
// gray surface landed at on-screen sRGB ~0.32 and sand/grass read as
// rust-brown / near-black at noon. Multiplying the sun radiance by PI converts
// the authored sun color into physical irradiance at the root, so a white
// surface tends to white (filmic-rolled) and an 18% gray lands near perceptual
// mid (~0.58). Sun ONLY: point lights already carry explicit intensity, and
// ambient is an irradiance term already. See the exposure audit in the
//  commit for the full before/after transfer table.
const float SUN_IRRADIANCE_SCALE = PI;

// Output is scene-linear HDR radiance. Exposure, the filmic curve, the grade
// and gamma run once in post.frag after water, glass and TAAU (docs/hdr-post.md).

// Optimized PBR functions with precalculated values
float DistributionGGX(float NdotH, float a2) {
    float NdotH2 = NdotH * NdotH;
    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    denom = PI * denom * denom;
    return a2 / max(denom, 0.0001);
}

float GeometrySchlickGGX(float NdotV, float k) {
    return NdotV / (NdotV * (1.0 - k) + k);
}

float GeometrySmith(float NdotV, float NdotL, float k) {
    return GeometrySchlickGGX(NdotV, k) * GeometrySchlickGGX(NdotL, k);
}
vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}
// Retained for the calibrated ambient diffuse weight. This Fresnel heuristic
// is not an integrated environment BRDF and must not scale sky reflections.
vec3 fresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness) {
    vec3 Fr = max(vec3(1.0 - roughness), F0);
    return F0 + (Fr - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}
// Lagarde specular occlusion: indirect specular keeps more of its energy than
// diffuse at normal incidence and on glossy surfaces. Unit AO is exactly one.
float specularOcclusion(float NdotV, float ao, float roughness) {
    return clamp(pow(NdotV + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao, 0.0, 1.0);
}

// Integrated GGX/Schlick response. Quadratic N.V coordinates resolve the grazing
// lobe; endpoints map to texel centres in the 64x64 RG16F table. See its generator
// for the model and sample count. Incident radiance is supplied separately.
vec3 environmentBrdf(float NdotV, vec3 F0, float roughness) {
    vec2 coordinate = vec2(sqrt(clamp(NdotV, 0.0, 1.0)),
                           (clamp(roughness, 0.05, 1.0) - 0.05) / 0.95);
    vec2 AB = texture(u_environmentBrdf, (coordinate * 63.0 + 0.5) / 64.0).rg;
    return clamp(F0 * AB.x + AB.y, vec3(0.0), vec3(1.0));
}

// World-fixed neutral sweep and two softboxes, in incident radiance units.
// Broaden the spherical Gaussians with the GGX slope and reduce their peaks
// in proportion to solid angle. No cube map or stochastic sampling is needed.
float studioRadiance(vec3 ray, float roughness) {
    float alpha = roughness * roughness;
    float spread = .055 + alpha * alpha;
    float key = dot(ray, normalize(vec3(-1.0, .6, .3)));
    float rim = dot(ray, normalize(vec3(.8, .4, -.9)));
    float boxes = 2.5 * exp((key - 1.0) / spread) + 1.5 * exp((rim - 1.0) / spread);
    float sweep = mix(.16, .60, smoothstep(-.3 - alpha, .3 + alpha, ray.y));
    return sweep + boxes * (.055 / spread);
}
#ifdef LUMIN_DIAG_CONTRIBUTIONS
// Written only by the actual production selector/projection below. Bypassed receivers
// (studio/far surfaces) retain -2: never pretend they sampled a cascade.
vec3 diagnosticCascade = vec3(-2.0);
vec3 diagnosticShadowUv = vec3(-2.0);
vec3 diagnosticDpdx;
vec3 diagnosticDpdy;
bool diagnosticQuadValid;
bool diagnosticShadowObserved = false;

// A paired lane can sit one texel outside an odd-sized target. Clamped sampling
// would make that lane look like a valid edge texel, so reject it by position.
bool diagnosticUvInsideTarget(vec2 uv) {
    return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
}

bool diagnosticPositionAt(vec2 uv, inout vec3 position) {
    bool reconstructed = farWorldPosition(gPosition, u_sceneDepth, uv, position);
    // Legacy storage reports success for cleared sky texels as well.
    return diagnosticUvInsideTarget(uv) && reconstructed && !any(isnan(position)) &&
        !any(isinf(position)) && dot(position, position) >= 1e-8;
}
#endif
// Interpolate visibility after comparison, never the stored depths. The
// separable four by four box needs only 25 nearest-depth taps. Fractional
// edge weights remove texel-sized steps without increasing the surface budget.
float filteredShadow(vec3 projected, int cascadeIndex, float bias) {
    if (any(lessThan(projected, vec3(0.0))) || any(greaterThan(projected, vec3(1.0)))) {
        return 1.0;
    }
    const int WIDTH = 4;
    vec2 size = vec2(textureSize(u_shadowCascades, 0).xy);
    vec2 texelPosition = projected.xy * size;
    vec2 phase = fract(texelPosition);
    vec2 base = floor(texelPosition) - vec2(float(WIDTH / 2));
    float visibility = 0.0;
    for (int x = 0; x <= WIDTH; ++x) {
        float wx = x == 0 ? 1.0 - phase.x : (x == WIDTH ? phase.x : 1.0);
        for (int y = 0; y <= WIDTH; ++y) {
            float wy = y == 0 ? 1.0 - phase.y : (y == WIDTH ? phase.y : 1.0);
            vec2 uv = (base + vec2(x, y) + 0.5) / size;
            float depth = texture(u_shadowCascades, vec3(uv, cascadeIndex)).r;
            visibility += wx * wy * (projected.z - bias > depth ? 0.0 : 1.0);
        }
    }
    return visibility / float(WIDTH * WIDTH);
}

float CalculateShadow(vec3 fragPos, vec3 normal, vec3 lightDir, float viewDepth) {
    // 1. Determine which cascade to use in a branchless way
    int cascadeIndex = 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.x) ? 1: 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.y) ? 1: 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.z) ? 1: 0;

    // 2. Project fragment into the chosen light space
    vec4 fragPosLightSpace = u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos, 1.0);
    vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
    projCoords = projCoords * 0.5 + 0.5;
#ifdef LUMIN_DIAG_CONTRIBUTIONS
    // The sun call observes the production cascade before the optional moon call.
    if (!diagnosticShadowObserved) {
        diagnosticShadowObserved = true;
        diagnosticCascade = vec3(float(cascadeIndex), projCoords.xy);
        if (diagnosticQuadValid) {
            vec2 shadowSize = vec2(textureSize(u_shadowCascades, 0).xy);
            vec4 lightDx = u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos + diagnosticDpdx, 1.0);
            vec4 lightDy = u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos + diagnosticDpdy, 1.0);
            vec2 uvDx = (lightDx.xy / lightDx.w) * 0.5 + 0.5 - projCoords.xy;
            vec2 uvDy = (lightDy.xy / lightDy.w) * 0.5 + 0.5 - projCoords.xy;
            float footprint = max(length(uvDx * shadowSize), length(uvDy * shadowSize));
            diagnosticShadowUv = vec3(projCoords.xy, log2(max(footprint, 1e-8)));
        }
        // Observe full light-frustum coverage without changing production sampling.
        bool insideSelected = fragPosLightSpace.w != 0.0 &&
            all(greaterThanEqual(projCoords, vec3(0.0))) && all(lessThanEqual(projCoords, vec3(1.0)));
        if (!insideSelected) {
            bool insideAny = false;
            for (int candidate = 0; candidate < 4; ++candidate) {
                vec4 light = u_lightSpaceMatrices[candidate] * vec4(fragPos, 1.0);
                vec3 projected = (light.xyz / light.w) * 0.5 + 0.5;
                insideAny = insideAny || (light.w != 0.0 && projected.z >= 0.0 && projected.z <= 1.0 &&
                    projected.x >= 0.0 && projected.x <= 1.0 &&
                    projected.y >= 0.0 && projected.y <= 1.0);
            }
            diagnosticCascade = vec3(insideAny ? -1.0 : -3.0);
            if (diagnosticQuadValid) diagnosticShadowUv = diagnosticCascade;
        }
    }
#endif

    if(projCoords.z < 0.0 || projCoords.z > 1.0 || projCoords.x < 0.0 || projCoords.x > 1.0 || projCoords.y < 0.0 || projCoords.y > 1.0) {
        // Outside the last cascade's light frustum: no shadow information
        // exists, so treat the fragment as LIT (standard CSM out-of-range
        // convention). Returning 0.0 here rendered everything beyond the
        // shadow range sun-unlit - invisible before the far-LOD horizon
        // existed, pitch-black mountains after it.
        return 1.0;
    }

    // 3. PCF (Percentage-Closer Filtering)
    float bias = max(0.005 * (1.0 - dot(normal, lightDir)), 0.001);
    return filteredShadow(projCoords, cascadeIndex, bias);
}
// sample the tinted transmission at the SAME cascade
// projection CalculateShadow uses. Out-of-range = white (no tint information),
// matching CSM's lit convention. The standard colored-shadow-map approximation:
// the tint applies to every receiver at the texel (a receiver BETWEEN the light
// and the glass is also tinted; rare in practice and covered by the visual contract.
vec3 SampleShadowTint(vec3 fragPos, float viewDepth) {
    if (u_shadowTintEnabled == 0) {
        return vec3(1.0);
    }
    int cascadeIndex = 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.x) ? 1: 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.y) ? 1: 0;
    cascadeIndex += (viewDepth > u_cascadeSplits.z) ? 1: 0;
    vec4 fragPosLightSpace = u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos, 1.0);
    vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
    projCoords = projCoords * 0.5 + 0.5;
    if (projCoords.z < 0.0 || projCoords.z > 1.0 || projCoords.x < 0.0 || projCoords.x > 1.0 ||
        projCoords.y < 0.0 || projCoords.y > 1.0) {
        return vec3(1.0);
    }
    return texture(u_shadowTintCascades, vec3(projCoords.xy, cascadeIndex)).rgb;
}
vec3 TriPlanar(vec3 worldPos, vec3 normal, sampler2DArray texArray, float layer, float scale) {
    vec3 relPos = worldPos - u_terrainOrigin; vec2 uv_y=relPos.xz*scale; vec2 uv_x=relPos.zy*scale; vec2 uv_z=relPos.xy*scale;
    vec3 tex_y=texture(texArray,vec3(uv_y,layer)).rgb; vec3 tex_x=texture(texArray,vec3(uv_x,layer)).rgb; vec3 tex_z=texture(texArray,vec3(uv_z,layer)).rgb;
    vec3 weights=pow(abs(normal),vec3(3.0)); weights=normalize(weights);
    return tex_y*weights.y+tex_x*weights.x+tex_z*weights.z;
}

// StaticFinishKind. Legacy draws never reinterpret normal.ba or authored RGB.
const int COAT = 2, PEARL = 3, SHEEN = 4, THIN = 5, BRUSHED = 7, SUBSURFACE = 8, COATED = 9,
          LEAF = 10;
struct KitFinish {
    int kind;
    float f0;
    vec4 layer;
};
KitFinish finish = KitFinish(0, .04, vec4(0.0));

void readFinish(float tag, vec2 packedBytes, vec3 normal) {
    uint code = uint(round(tag));
    // Subsurface, creature coats and leaves occupy even binary16 tags 2048..3582.
    if (code >= 2048u) code = 2048u + ((code - 2048u) >> 1);
    finish.kind = int(code >> 8);
    if (finish.kind == LEAF) finish.kind = SUBSURFACE; // Only the snow differs.
    uvec2 bytes = uvec2(round(packedBytes * 255.0));
    uint bits = (code & 255u) | (bytes.x << 8) | (bytes.y << 16);
    finish.f0 = float(bits & 255u) * (.1 / 255.0);
    if (finish.kind == COAT || finish.kind == THIN) {
        finish.layer.xy = packedBytes;
    } else if (finish.kind == PEARL) {
        finish.f0 = float(bits & 63u) * (.1 / 63.0);
        finish.layer.x = float((bits >> 6) & 63u) / 63.0;
        finish.layer.y = 1.2 + .6 * float((bits >> 12) & 15u) / 15.0;
        finish.layer.z = 100.0 + 700.0 * packedBytes.y;
    } else if (finish.kind == SHEEN || finish.kind == SUBSURFACE) {
        finish.f0 = float(bits >> 20) * (.1 / 15.0);
        finish.layer = vec4(bits & 31u, (bits >> 5) & 31u, (bits >> 10) & 31u,
                            (bits >> 15) & 31u) / 31.0;
    } else if (finish.kind == BRUSHED) {
        vec3 axis = mat3(u_inverseView) * decode_octahedral(packedBytes);
        finish.layer.xyz = normalize(axis - normal * dot(normal, axis));
        finish.layer.w = float(bits & 255u) / 255.0;
    } else if (finish.kind == COATED) {
        vec3 axis = mat3(u_inverseView) * decode_octahedral(packedBytes);
        finish.layer.xyz = normalize(axis - normal * dot(normal, axis));
        finish.layer.w = float(bits & 255u) / 255.0;
        finish.f0 = .04;
    }
}

// Kit props took their snow in static_asset.frag. Leaves and creatures take it here.
void settleSnow(float tag, vec3 position, float up, inout vec3 albedo, inout float roughness) {
    bool leaf = tag >= 3072.0; // leaf_light.glsl
    if (tag > 0.5 && finish.kind != COATED && !leaf) return;
    float amount = localSnowCover(u_snowCover, position, up);
    albedo = mix(albedo, vec3(0.88, 0.91, 0.96), amount);
    roughness = mix(roughness, 0.95, amount);
    if (leaf) finish.layer.a *= 1.0 - amount; // Snow stops the light that crosses the leaf.
}

// Approximate the round trip through a single film at three wavelengths.
// Snell's law shortens the optical path as the angle increases.
// Metal keeps its own colour between the interference dips and never gains energy
// (Iridescence in SurfaceDetail.h). A dielectric film brightens and dims.
vec3 filmReflectance(vec3 base, float cosine, float metallic) {
    float n = finish.layer.y;
    float path = 2.0 * finish.layer.z * sqrt(n * n - 1.0 + cosine * cosine);
    vec3 phase = (2.0 * PI * path) / vec3(650.0, 530.0, 460.0);
    vec3 cycles = fract(path / vec3(650.0, 530.0, 460.0));
    vec3 dips = smoothstep(0.0, 1.0, 2.0 * min(cycles, 1.0 - cycles));
    return base * mix(1.0 + .85 * finish.layer.x * cos(phase),
                      1.0 - .85 * finish.layer.x * dips, metallic);
}

// The legacy denominator floor clips smooth reflections. For admitted finishes
// alpha >= .05^2, so this rearrangement remains finite even at the peak.
float smoothGGX(float nh, float alpha2) {
    float nh2 = min(nh * nh, 1.0);
    float d = (1.0 - nh2) + nh2 * alpha2;
    return alpha2 / (PI * d * d);
}

float brushGGX(vec3 N, vec3 H, float nh, float alpha) {
    vec3 T = finish.layer.xyz;
    float at = mix(alpha, 1.0, finish.layer.w * finish.layer.w);
    vec3 h = vec3(dot(H,T) / at, dot(H,cross(N,T)) / alpha, nh);
    float d = max(dot(h,h), 1e-6);
    return 1.0 / (PI * at * alpha * d * d);
}

// Hairs and barbs scatter light in a cone around their length, so the highlight
// runs across them. Widening one axis and tightening the other keeps the energy.
// Mirrors Anisotropy and Distribution in SurfaceDetail.h.
float coatGGX(vec3 N, vec3 H, float nh, float alpha) {
    float roughness = sqrt(alpha);
    float wide = min(1.0, roughness * (1.0 + finish.layer.w));
    float narrow = roughness * (roughness / wide);
    vec3 T = finish.layer.xyz;
    float at = max(.001, wide * wide), ab = max(.001, narrow * narrow);
    vec3 h = vec3(dot(H,T) / at, dot(H,cross(N,T)) / ab, nh);
    float d = max(1.0, dot(h,h));
    return 1.0 / (PI * at * ab * d * d);
}

float sheenCoverage(float nv) {
    vec3 tint = finish.layer.rgb;
    float edge = pow(clamp(1.0 - nv, 0.0, 1.0), mix(5.0, 1.0, finish.layer.a));
    return max(tint.r,max(tint.g,tint.b)) * (.08 + .72 * edge);
}

// Average the clamped cosine over a symmetric interval. This joins zero
// and the linear ramp with matching slopes. The smoothing adds width^2/6
// to the cosine integral, so include twice that in the normalizer.
float scatterCosine(float cosine, float offset) {
    const float width = .45;
    float x = cosine + offset;
    float shoulder = max(width - abs(x), 0.0);
    float filtered = max(x, 0.0) + shoulder * shoulder / (4.0 * width);
    return filtered / ((1.0 + offset) * (1.0 + offset) + width * width / 3.0);
}

vec3 subsurfaceDiffuse(float nl, float nv, vec3 F0, vec3 albedo) {
    // The hard back cosine used to cut a crease at N.L = 0 through the wrap.
    float front = scatterCosine(nl, .45);
    vec3 back = finish.layer.rgb * scatterCosine(-nl, 0.0);
    return (1.0 - fresnelSchlick(nv, F0)) * albedo * mix(vec3(front), back, finish.layer.a) / PI;
}

vec3 finishLight(vec3 L, vec3 V, vec3 N, vec3 F0, vec3 albedo, float metallic,
                 float a2, float k, vec3 radiance) {
    float nl = dot(N,L);
    float nv = max(dot(N,V), 0.0);
#ifdef LUMIN_DIAG_CONTRIBUTIONS
    diagnosticLightSpecular = vec3(0.0);
#endif
    if (nl <= 0.0) {
        if (finish.kind == SUBSURFACE)
            return subsurfaceDiffuse(nl, nv, F0, albedo) * radiance;
        if (finish.kind != THIN) return vec3(0.0);
        vec3 transmitted = (1.0 - fresnelSchlick(nv, F0)) * albedo * finish.layer.x;
        return transmitted * radiance * (-nl / PI);
    }
    vec3 H = normalize(V+L);
    float nh = clamp(dot(N,H),0.0,1.0);
    float hv = clamp(dot(H,V),0.0,1.0);
    float D = finish.kind == BRUSHED ? brushGGX(N,H,nh,sqrt(a2))
            : finish.kind == COATED ? coatGGX(N,H,nh,sqrt(a2)) : smoothGGX(nh,a2);
    float denom = max(4.0 * nv * nl, .0001);
    vec3 F = fresnelSchlick(hv, finish.kind == PEARL ? filmReflectance(F0,hv,metallic) : F0);
    vec3 specular = D * GeometrySmith(nv,nl,k) * F / denom;
    vec3 diffuse = (1.0 - F) * (1.0 - metallic) * albedo / PI;
    if (finish.kind == COAT) {
        float rough = max(finish.layer.y,.05);
        float alpha = rough * rough;
        float mask = (rough+1.0) * (rough+1.0) / 8.0;
        float weight = finish.layer.x * fresnelSchlick(hv,vec3(.04)).r;
        diffuse *= 1.0 - weight;
        specular = specular * (1.0 - weight)
                 + weight * smoothGGX(nh,alpha*alpha) * GeometrySmith(nv,nl,mask) / denom;
    } else if (finish.kind == SHEEN) {
        // Charlie distribution with Neubelt visibility and approximate
        // directional albedo for the energy left under the fibres.
        float inv = 1.0 / max(finish.layer.a * finish.layer.a, .01);
        float charlie = (2.0 + inv) * pow(max(1.0 - nh*nh, 0.0), .5*inv) / (2.0*PI);
        float visibility = .25 / max(nl + nv - nl*nv, .001);
        float base = 1.0 - sheenCoverage(min(nv,nl));
        diffuse *= base;
        specular = specular * base + finish.layer.rgb * charlie * visibility;
    } else if (finish.kind == THIN) {
        diffuse *= 1.0 - finish.layer.x;
    }
#ifdef LUMIN_DIAG_CONTRIBUTIONS
    diagnosticLightSpecular = specular * radiance * nl;
#endif
    if (finish.kind == SUBSURFACE)
        return (subsurfaceDiffuse(nl, nv, F0, albedo) + specular * nl) * radiance;
    return (diffuse + specular) * radiance * nl;
}

vec3 CalculateLightContribution(vec3 L, vec3 V, vec3 N, vec3 F0, vec3 albedo, float metallic, float a2, float k, vec3 radiance) {
    if (finish.kind != 0)
        return finishLight(L,V,N,F0,albedo,metallic,a2,k,radiance);
    vec3 H = normalize(V + L);
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    float NdotH = max(dot(N, H), 0.0);
    float HdotV = max(dot(H, V), 0.0);

    // Optimized PBR calculations with precalculated values
    float NDF = DistributionGGX(NdotH, a2);
    float G   = GeometrySmith(NdotV, NdotL, k);
    vec3  F   = fresnelSchlick(HdotV, F0);

    vec3 kS = F;
    vec3 kD = vec3(1.0) - kS;
    kD *= 1.0 - metallic;

    // Optimized specular calculation
    vec3 specular = (NDF * G * F) / max(4.0 * NdotV * NdotL, 0.0001);

#ifdef LUMIN_DIAG_CONTRIBUTIONS
    diagnosticLightSpecular = specular * radiance * NdotL;
#endif
    return (kD * albedo / PI + specular) * radiance * NdotL;
}

// Long-range sky visibility via an upward view-space ray-march against the
// G-buffer. Returns 1.0 = fully open to the sky, -> u_caveAmbientFloor when the
// fragment is roofed over (cave/overhang). At most 32 march position taps plus
// 8 ordinary refinement and 8 independent recovery position lookups: at most
// 48. For n = min(u_caveSkySteps, 32), the tight bound is n + 8 when n <= 2,
// otherwise n + 16; nonpositive distance, thickness or steps perform zero reads.
// Both refinement budgets are global to this march, independent of thickness.
// Only called when u_caveAmbientOcclusion > 0.5 (see main); zero cost when OFF.
float computeSkyVisibility(vec3 viewPosFrag, vec3 viewNrm) {
    if (u_caveSkyMaxDist <= 0.0 || u_caveThickness <= 0.0 || u_caveSkySteps <= 0) {
        return 1.0;
    }
    // Sky direction in VIEW space (world +Y rotated by the view rotation). The
    // upper-left 3x3 of u_inverseView maps view->world; its transpose maps the
    // world up vector into view space.
    vec3 worldUp = vec3(0.0, 1.0, 0.0);
    vec3 skyDirView = normalize(transpose(mat3(u_inverseView)) * worldUp);
    // Start a bit off the surface along the normal to avoid self-occlusion, then
    // march toward the sky. Sample the G-buffer view-space position; if a sampled
    // surface lies just in front of the ray point within u_caveThickness, the
    // ray is blocked. More distant foreground geometry is unrelated to the ray.
    vec3 ro = viewPosFrag + viewNrm * 0.05;
    float occluded = 0.0;
    int steps = min(u_caveSkySteps, 32);
    float stepLen = u_caveSkyMaxDist / float(steps);
    // The shaded fragment supplies a known-open start without another read.
    bool previousValid = true;
    float previousDistance = 0.0;
    float previousDepthGap = 0.0;
    int refinementTaps = 0;
    int recoveryTaps = 0;
    for (int s = 1; s <= 32; ++s) {
        if (s > steps) break;
        float distanceAlongRay = stepLen * float(s);
        vec3 p = ro + skyDirView * distanceAlongRay;
        // Project to screen.
        vec4 clip = u_projection * vec4(p, 1.0);
        if (clip.w <= 0.0) break;               // behind eye -> stop
        vec2 uv = (clip.xy / clip.w) * 0.5 + 0.5;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) break; // off-screen = treat as open
        vec3 sampPos = vec3(0.0);
        bool valid = farWorldPosition(gPosition, u_sceneDepth, uv, sampPos);
        // gPosition is 0 where nothing was rendered (sky); skip those (open).
        if (!valid || dot(sampPos, sampPos) < 1e-6) {
            previousValid = false;
            previousDistance = distanceAlongRay;
            continue;
        }
        // The ray point p and the stored surface sampPos share the same screen
        // pixel. If the stored surface is in FRONT of the ray sample (closer to
        // the eye) within the thickness band, a ceiling/overhang occludes this
        // upward sample.
        // A step smaller than a projected texel can read the receiver again.
        // Its radial gap grows above the horizon even though the ray is open.
        // Both positions use the same nearest G-buffer sample and decoder, so
        // use exact equality and keep neighbouring thin occluders eligible.
        float depthGap = sampPos == viewPosFrag ? 0.0 : length(p) - length(sampPos);
        bool crossing = previousValid && previousDepthGap <= 0.05 && depthGap > 0.05;
        // An empty coarse tap supplies an open endpoint, but only overhead
        // geometry may start recovery. Save the endpoint before advancing it.
        bool emptyCrossing = !previousValid && depthGap > 0.05 &&
            dot(sampPos - ro, skyDirView) > 0.0;
        float frontDistance = previousDistance;
        float backDistance = distanceAlongRay;
        previousValid = true;
        previousDistance = distanceAlongRay;
        previousDepthGap = depthGap;
        // Resolve every front-to-back bracket with the same fixed bisection,
        // independent of thickness. Stopping on entry into the thickness band
        // would make its outer edge select a different occlusion strength.
        // Silhouettes must still supply an observed sample inside the band.
        // Preserve every observed in-band coarse endpoint: refinement may
        // replace it with unrelated foreground before missing data stops it.
        if ((crossing || emptyCrossing) && depthGap < u_caveThickness) {
            float distanceWeight = 1.0 - clamp(length(sampPos - ro) / u_caveSkyMaxDist, 0.0, 1.0);
            float thicknessWeight = 1.0 - smoothstep(0.5 * u_caveThickness, u_caveThickness, depthGap);
            occluded = max(occluded, distanceWeight * thicknessWeight);
        }
        if (crossing || emptyCrossing) {
            bool originBracket = s == 1 || emptyCrossing;
            for (int refinement = 0; refinement < 8; ++refinement) {
                if (emptyCrossing ? recoveryTaps >= 8 : refinementTaps >= 8) break;
                float midpoint = 0.5 * (frontDistance + backDistance);
                vec3 refinedPoint = ro + skyDirView * midpoint;
                vec4 refinedClip = u_projection * vec4(refinedPoint, 1.0);
                if (refinedClip.w <= 0.0) break;
                vec2 refinedUv = (refinedClip.xy / refinedClip.w) * 0.5 + 0.5;
                if (refinedUv.x < 0.0 || refinedUv.x > 1.0 || refinedUv.y < 0.0 || refinedUv.y > 1.0) break;
                vec3 refinedPosition = vec3(0.0);
                if (emptyCrossing) {
                    ++recoveryTaps;
                } else {
                    ++refinementTaps;
                }
                if (!farWorldPosition(gPosition, u_sceneDepth, refinedUv, refinedPosition) ||
                    dot(refinedPosition, refinedPosition) < 1e-6) {
                    // The origin is already known open even when the first
                    // interval projects onto sky before reaching the ceiling.
                    // Once the open side has geometry, a hole invalidates it.
                    if (originBracket) {
                        frontDistance = midpoint;
                        continue;
                    }
                    break;
                }
                // Bisection at a foreground edge can also return to the receiver.
                float refinedGap = refinedPosition == viewPosFrag
                    ? 0.0 : length(refinedPoint) - length(refinedPosition);
                // Below-origin foreground cannot replace an overhead recovery
                // endpoint, including when viewing elevated geometry from below.
                if (emptyCrossing && refinedGap > 0.05 &&
                    dot(refinedPosition - ro, skyDirView) <= 0.0) {
                    if (originBracket) {
                        frontDistance = midpoint;
                        continue;
                    }
                    break;
                }
                if (refinedGap <= 0.05) {
                    frontDistance = midpoint;
                    originBracket = false;
                } else {
                    backDistance = midpoint;
                    sampPos = refinedPosition;
                    depthGap = refinedGap;
                }
            }
            // Missing data or an exhausted budget retains the last observed
            // back-side sample; neither condition changes selection at thickness.
        }
        if (depthGap > 0.05 && depthGap < u_caveThickness) {
            // A foreground silhouette is not a ceiling along this ray. Limit
            // hits to the configured depth band, not the entire march length.
            // Use the observed distance instead of the discrete march index so
            // foliage cannot stamp eight constant-strength bands on the ground.
            float distanceWeight = 1.0 - clamp(length(sampPos - ro) / u_caveSkyMaxDist, 0.0, 1.0);
            float thicknessWeight = 1.0 - smoothstep(0.5 * u_caveThickness, u_caveThickness, depthGap);
            occluded = max(occluded, distanceWeight * thicknessWeight);
        }
    }
    // occluded in [0,1]; map to a sky-visibility multiplier in [floor,1].
    return mix(1.0, u_caveAmbientFloor, clamp(occluded, 0.0, 1.0));
}

// --- Distant water, the same text in water.frag and lighting_pass.frag. The live
// surface settles into this colour before it hands over to the far sheet. ---
float water_daylight(vec3 sky, vec3 sun_travel) {
    float sky_light = smoothstep(0.06, 0.45, dot(sky, vec3(0.2126, 0.7152, 0.0722)));
    float sun_height = smoothstep(-0.15, 0.25, -sun_travel.y);
    return clamp(max(sky_light, sun_height), 0.0, 1.0);
}
// What a facet reflects once its ray misses the scene. A low ray meets the far bank
// and the horizon haze, a high one the open sky. A low sun warms the haze on its side.
vec3 water_miss_color(vec3 deep_fill, vec3 sky, vec3 ray, vec3 sun_travel, vec3 sun_color) {
    float up = clamp(ray.y, 0.0, 1.0);
    float low_sun = 1.0 - smoothstep(0.08, 0.45, abs(sun_travel.y));
    float toward_sun = 0.5 - 0.5 * dot(ray.xz, sun_travel.xz);
    vec3 haze = vec3(dot(sky, vec3(0.2126, 0.7152, 0.0722)) * 1.2) +
                sun_color * low_sun * mix(0.3, 1.1, toward_sun * toward_sun);
    vec3 above = mix(haze, sky, smoothstep(0.0, 1.0, up));
    return mix(deep_fill, above, mix(0.45, 1.0, smoothstep(0.0, 0.5, up)));
}
float water_fresnel(float facing) {
    return mix(0.08, 0.95, pow(1.0 - clamp(facing, 0.0, 1.0), 3.0));
}
vec3 distant_water(vec3 to_eye, vec3 sun_travel, vec3 sun_color, vec3 sky, vec3 light,
                   vec3 shallow_color, vec3 deep_color, float reflection_power) {
    vec3 body = mix(shallow_color, deep_color, 0.6) * light;
    float fresnel = water_fresnel(abs(to_eye.y));
    vec3 half_sum = to_eye - sun_travel;
    float glint = dot(half_sum, half_sum) < 1e-6
                      ? 0.0
                      : pow(max(normalize(half_sum).y, 0.0), 64.0);
    vec3 ray = vec3(-to_eye.x, abs(to_eye.y), -to_eye.z);
    vec3 mirrored = water_miss_color(deep_color * light, sky, ray, sun_travel, sun_color);
    return mix(body, mirrored * reflection_power, fresnel) + sun_color * glint * fresnel * 2.0;
}
// --- end of distant water ---

void main() {
#ifdef LUMIN_DIAG_CONTRIBUTIONS
    {
        // Use the same position backend as lighting, before any receiver can return
        // or bypass shadows. All quad lanes reach the world-position derivatives.
        vec3 diagnosticViewPos = vec3(0.0);
        bool diagnosticValid = diagnosticPositionAt(TexCoords, diagnosticViewPos);
        vec3 FragPos = vec3(u_inverseView * vec4(diagnosticViewPos, 1.0));
        diagnosticDpdx = dFdx(FragPos);
        diagnosticDpdy = dFdy(FragPos);
        // Pair each quad column before differentiating across columns: direct
        // validity derivatives alone cannot see an invalid diagonal neighbour.
        float diagnosticNeighbourOffset = 1.0 - 2.0 * mod(floor(gl_FragCoord.y), 2.0);
        vec2 diagnosticNeighbourUv = TexCoords + dFdyFine(TexCoords) * diagnosticNeighbourOffset;
        vec3 diagnosticNeighbourPos = vec3(0.0);
        bool diagnosticNeighbourValid = diagnosticPositionAt(diagnosticNeighbourUv, diagnosticNeighbourPos);
        float diagnosticColumnValid = float(diagnosticValid && diagnosticNeighbourValid);
        float diagnosticValidityDx = dFdxFine(diagnosticColumnValid);
        diagnosticQuadValid = diagnosticColumnValid == 1.0 && diagnosticValidityDx == 0.0;
    }
    // Alpha zero is explicit unsupported, including every early return / sky texel.
    DiagnosticContribution = vec4(0.0);
    vec3 diagnosticSun = vec3(0.0);
    vec3 diagnosticMoon = vec3(0.0);
    vec3 diagnosticLighting = vec3(0.0);
    vec3 diagnosticSpecular = vec3(0.0);
    float diagnosticShadow = 1.0;
#endif
    if (u_staticStudio != 0 && texture(u_sceneDepth, TexCoords).r == 0.0) {
        FragColor = vec4(u_studioBackground, 0.0);
        return;
    }
    vec4 authoredSurface = u_authoredEnabled != 0
        ? texture(u_authoredSurface, TexCoords) : vec4(0.0);
    bool authored = authoredSurface.a > 0.5;
    // --- Step 1: Decode compressed G-Buffer ---

    vec3 viewPos = vec3(0.0);
    if (!farWorldPosition(gPosition, u_sceneDepth, TexCoords, viewPos)) {
        FragColor = vec4(0.0);
        return;
    }

    // Decode octahedral normal and material ID
    vec4 normalData = texture(gNormalMaterial, TexCoords);
    vec3 viewNormal = decode_octahedral(normalData.xy);
    if (authoredSurface.a >= 256.0) {
        readFinish(authoredSurface.a, normalData.ba, normalize(mat3(u_inverseView) * viewNormal));
        normalData.ba = vec2(0.0); // No world marker or terrain ID on a kit finish.
    }
    uint MaterialID = uint(round(normalData.a * 255.0));

    // Get albedo and roughness
    vec4 albedoData = texture(gAlbedoRoughness, TexCoords);
    vec3 Albedo = albedoData.rgb;
    float Roughness = clamp(albedoData.a, 0.05, 1.0);

    // Get metallic and AO
    vec2 matData = texture(gMetallicAO, TexCoords).xy;
    float Metallic = matData.r;
    // Signed RG16F AO tag, mirrored by FarWorldSurfaceTag.h. Untagged values
    // retain their original AO and shadow arithmetic, including Legacy water.
    bool isFarSurface = matData.g < 0.0;
    float materialAO = isFarSurface ? -matData.g - 1.0 : matData.g;
    float ao = u_staticStudio != 0 ? 1.0 : texture(u_ssao, TexCoords).r;
    if (authored && finish.kind != COATED) ao *= clamp(materialAO, 0.0, 1.0);

    // Transform to world space
    vec3 FragPos = vec3(u_inverseView * vec4(viewPos, 1.0));
    vec3 Normal = normalize(mat3(u_inverseView) * viewNormal);

    // triplanar terrain albedo + normal mapping now happen in
    // g_buffer.frag (the textured albedo and normal-mapped normal are baked into
    // the G-buffer), so the lighting pass consumes the G-buffer albedo directly.
    // The legacy lighting-pass TriPlanar override has been removed; u_terrainTextures
    // is retained as a binding for compatibility but no longer sampled here.

    //  (snow cover): SNOW COVER — blend UP-FACING surfaces toward snow (bright
    // albedo, fully rough) by the render-only cover scalar, BEFORE F0/roughness
    // derive from them. u_snowCover == 0 (the default) touches nothing:
    // byte-identical. The far-water sheet (200) keeps its authored look.
    if (u_snowCover > 0.001 && MaterialID != 200u)
        settleSnow(authoredSurface.a, FragPos, Normal.y, Albedo, Roughness);

    // Orthographic rays are parallel: camera-space +Z points toward the
    // viewer at every fragment, including off-center orthographic views.
    vec3 V = u_orthographic != 0 ? normalize(u_inverseView[2].xyz)
                                 : normalize(u_viewPos - FragPos);
    vec3 F0 = finishF0(decodeFinish(authoredSurface.a, vec4(0.0)), Metallic, Albedo);
    if (finish.kind != 0) F0 = mix(vec3(finish.f0), Albedo, Metallic);
    // the far-water sheet (material 200) is a flat
    // albedo-only sky-reflection-tint approximation. With ANY F0, grazing-angle
    // Fresnel turns the flat sheet into a sun-colored mirror at the eye-level
    // horizon views (the 1/NdotV specular term saturates white and swamps the
    // blue diffuse). Zero F0 makes it pure diffuse: the authored albedo IS the
    // look, matching the g_buffer case-200 design comment.
    if (MaterialID == 200u) {
        F0 = vec3(0.0);
    }

    // Precalculate roughness-dependent values once
    float a = Roughness * Roughness;
    float a2 = a * a;
    float r = Roughness + 1.0;
    float k = (r * r) / 8.0;

    // --- LIGHTING CALCULATION ---
    vec3 Lo = vec3(0.0);
    // The input is the ray-travel direction; the BRDF needs surface-to-light.
    vec3 L_sun = normalize(-u_sun.direction);
    float shadow = (isFarSurface || u_staticStudio != 0) ? 1.0 : CalculateShadow(FragPos, Normal, L_sun, abs(viewPos.z));
    if (isFarSurface && u_farWorldLadder != 0 && u_farSunEnabled != 0 &&
        u_staticStudio == 0 && MaterialID != 200u && abs(viewPos.z) > u_cascadeSplits.w) {
        shadow = farSunVisibility(FragPos);
    }
    // Convert the authored sun COLOR into surface IRRADIANCE (x PI) so the
    // diffuse 1/PI division round-trips albedo faithfully (exposure-audit root
    // fix; see SUN_IRRADIANCE_SCALE above).
    vec3 sunRadiance = u_sun.color * SUN_IRRADIANCE_SCALE;
    // real cloud cast shadow. Project the fragment up the sun ray to
    // the cloud sheet, sample the wind-advected coverage, and attenuate the DIRECT
    // sun: directSun *= (1 - cloudShadow(worldPos)). Cloud cores throw crawling
    // terrain shadows that drift with the wind (the CloudShadow gate asserts the
    // moving-shadow luminance delta in a fixed terrain ROI). Render-only.
    float cloud_shadow = cloudShadow(FragPos);
    // tint the DIRECT key light by the glass
    // transmission along the light ray (white = no glass = identity). Applies to
    // whichever key the cascades hold (sun by day, the moon key at night).
    vec3 shadowTint = isFarSurface ? vec3(1.0) : SampleShadowTint(FragPos, abs(viewPos.z));
    Lo += CalculateLightContribution(L_sun, V, Normal, F0, Albedo, Metallic, a2, k, sunRadiance)
          * shadow * (1.0 - cloud_shadow) * shadowTint;

#ifdef LUMIN_DIAG_CONTRIBUTIONS
    diagnosticSun = Lo;
    diagnosticLighting = (sunRadiance / PI) * max(dot(Normal, L_sun), 0.0)
        * shadow * (1.0 - cloud_shadow) * shadowTint;
    diagnosticSpecular = diagnosticLightSpecular * shadow * (1.0 - cloud_shadow) * shadowTint;
    diagnosticShadow = shadow;
#endif
    // Cool lunar key and sky fill share phase, horizon attenuation and colour.
    // Preserve the directional cascade shadows as the solar key fades out.
    float sunLum = max(u_sun.color.r, max(u_sun.color.g, u_sun.color.b));
    float nightFactor = 1.0 - smoothstep(0.0, 0.06, sunLum); // ~0 day -> ~1 night
    // The lunar key already shifts toward cool grey after shading. Feeding it
    // greyed terrain or foliage as well retains just 0.60 * 0.45 of the chroma.
    const vec3 lumaWeights = vec3(0.2126, 0.7152, 0.0722);
    const float leafTransmission = 0.8;
    bool leaf = !authored && MaterialID == 201u; // plant_procgen.frag
    bool terrain = !authored && MaterialID >= 1u && MaterialID <= 5u;
    const float kMoonAlbedoDesaturation = 0.40;
    vec3 greyAlbedo = vec3(dot(Albedo, lumaWeights));
    vec3 moonAlbedo = (terrain || leaf) ? Albedo :
        mix(Albedo, greyAlbedo, kMoonAlbedoDesaturation);
    // Radiance already includes the moon's smooth horizon gate. An absent key
    // or zero lunar phase retains the existing ambient, including its floor.
    float moonAmbientWeight = nightFactor * clamp(u_moonIllum, 0.0, 1.0) *
        clamp(max(u_moonRadiance.r, max(u_moonRadiance.g, u_moonRadiance.b)), 0.0, 1.0);
    if (u_staticStudio == 0 && nightFactor > 0.001) {
        // MoonGeometry supplies a ray-travel direction too. Use its opposite for
        // lighting, matching foliage and the cascade camera convention.
        vec3 L_moon = normalize(-u_moonDir);
        float lunarCosine = dot(Normal, L_moon);
        float NdotL_moon = max(lunarCosine, 0.0);
        // Cast-shadow term from the (now moon-keyed) cascade. Moonlight is dim, so
        // a touch of softening: lift the floor a hair to avoid harsh black edges /
        // peter-panning from the wider-spread night cascade, while still reading as
        // a directional shadow.
        float moonShadow = isFarSurface ? 1.0 : CalculateShadow(FragPos, Normal, L_moon, abs(viewPos.z));
        // Keep crisp cast shadows at full moon and soften them toward new moon.
        float moonShadowFloor = mix(0.70, 0.25, u_moonIllum);
        if (!isFarSurface) moonShadow = mix(moonShadowFloor, 1.0, moonShadow);
        // The CPU radiance includes horizon attenuation; apply lunar phase once.
        // Dim lunar irradiance preserves ground detail without a daylight wash.
        const float kMoonKeyScale = 0.26;
        float moonKey = nightFactor * kMoonKeyScale * u_moonIllum * SUN_IRRADIANCE_SCALE;
        vec3 moonRadiance = u_moonRadiance * moonKey;
        // Wrapped Lambert softly fills camera-facing slopes and undersides;
        // the low wrap floor and cast shadows retain dim directional contrast.
        // Thin leaves transmit backlighting through the blade. Specular
        // remains on the illuminated face and both sides share the shadow.
        float transmitted = leaf ? leafTransmission * max(-lunarCosine, 0.0) : 0.0;
        float moonWrap = (NdotL_moon + transmitted) * 0.6 + u_moonWrapFloor;
        vec3 moonDiffuse = (moonAlbedo / PI) * moonRadiance * moonWrap;
        // Soft, cheap specular highlight so wet/low-roughness night surfaces catch
        // a cool moon glint (sun uses the full BRDF; the moon gets a light Blinn-
        // Phong lobe to stay inexpensive). Reuses the existing N, V, and Roughness.
        vec3 H_moon = normalize(L_moon + V);
        float specPow = mix(8.0, 64.0, 1.0 - Roughness);
        float moonSpec = pow(max(dot(Normal, H_moon), 0.0), specPow) * (1.0 - Roughness) * 0.35;
        vec3 moonSpecular = u_moonRadiance * moonKey * moonSpec * NdotL_moon;
        vec3 moonLit = (moonDiffuse + moonSpecular) * moonShadow;
        if (finish.kind != 0) {
            moonLit = finishLight(L_moon,V,Normal,F0,moonAlbedo,Metallic,a2,k,moonRadiance) * moonShadow;
#ifdef LUMIN_DIAG_CONTRIBUTIONS
            moonSpecular = diagnosticLightSpecular;
#endif
        }
        if (u_nightDetail != 0 && moonAmbientWeight > 0.0) {
            // Grazing light picks out upright silhouettes. Mask horizontal
            // receivers so the entire ground plane cannot glow at the horizon.
            float edge = 1.0 - min(abs(dot(Normal, V)), 1.0);
            float side = 1.0 - abs(Normal.y);
            float rim = pow(edge, 3.5) * side * max(0.0, lunarCosine + 0.35) * 0.22;
            moonLit += moonRadiance * rim * moonShadow;
#ifdef LUMIN_DIAG_CONTRIBUTIONS
            moonSpecular += moonRadiance * rim;
#endif
        }
        // Pull the lit result partway toward a cool grey (Purkinje shift),
        // retaining material hue alongside the cool-biased lunar radiance.
        float moonLuma = dot(moonLit, vec3(0.2126, 0.7152, 0.0722));
        moonLit = mix(moonLit, moonLuma * vec3(0.70, 0.80, 1.05), 0.55);
        Lo += moonLit;
#ifdef LUMIN_DIAG_CONTRIBUTIONS
        diagnosticMoon = moonLit;
        diagnosticLighting += (moonRadiance / PI) * moonWrap * moonShadow;
        vec3 moonSpecularLit = moonSpecular * moonShadow;
        float moonSpecularLuma = dot(moonSpecularLit, vec3(0.2126, 0.7152, 0.0722));
        diagnosticSpecular += mix(moonSpecularLit,
            moonSpecularLuma * vec3(0.70, 0.80, 1.05), 0.55);
        diagnosticShadow = moonShadow;
#endif
    }

    // Point Lights with early rejection
    for (int i = 0; i < u_pointLightCount; ++i) {
        vec3 lightVec = u_pointLights[i].position - FragPos;
        float dist = length(lightVec);

        // Early rejection for lights out of range
        if (dist < u_pointLights[i].radius) {
            float attenuation = 1.0 - smoothstep(0.0, u_pointLights[i].radius, dist);
            vec3 L_point = dist > 0.0 ? lightVec / dist : Normal;
            vec3 radiance = u_pointLights[i].color * u_pointLights[i].intensity * attenuation;
            // Model the upper channel as 35% of the energy. Sample the moving deck
            // halfway from the receiver to the strike, independent of solar elevation.
            // The lower channel stays visible under dense cover. Both contributions
            // use the wet albedo and roughness already recorded in the G-buffer.
            if (i < u_strikeLightCount && u_cloudShadowEnabled != 0 &&
                FragPos.y < u_cloudPlaneHeight) {
                vec2 footprint = mix(FragPos.xz, u_pointLights[i].position.xz, 0.5);
                float obscured = cloudCoverageAt(footprint) * u_cloudShadowStrength;
                radiance *= 1.0 - 0.35 * clamp(obscured, 0.0, 1.0);
            }
            if (i == u_localShadowLight)
                radiance *= localShadow(FragPos, Normal, u_pointLights[i].position, abs(viewPos.z));
            Lo += CalculateLightContribution(L_point, V, Normal, F0, Albedo, Metallic, a2, k, radiance);
#ifdef LUMIN_DIAG_CONTRIBUTIONS
            diagnosticSpecular += diagnosticLightSpecular;
            diagnosticLighting += (radiance / PI) * max(dot(Normal, L_point), 0.0);
#endif
        }
    }

    // Water tint and caustics belong to the depth-aware water pass. A surface
    // below the global sea level can be a dry cave floor or an edited basin.

    // --- MAGICAL CRYSTAL EFFECTS ---
    vec3 crystalGlow = vec3(0.0);
    // Fix: MaterialID is already decoded from normalData.a above, not matData.a

    //  emissive calibration: the emission -> lighting -> glow chain is
    // driven by the materials-LUT emissive_intensity column (row 2, v=0.625),
    // rescaled from the normalized LUT value. A material with intensity 0 emits
    // no glow; the glow scales LINEARLY and MONOTONICALLY with intensity so the
    // authored value maps predictably to on-screen luminance (calibration table
    // documents the transfer curve). The crystal's prismatic look is preserved
    // as the glow's color/shape; intensity only scales magnitude.
    // material LUT widened to 4 rows; row 2 = emissive (center via lutRowV).
    float emissiveIntensity = authored ? 0.0 : texture(u_materialLUT, vec2(float(MaterialID) / 255.0, lutRowV(2))).r * u_emissiveLutScale;
    if (emissiveIntensity > 0.0) {
        // Inner magical glow
        float glowPulse = sin(u_time * 2.0) * 0.3 + 0.7;
        vec3 magicColor = vec3(0.6, 0.8, 1.0) * glowPulse * 0.8;

        // Fresnel-based edge lighting
        float fresnel = pow(1.0 - max(0.0, dot(V, Normal)), 3.0);
        vec3 edgeGlow = vec3(0.4, 0.7, 1.0) * fresnel * 1.5;

        // Prismatic dispersion effect
        float dispersion = sin(u_time * 1.5 + FragPos.x * 0.1 + FragPos.z * 0.15);
        vec3 prismColors = vec3(
            0.8 + 0.4 * sin(dispersion),
            0.6 + 0.4 * sin(dispersion + 2.0),
            1.0 + 0.2 * sin(dispersion + 4.0)
        );

        // Energy field around crystals
        float energyField = abs(sin(u_time * 3.0 + length(FragPos) * 0.05)) * 0.3;

        crystalGlow = magicColor + edgeGlow + prismColors * energyField * 0.2;
        // Linear, monotonic scale by authored emissive_intensity (the old fixed
        // 1.5 HDR boost is now intensity 1.0 -> 1.5x; transfer curve documented).
        crystalGlow *= 1.5 * emissiveIntensity;
    }

    // Aetheric emissive tap. Sample the field at the fragment's world
    // XZ (FragPos is world-space here, as the crystal glow above uses it) and add
    // an additive glow. uv outside [0,1] (beyond the streamed grid) contributes
    // nothing. Fully gated by u_aetherActive so the default path is unchanged.
    vec3 aetherGlow = vec3(0.0);
    float aetherLocal = 0.0; // Shared with the material modulation below.
    if (u_aetherActive > 0.5) {
        vec2 auv = (FragPos.xz - u_aetherFieldWorldOrigin) * u_aetherFieldInvWorldSpan;
        if (auv.x >= 0.0 && auv.x <= 1.0 && auv.y >= 0.0 && auv.y <= 1.0) {
            float aether = max(0.0, texture(u_aetherField, auv).r);
            aetherLocal = aether;
            // polarity tint (dual RG32F tap only). Inactive -> the
            // glow color passes through untouched (pixel-identical).
            vec3 glowColor = u_aetherGlowColor;
            if (u_aetherPolarityActive > 0.5) {
                float pol = clamp(texture(u_aetherField, auv).g, -1.0, 1.0);
                vec3 pole = pol >= 0.0 ? u_aetherPolarityColorPos: u_aetherPolarityColorNeg;
                glowColor = mix(glowColor, pole, abs(pol));
            }
            // Ordinary terrain and trees do not emit. Applying this field to every
            // surface washes the streamed region white/cyan and hides its materials.
            float response = clamp(emissiveIntensity, 0.0, 1.0);
            aetherGlow = aether * glowColor * u_aetherGlowIntensity * response;
        }
    }

    //  ( -6): the local aether modulates emissive
    // MATERIALS (the crystal glow) multiplicatively. Modulation 0.0 (default)
    // multiplies by exactly 1.0 -> pixel-identical; increasing it can only
    // raise the emissive term (aetherLocal >= 0), so the probe luminance is
    // monotonic non-decreasing (the RenderSmokeTest contract).
    crystalGlow *= (1.0 + aetherLocal * u_aetherMaterialModulation);

    // --- Final Color Composition ---
    // Preserve the existing ambient diffuse calibration. The sky input is
    // irradiance, but this legacy diffuse weight has no Lambertian 1/PI factor;
    // recalibrating the entire lighting chain is a separate change.
    float NdotV_amb = max(dot(Normal, V), 0.0);
    vec3 F_amb = fresnelSchlickRoughness(NdotV_amb, F0, Roughness);
    vec3 kD_amb = (vec3(1.0) - F_amb) * (1.0 - Metallic);
    //  realistic lighting: HEMISPHERIC ambient instead of a flat fill that
    // washed every face equally (the "flat / underwater" look). Up-facing surfaces
    // receive the full sky irradiance; down/side faces fade to a dimmer, warmer
    // ground-bounce term. This gives slopes, creases and undersides real form and
    // lets non-sun-facing geometry read darker, restoring directional contrast.
    float hemi = clamp(0.5 + 0.5 * Normal.y, 0.0, 1.0); // 1 = up (sky), 0 = down
    vec3 groundBounce = u_skyAmbientColor * vec3(0.32, 0.29, 0.25); // dim, warm
    vec3 hemiAmbient = mix(groundBounce, u_skyAmbientColor, hemi);
    vec3 diffuseLight = hemiAmbient;
    if (leaf && u_staticStudio == 0) {
        // A flipped leaf normal sees only ground bounce. Transmit some of the
        // opposite hemisphere during twilight and moonlight, before AO and
        // cave visibility. The starlight floor is below the transition.
        float lowSun = 1.0 - smoothstep(0.0, 0.15, -u_sun.direction.y);
        float skyFill = lowSun * smoothstep(0.02, 0.12, dot(u_skyAmbientColor, lumaWeights));
        float back = leafTransmission * max(-Normal.y, 0.0) * skyFill;
        diffuseLight += back * (u_skyAmbientColor - groundBounce);
    }
    // For natural surfaces temper the blue of the incident sky at constant
    // irradiance luminance, keeping the soil and grass reflectances distinct.
    vec3 adapted = (terrain || leaf) ? kD_amb * Albedo * dot(diffuseLight, lumaWeights)
                                     : kD_amb * greyAlbedo * diffuseLight;
    vec3 ambientDiffuse = mix(kD_amb * Albedo * diffuseLight, adapted,
        kMoonAlbedoDesaturation * moonAmbientWeight * float(u_staticStudio == 0));
    // Moonlit sand and rock reach the filmic shoulder in daylight, so a
    // fixed fill makes them too bright relative to their daytime appearance.
    // Roll off only reflected diffuse sky light over the first degree below
    // astronomical twilight (sin 18 to sin 19). Leave the lunar key, glints
    // and local lights alone. A full-moon 18% grey card stays below the knee.
    if (u_staticStudio == 0 && moonAmbientWeight > 0.0) {
        float night = smoothstep(0.309017, 0.325568, u_sun.direction.y);
        float fill = dot(ambientDiffuse, vec3(0.2126, 0.7152, 0.0722));
        const float knee = 0.032;
        // Unit slope at the knee, approaching twice the knee at high fill.
        float excess = 1.0 - knee / max(fill, knee);
        ambientDiffuse *= 1.0 - night * excess * excess;
    }
    // Recover incident radiance from the PI-scaled sky irradiance and apply the
    // integrated rough-surface response. Pointwise Fresnel overstates grazing
    // reflections and previously turned brown soil purple under the cool sky.
    vec3 incident = hemiAmbient / PI;
    vec3 sky = hemiAmbient;
    float width = Roughness;
    vec3 reflection = reflect(-V, Normal);
    if (finish.kind != 0) {
        // Reflect the two hemispheres for smooth surfaces. Spread the
        // direction back toward the normal as the lobe broadens.
        float reflected = clamp(.5 + .5 * reflection.y, 0.0, 1.0);
        if (finish.kind == BRUSHED) {
            float tangentAlpha = mix(a, 1.0, finish.layer.w * finish.layer.w);
            width = sqrt((a + tangentAlpha) * .5);
        }
        sky = mix(groundBounce, u_skyAmbientColor, reflected);
        incident = mix(sky, hemiAmbient, width * width) / PI;
    }
    if (u_studioReflections != 0)
        incident += Metallic * studioRadiance(reflection, width);
    vec3 baseF0 = finish.kind == PEARL ? filmReflectance(F0,NdotV_amb,Metallic) : F0;
    vec3 ambientSpecular = environmentBrdf(NdotV_amb,baseF0,width) * incident;
    if (finish.kind != 0) {
        if (finish.kind == COAT) {
            float rough = max(finish.layer.y,.05);
            float weight = finish.layer.x * environmentBrdf(NdotV_amb,vec3(.04),rough).r;
            ambientDiffuse *= 1.0 - weight;
            ambientSpecular = mix(ambientSpecular, mix(sky,hemiAmbient,rough*rough)/PI, weight);
        } else if (finish.kind == SHEEN) {
            float base = 1.0 - sheenCoverage(NdotV_amb);
            float peak = max(max(finish.layer.r,finish.layer.g),finish.layer.b);
            ambientDiffuse *= base;
            ambientSpecular = ambientSpecular * base
                + finish.layer.rgb * ((1.0-base)/max(peak,.001)) * hemiAmbient / PI;
        } else if (finish.kind == THIN || finish.kind == SUBSURFACE) {
            vec3 opposite = mix(u_skyAmbientColor, groundBounce, hemi);
            if (finish.kind == SUBSURFACE)
                ambientDiffuse = mix(ambientDiffuse, kD_amb * Albedo * opposite * finish.layer.rgb, finish.layer.a);
            else
                ambientDiffuse = mix(ambientDiffuse, kD_amb * Albedo * opposite, finish.layer.x);
        }
    }
    if (MaterialID == 200u) {
        ambientSpecular = vec3(0.0); // preserve the authored matte far-water sheet
    }
    // Long-range sky visibility: roofed-over (cave/overhang) fragments lose the
    // flat sky-ambient fill so deep interiors go near-black and any point light
    // placed there reads as a real pool of light. GATED (explicit zero disables modulation) -> the
    // skyVis multiplier is exactly 1.0 when u_caveAmbientOcclusion==0, so the
    // shipped path is pixel-identical. Applied to AMBIENT ONLY; Lo (sun/moon/
    // point) is untouched.
    float skyVis = 1.0;
    if (u_caveAmbientOcclusion > 0.5) {
        skyVis = computeSkyVisibility(viewPos, viewNormal);
    }
    // Diffuse keeps its AO. Indirect specular uses view-dependent occlusion.
    ambientSpecular *= specularOcclusion(NdotV_amb, ao, Roughness);
    vec3 ambient = (ambientDiffuse * ao + ambientSpecular) * skyVis;
    ambient *= u_ambientLook;
    if (MaterialID == 200u) {
        // The far sheet continues the live water, so it takes that shading whole.
        vec3 light = min(vec3(mix(0.06, 1.0, water_daylight(u_waterSky, u_sun.direction))),
                         u_waterLight);
        Lo = vec3(0.0);
        ambient = distant_water(V, u_sun.direction, u_sun.color, u_waterSky, light,
                                WATER_SHALLOW, WATER_DEEP, WATER_REFLECTION);
    }

    // EMISSIVE GAMEPLAY MARKERS: PlantProcgenPass beacons (creatures/foragers/food/
    // nest/crystals) pack a per-fragment emissive strength into gNormalMaterial.b
    // (0.0 for all normal geometry, so this term vanishes everywhere else). The glow
    // uses the marker's OWN albedo (already species-tinted) so each beacon glows its
    // own colour, and is faded with daylight (sunLum, computed above) so it BLAZES in
    // dark caves / at night but stays subtle in full sun.
    float markerEmissive = normalData.b;
    vec3 markerGlow = vec3(0.0);
    if (markerEmissive > 0.0) {
        float daylight = smoothstep(0.0, 0.30, sunLum);       // ~0 night -> 1 day
        float dayFade  = mix(1.0, 0.18, daylight);            // dim, never off, by day
        markerGlow = Albedo * (markerEmissive * 6.0 * dayFade);
    }

    // Alpha zero is legacy geometry. One preserves the original authored
    // factor. Only the mask, never bare ground, can receive the field gain.
    // Finish tags (256 and above) carry no glow response.
    float response = authoredSurface.a < 256.0 ? clamp(authoredSurface.a - 1.0, 0.0, 1.0) : 0.0;
    vec3 authoredGlow = authored ? authoredSurface.rgb *
        (1.0 + response * clamp(aetherLocal, 0.0, 1.0) * u_authoredModulation) : vec3(0.0);
    // StaticStore reserves tag 17 for plant masks. Only dusk controls their light.
    if (authoredSurface.a == 17.0)
        authoredGlow = authoredSurface.rgb * smoothstep(0.05, 0.30, u_sun.direction.y);
    vec3 color = ambient + Lo + crystalGlow + aetherGlow + markerGlow + authoredGlow;

#ifdef LUMIN_DIAG_CONTRIBUTIONS
    // Linear terms before exposure/grade. Material views show the values lighting uses.
    // Direct terms include BRDF/albedo and their exact shadow/cloud/transmission factors.
    // Fog and later forward/sky/shadow producers have no output here.
    vec3 diagnosticValue = vec3(0.0);
    bool diagnosticSupported = true;
    if (u_contributionMode == 12) diagnosticValue = diagnosticSun;
    else if (u_contributionMode == 13) diagnosticValue = diagnosticMoon;
    else if (u_contributionMode == 14) diagnosticValue = ambient;
    else if (u_contributionMode == 15) diagnosticValue = vec3(diagnosticShadow);
    else if (u_contributionMode == 16) diagnosticValue = vec3(ao);
    else if (u_contributionMode == 17) diagnosticValue = crystalGlow + aetherGlow + markerGlow + authoredGlow;
    else if (u_contributionMode == 19) diagnosticValue = diagnosticSpecular + ambientSpecular * skyVis;
    else if (u_contributionMode == 20) diagnosticValue = vec3(Roughness);
    else if (u_contributionMode == 21) diagnosticValue = vec3(Metallic);
    else if (u_contributionMode == 22) diagnosticValue = viewNormal * 0.5 + 0.5;
    else if (u_contributionMode == 23) diagnosticValue = Normal * 0.5 + 0.5;
    else if (u_contributionMode == 24) diagnosticValue = vec3(skyVis);
    else if (u_contributionMode == 25) diagnosticValue = vec3(materialAO);
    else if (u_contributionMode == 26) diagnosticValue = diagnosticLighting;
    else if (u_contributionMode == 34) diagnosticValue = diagnosticCascade;
    else if (u_contributionMode == 35) diagnosticValue = diagnosticShadowUv;
    else diagnosticSupported = false;
    if (dot(viewPos, viewPos) >= 1e-8 && diagnosticSupported)
        DiagnosticContribution = vec4(diagnosticValue, 1.0);
#endif
    // In addition to local surface lighting, the atmospheric pulse and bolt use a
    // FULL-SCREEN overlay (lightning_overlay.frag) drawn AFTER the skybox, so the
    // flash composites over BOTH the lit terrain and the sky. (The lighting pass
    // shades only G-buffer geometry; the skybox later overwrites sky pixels, so a
    // sky-spanning bolt injected here would be painted over.) See LightingPass.

    // Scene-linear radiance; post.frag owns the display transform and black floor.
    FragColor = vec4(color, 1.0);
}
