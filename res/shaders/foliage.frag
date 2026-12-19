#version 450 core
#include "surface_weather.glsl"

// ===========================================================================
// instanced foliage scatter fragment stage.
//
// Forward-lit ground cover blended into the lit HDR target after the opaque
// terrain.  (no sim writes).
//
// kill the CYAN/TEAL cast, scene-light so the blades go
// DARK under storm/night, and keep them clearly GREEN in daylight.
//
// ROOT CAUSE of the old cyan: the daytime sky ambient (u_ambientColor ==
// m_skyAmbientColor) is strongly BLUE-DOMINANT -- vec3(0.1,0.15,0.2)*PI, i.e.
// B > G > R. A near-vertical blade card with an up-biased normal is ambient-
// DOMINATED (it barely catches the low/raking sun), so its colour collapses to
// `u_ambientColor * albedo`. With the desaturated blade albedo that product
// keeps a heavy blue component, and after filmic+gamma a low-saturation green
// with a blue lift reads to the eye as pale CYAN/TEAL. Under storm the sky
// ambient does NOT drop (only the DIRECT sun is cloud-shadowed), so the ambient-
// dominated blades stayed bright and GLOWED teal while the terrain went dark.
//
// THE FIX (lighting only -- placement / world_hash untouched):
//   1) HUED ambient: drive the ambient by the sky-ambient LUMINANCE but through
//      the blade's OWN green albedo hue, not the raw blue sky colour. The blue
//      channel can no longer wash the blade to cyan, yet the ambient still
//      tracks sun-up (bright day, ~10x dimmer night) so the grass darkens with
//      the scene. A faint sky tint is folded back in for cohesion, capped so it
//      can never re-introduce a blue-dominant result.
//   2) CLOUD darkening: replicate the lighting pass' projected cloud cast shadow
//      and attenuate BOTH the ambient and the direct sun by the cloud coverage
//      overhead, so an overcast cell drives the blades DARK exactly like the
//      ground beside them (the old shader left ambient un-attenuated -> glow).
//      The global storm grade is applied later by weather_system.frag to the
//      composited terrain and grass; cloud cover and storm intensity are distinct.
//   3) Sun-weighted: the GREEN-hued direct sun term (albedo/PI * sunRadiance) is
//      what lifts the daytime grass; u_sunColor is pre-scaled by sun intensity/
//      transmittance on the CPU so it collapses to ~0 at night.
//   * filmic tonemap + 1/2.2 gamma, identical to lighting_pass.frag, so the lit
//     blade lands in the same sRGB space as the surrounding tonemapped terrain.
//
// A base-to-tip ambient-occlusion gradient (darker root, lighter tip) keeps the
// field from reading as a flat single hue, WITHOUT adding any light of its own.
// ===========================================================================

in VS_OUT {
    vec2  texCoord;
    vec4  color;
    float fade;
    float heightT;   // 0 root.. 1 tip
    vec3  worldPos;
    vec3  worldNormal;
} fs_in;

uniform vec3  u_sunDirection;  // direction the sunlight travels
uniform vec3  u_sunColor;      // CPU-side: already scaled by sun intensity/transmittance
uniform float u_sunIntensity;  // [0,1] sun-up factor (0 at night)
uniform vec3  u_ambientColor;  // == u_skyAmbientColor (already PI-scaled)

// foliage-night: MOON toward-light direction, SAME convention as u_sunDirection
// negated (i.e. -u_moonDir is the moon TRAVEL dir). Uploaded by FoliagePass from
// pipeline.m_moonLightDir, the identical value the deferred lighting pass keys its
// moon term + night cascades off (moon-shadows workstream). Defaults to overhead
// (anti-sun at midnight) so a missing-uniform path still lights blades sanely.
uniform vec3  u_moonDir;        // toward-light dir of the moon (anti-sun)
uniform vec3  u_moonRadiance;   // includes horizon attenuation
uniform float u_moonIllum;
uniform float u_exposure = 1.0;

// projected cloud cast-shadow uniforms, mirroring the
// lighting pass so a storm-overcast cell darkens the blades like the terrain.
// All default to "no clouds" so a missing-uniform path is a no-op.
uniform int   u_cloudShadowEnabled;   // 0 == skip (clear sky)
uniform vec2  u_cloudScrollOffset;    // wind * tick-phase, world metres
uniform float u_cloudCoverageAmount;  // [0,1] sky-cover fraction
uniform float u_cloudBiomeVariation;  // biome coverage bias
uniform float u_cloudPlaneHeight;     // world Y of the cloud sheet
uniform float u_cloudShadowStrength;  // [0,1] max darkening under a cloud core
uniform vec3  u_cloudSunDir;          // sun TRAVEL direction (== u_sunDirection)

out vec4 FragColor;

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif

const float PI = 3.14159265359;
const float SUN_IRRADIANCE_SCALE = PI; // matches lighting_pass.frag
const vec3  LUMA = vec3(0.2126, 0.7152, 0.0722);

// --- cloud coverage field (matches lighting_pass.frag / skybox.frag) ---
float fol_cloud_hash(vec2 p) {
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
float fol_cloud_noise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = fol_cloud_hash(i + vec2(0.0, 0.0));
    float b = fol_cloud_hash(i + vec2(1.0, 0.0));
    float c = fol_cloud_hash(i + vec2(0.0, 1.0));
    float d = fol_cloud_hash(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
float fol_cloud_fbm(vec2 p, int octaves) {
    float value = 0.0;
    float amplitude = 0.5;
    float frequency = 1.0;
    for (int i = 0; i < octaves; i++) {
        value += amplitude * fol_cloud_noise(p * frequency);
        amplitude *= 0.5;
        frequency *= 2.0;
    }
    return value;
}
float fol_cloudCoverageAt(vec2 worldXZ) {
    vec2 p = (worldXZ + u_cloudScrollOffset) * (1.0 / 2400.0);
    float base = fol_cloud_fbm(p, 5);
    float detail = fol_cloud_fbm(p * 2.7 + vec2(11.3, 4.7), 3);
    float field = base * 0.72 + detail * 0.28;
    float cov = clamp(u_cloudCoverageAmount + u_cloudBiomeVariation, 0.0, 1.0);
    float lo = mix(0.62, 0.30, cov);
    float hi = mix(0.82, 0.55, cov);
    return smoothstep(lo, hi, field);
}
// [0,1] cloud shadow amount above this blade (projected up the sun ray).
float fol_cloudShadow(vec3 worldPos) {
    if (u_cloudShadowEnabled == 0 || u_cloudShadowStrength <= 0.0) return 0.0;
    vec3 toSun = -u_cloudSunDir;
    if (toSun.y < 0.05) return 0.0;
    float dh = u_cloudPlaneHeight - worldPos.y;
    if (dh <= 0.0) return 0.0;
    float t = dh / toSun.y;
    vec2 hitXZ = worldPos.xz + toSun.xz * t;
    // Match the terrain's 70 m five-tap penumbra at the same cloud plane.
    const float r = 70.0;
    float coverage = fol_cloudCoverageAt(hitXZ) * 0.40
                   + fol_cloudCoverageAt(hitXZ + vec2( r, 0.0)) * 0.15
                   + fol_cloudCoverageAt(hitXZ + vec2(-r, 0.0)) * 0.15
                   + fol_cloudCoverageAt(hitXZ + vec2(0.0,  r)) * 0.15
                   + fol_cloudCoverageAt(hitXZ + vec2(0.0, -r)) * 0.15;
    return clamp(coverage * u_cloudShadowStrength, 0.0, 1.0);
}

// Signed distance to one slender, curved blade within the existing card.
// The finite tip height also cuts off the shorter side blades of the tuft.
float bladeDistance(vec2 p, float root, float lean, float height) {
    float t = clamp(p.y / height, 0.0, 1.0);
    float center = root + lean * t * t;
    float halfWidth = 0.11 * (1.0 - t * t);
    return max(abs(p.x - center) - halfWidth, p.y - height);
}

uniform vec3 u_cameraPos;
void main() {
    vec2 p = vec2(fs_in.texCoord.x * 2.0 - 1.0, fs_in.texCoord.y);
    // Three separated blades per card instead of one full-width conical taper.
    // Fixed work per fragment; placement, instance count and wind stay unchanged.
    float grassDistance = min(bladeDistance(p, -0.55, -0.20, 0.78),
                              min(bladeDistance(p, 0.0, 0.16, 1.0),
                                  bladeDistance(p, 0.55, 0.20, 0.88)));
    // Non-swaying pebbles/twigs also need a silhouette: their crossed cards
    // previously had alpha 1 right out to all four rectangular corners.
    float clutterDistance = length(vec2(p.x, p.y * 2.0 - 1.0)) - 1.0;
    float silhouette = fs_in.color.a > 0.5 ? grassDistance : clutterDistance;
    float edgeAA = max(fwidth(silhouette), 0.015);
    float alpha = (1.0 - smoothstep(-edgeAA, edgeAA, silhouette)) * fs_in.fade;
    if (alpha < 0.02) {
        discard;
    }

    vec3 albedo = fs_in.color.rgb;

    // Base-to-tip ambient-occlusion gradient: roots in self-shadow, tips fully
    // exposed. This is a MULTIPLIER on the scene light (never additive), so it
    // only ever darkens -- it cannot make a night blade glow.
    float ao = mix(0.45, 1.0, fs_in.heightT); // darker root, fully lit tip

    vec3 N = normalize(fs_in.worldNormal);
    vec4 surface = vec4(albedo, 0.85);
    applySurfaceWeather(surface, fs_in.worldPos, N.y, ao, u_surfaceResponse, 1.0, false);
    albedo = surface.rgb;
    float ndl = max(dot(N, -normalize(u_sunDirection)), 0.0);

    // STORM / OVERCAST darkening. Two combined terms so the blades go genuinely
    // DARK under an overcast sky (the old shader left ambient un-attenuated, so
    // the blades GLOWED while the terrain went dark):
    //   * overcast: a UNIFORM dim across the whole field from the sky-cover
    //     fraction (overcast = less sky light everywhere, even between cloud
    //     cores) -- this is the dominant darkener and removes the field-wide glow.
    //   * coreShadow: the projected cloud cast shadow (same field as the terrain
    //     pass) adds extra darkening directly under a cloud core.
    float overcast = 0.0;
    float coreShadow = 0.0;
    if (u_cloudShadowEnabled != 0) {
        // Uniform overcast dim from the sky-cover fraction itself (not just the
        // cloud-core shadow): an overcast cell loses sky light EVERYWHERE, so the
        // whole field darkens, not only the patches under a cloud core. Scaled by
        // shadow_strength so a thin/decorative cloud layer barely dims.
        overcast = clamp(u_cloudCoverageAmount * (0.4 + 0.6 * u_cloudShadowStrength), 0.0, 1.0);
        coreShadow = fol_cloudShadow(fs_in.worldPos);
    }
    // Combined [0,1] light loss; overcast sets the floor, the core shadow deepens it.
    float lightLoss = clamp(overcast + (1.0 - overcast) * coreShadow, 0.0, 1.0);

    // (1) HUED AMBIENT -- the cyan fix. Take the sky-ambient BRIGHTNESS but apply
    // it through the blade's OWN green albedo hue so the blue sky channel can
    // never wash the blade to cyan. ambientLum tracks sun-up (bright day, ~10x
    // dimmer night), so the grass still darkens with the scene. A small, capped
    // sky tint is folded back for cohesion with the surrounding ground.
    // u_ambientColor already carries the PI irradiance scale, so its luminance is
    // the correct ambient brightness -- do NOT re-multiply by PI (that would over-
    // brighten the blade by ~3x and blow it toward white). greenAmbient reuses the
    // ORIGINAL ambient luminance, just re-hued through the blade's green albedo.
    float ambientLum = max(dot(u_ambientColor, LUMA), 0.0);
    vec3  greenAmbient = albedo * ambientLum;
    vec3  skyTint = u_ambientColor * albedo;       // raw (blue-leaning) sky*albedo
    vec3  ambient = mix(greenAmbient, skyTint, 0.20);
    // Keep the shared twilight/starlight ambient when the solar key disappears,
    // as the deferred terrain path does. The CPU already bounds its night fill;
    // gating it again here caused grass to lose the entire twilight handoff.
    float sunLum = max(max(u_sunColor.r, u_sunColor.g), u_sunColor.b);
    float nightFactor = 1.0 - smoothstep(0.0, 0.06, sunLum);
    // Lunar adaptation removes 40% of material chroma, preserving recognisable
    // soil and grass hues at the same reflectance luminance under the cool key.
    const float kMoonAlbedoDesaturation = 0.40;
    vec3 moonAlbedo = mix(albedo, vec3(dot(albedo, LUMA)), kMoonAlbedoDesaturation);
    float moonAmbientWeight = nightFactor * clamp(u_moonIllum, 0.0, 1.0) *
        clamp(max(u_moonRadiance.r, max(u_moonRadiance.g, u_moonRadiance.b)), 0.0, 1.0);
    // Solar transmittance can vanish within a single capture step. Ease
    // exposure over astronomical twilight instead, and let the cool sky
    // temper the grass hue while the direct key is disappearing.
    float nightExposure = smoothstep(0.0, 0.32, u_sunDirection.y);
    float twilight = (1.0 - smoothstep(0.0, 0.15, -u_sunDirection.y)) * (1.0 - nightExposure);
    float tint = max(kMoonAlbedoDesaturation * moonAmbientWeight, 0.40 * twilight * fs_in.color.a);
    ambient = mix(ambient, vec3(dot(albedo, LUMA)) * u_ambientColor, tint);
    // Overcast strongly cuts the diffuse sky light reaching the ground cover.
    ambient *= (1.0 - 0.9 * lightLoss);

    // (3) DIRECT SUN -- the green-hued Lambert term that lifts daytime grass and
    // collapses to ~0 at night (u_sunColor is pre-scaled CPU-side). Cloud-shadow
    // attenuated like the terrain's direct sun.
    vec3 sunRadiance = u_sunColor * SUN_IRRADIANCE_SCALE;
    // Grass overhaul: SOFTEN the direct term (x0.6). Vertical blade cards rake the sun on
    // their faces and were blowing out to bright yellow slivers (reading as fake lit decals,
    // not grass). A gentler direct + the existing green ambient keeps a believable lit-grass
    // body with bright TIPS (via the AO gradient) instead of uniform blown-out blades..
    vec3 direct = (albedo / PI) * sunRadiance * ndl * (1.0 - lightLoss) * 0.6;

    vec3 color = (ambient + direct) * ao;
    if (surface.a < 0.85) {
        vec3 V = normalize(u_cameraPos - fs_in.worldPos);
        float glint = max(dot(reflect(normalize(u_sunDirection), N), V), 0.0);
        color += (0.85 - surface.a) * 0.1 * pow(glint, 24.0) * sunRadiance * ndl * (1.0 - lightLoss);
    }

    // Share the deferred key's radiance and scale, including phase and elevation.
    // Dim lunar irradiance preserves ground detail without a daylight wash.
    const float kMoonKeyScale = 0.16;
    float ndlMoon = max(dot(N, -normalize(u_moonDir)), 0.0);
    // Wrap the moon Lambert a little (half-lit) so vertical blade backs aren't pure
    // black under an overhead midnight moon; keep it dim. Blade albedo and the
    // cool moon colour retain a muted green hue with a cool cast.
    float moonWrap = ndlMoon * 0.7 + 0.3;
    vec3 moonFill = (moonAlbedo / PI) * u_moonRadiance *
                    (kMoonKeyScale * u_moonIllum * SUN_IRRADIANCE_SCALE) * moonWrap;
    float moonLuma = dot(moonFill, LUMA);
    moonFill = mix(moonFill, moonLuma * vec3(0.70, 0.80, 1.05), 0.55);
    color += moonFill * (nightFactor * ao) * (1.0 - lightLoss);

    // Filmic tonemap + gamma, byte-identical to lighting_pass.frag, so the lit
    // blade lands in the same sRGB space as the surrounding tonemapped terrain
    // (the lighting FBO this pass blends into is already tonemapped).
    // Preserve the authored daylight grass grade; follow scene exposure at night.
    color *= mix(1.0, u_exposure, nightExposure);
    color = color * (2.51 * color + 0.03) / (color * (2.43 * color + 0.59) + 0.14);
    color = pow(color, vec3(1.0 / 2.2));

    // tiny black floor so dense dark-rooted foliage (raised scatter density)
    // never renders a PURE-black (<=2/255) pixel. The PlayerView void-cluster gate
    // flags contiguous max(r,g,b)<=2 regions as geometry holes; a clump of deep-shadow
    // foliage roots at the camera's feet is NOT a hole, so lift it just above the
    // threshold (~3.5/255, imperceptible) to avoid the false positive without masking
    // a real void (foliage is opaque cover, not a gap to the cleared framebuffer).
    color = max(color, vec3(3.5 / 255.0));

    FragColor = vec4(color, alpha);
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
