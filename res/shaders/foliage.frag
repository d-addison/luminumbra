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
//   2) Project the same cloud shadows as terrain in daylight. At low sun
//      distinguish diffuse sky light from the direct key under broken cloud.
//      weather_system.frag grades the composited scene for storms later.
//   3) Sun-weighted: the GREEN-hued direct sun term (albedo/PI * sunRadiance) is
//      what lifts the daytime grass; u_sunColor is pre-scaled by sun intensity/
//      transmittance on the CPU so it collapses to ~0 at night.
//   * scene-linear HDR output, like lighting_pass.frag; post.frag applies the
//     one exposure, filmic curve, grade and gamma to grass and terrain together.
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
    vec4  currClip;
    vec4  prevClip;
    flat int coverPage; // one-based cover surface page, 0 for the procedural blade
} fs_in;

uniform vec2  u_renderSize;
uniform vec3  u_sunDirection;  // direction the sunlight travels
uniform vec3  u_sunColor;      // CPU-side: already scaled by sun intensity/transmittance
uniform float u_sunIntensity;  // [0,1] sun-up factor (0 at night)
uniform vec3  u_ambientColor;  // == u_skyAmbientColor (already PI-scaled)

// Same ray travel direction as the deferred key and night cascades.
uniform vec3  u_moonDir;
uniform vec3  u_moonRadiance;   // includes horizon attenuation
uniform float u_moonIllum;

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

// Cover surface (kit ground cover). Pages are layers of three arrays with one
// shared side. A page is three vec4 in u_coverPage, in this order:
//   [0] transmitted tint rgb, transmitted_light     (same meaning as a tree leaf)
//   [1] back tint rgb, alpha cut-off
//   [2] x: 1 when thickness is in the ORM alpha, y: 1 when the back is drawn,
//       z: 1 when the page is bound (a draw with no maps keeps the plain blade)
// Page 0 (no surface) never reads any of this, so older kits draw as before.
const int COVER_PAGES = 16;
uniform vec4 u_coverPage[COVER_PAGES * 3];
uniform sampler2DArray u_coverColor;  // sRGB colour, alpha is the leaf cut-out
uniform sampler2DArray u_coverNormal; // tangent-space (OpenGL) normal, card frame
uniform sampler2DArray u_coverOrm;    // occlusion, roughness, metallic, thickness
uniform float u_snowCover = 0.0;      // settled snow, 0 to 1 (stops leaf light)

layout (location = 0) out vec4 FragColor;
layout (location = 1) out vec2 gMotionVector;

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

// Same filtered cosines as scatterCosine in lighting_pass.frag, so a cover leaf
// and a tree leaf spread light over the same angles.
float scatterCosine(float cosine, float offset) {
    const float width = .45;
    float x = cosine + offset;
    float shoulder = max(width - abs(x), 0.0);
    float filtered = max(x, 0.0) + shoulder * shoulder / (4.0 * width);
    return filtered / ((1.0 + offset) * (1.0 + offset) + width * width / 3.0);
}

// Cut-out coverage that does not shrink in the small mips. A blurred alpha keeps
// its cut-off contour where the full-size edge was, so measuring the distance to
// that contour in screen space (rather than comparing the raw alpha) holds the
// leaf's coverage at any mip and still anti-aliases the edge.
float coverCoverage(float a, float cutoff) {
    float width = max(fwidth(a), 1.0 / 128.0);
    return clamp((a - cutoff) / width + 0.5, 0.0, 1.0);
}

uniform vec3 u_cameraPos;
void main() {
    int page = fs_in.coverPage;
    if (page > 0 && u_coverPage[(min(page, COVER_PAGES) - 1) * 3 + 2].z < 0.5)
        page = 0;
    vec3 albedo = fs_in.color.rgb;
    vec3 N = normalize(fs_in.worldNormal);
    vec3 leafNormal = N;   // The card or leaf surface normal, facing the viewer.
    float leafShare = 0.0; // Light that crosses the leaf, as in g_buffer.frag.
    vec3 leafTint = vec3(1.0);
    float alpha;
    float cardOcclusion = 1.0;
    if (page > 0) {
        int at = (min(page, COVER_PAGES) - 1) * 3;
        vec4 light = u_coverPage[at], back = u_coverPage[at + 1], flags = u_coverPage[at + 2];
        // The image rows run top down, the card runs root up.
        vec3 uv = vec3(fs_in.texCoord.x, 1.0 - fs_in.texCoord.y, float(page - 1));
        // Sample everything before any discard: derivatives stop at a Vulkan kill.
        vec4 texel = texture(u_coverColor, uv);
        vec3 tangent = texture(u_coverNormal, uv).xyz * 2.0 - 1.0;
        vec4 orm = texture(u_coverOrm, uv);
        float cut = coverCoverage(texel.a, back.a);
        alpha = cut * fs_in.fade;
        if (alpha < 0.02) {
            discard;
        }
        // Card frame: front normal across the card, tangent along it, up the root.
        vec3 face = normalize(vec3(N.x, 0.0, N.z));
        vec3 side = vec3(face.z, 0.0, -face.x);
        tangent.z = sqrt(max(1.0 - dot(tangent.xy, tangent.xy), 0.0));
        vec3 mapped = normalize(tangent.x * side + tangent.y * vec3(0.0, 1.0, 0.0) + tangent.z * face);
        // The back of the card is the other side of the leaf: its normal flips and
        // it may take a paler tint. Taken from the camera so both backends agree.
        bool backSide = dot(face, u_cameraPos - fs_in.worldPos) < 0.0;
        if (backSide) {
            if (flags.y < 0.5) {
                discard;
            }
            mapped = -mapped;
        }
        leafNormal = mapped;
        // Keep the up bias that lets ground cover catch the sky, around the new normal.
        N = normalize(mapped + vec3(0.0, 1.6, 0.0));
        albedo *= texel.rgb;
        if (backSide) {
            albedo *= back.rgb;
        }
        cardOcclusion = orm.r;
        float thickness = flags.x > 0.5 ? orm.a : 1.0;
        leafShare = light.a * thickness * cut;
        leafTint = light.rgb;
    } else {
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
        alpha = (1.0 - smoothstep(-edgeAA, edgeAA, silhouette)) * fs_in.fade;
        if (alpha < 0.02) {
            discard;
        }
    }

    // Base-to-tip ambient-occlusion gradient: roots in self-shadow, tips fully
    // exposed. This is a MULTIPLIER on the scene light (never additive), so it
    // only ever darkens -- it cannot make a night blade glow.
    float ao = mix(0.45, 1.0, fs_in.heightT) * cardOcclusion; // darker root, fully lit tip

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
    float directLoss = clamp(overcast + (1.0 - overcast) * coreShadow, 0.0, 1.0);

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
    // Temper the ambient hue once. The direct key has its own cool shift below.
    const float kMoonAlbedoDesaturation = 0.40;
    float moonAmbientWeight = nightFactor * clamp(u_moonIllum, 0.0, 1.0) *
        clamp(max(u_moonRadiance.r, max(u_moonRadiance.g, u_moonRadiance.b)), 0.0, 1.0);
    // Solar transmittance can vanish within a single capture step. Ease
    // exposure over astronomical twilight instead, and let the cool sky
    // temper the grass hue while the direct key is disappearing.
    float nightExposure = smoothstep(0.0, 0.32, u_sunDirection.y);
    float lowSun = 1.0 - smoothstep(0.0, 0.15, -u_sunDirection.y);
    float twilight = lowSun * (1.0 - nightExposure);
    float tint = max(kMoonAlbedoDesaturation * moonAmbientWeight, 0.40 * twilight * fs_in.color.a);
    ambient = mix(ambient, vec3(dot(albedo, LUMA)) * u_ambientColor, tint);
    // A broken cloud deck blocks the key but still scatters diffuse light.
    // Share the ground's twilight and lunar fill under up to half cover, fading
    // back to the overcast response in storms. Leave starlight and day alone.
    float skyFill = lowSun * smoothstep(0.02, 0.12, ambientLum);
    float diffuseLoss = overcast * smoothstep(0.5, 1.0, u_cloudCoverageAmount);
    float lightLoss = mix(directLoss, diffuseLoss, skyFill);
    ambient *= (1.0 - 0.9 * lightLoss);

    // (3) DIRECT SUN -- the green-hued Lambert term that lifts daytime grass and
    // collapses to ~0 at night (u_sunColor is pre-scaled CPU-side). Cloud-shadow
    // attenuated like the terrain's direct sun.
    vec3 sunRadiance = u_sunColor * SUN_IRRADIANCE_SCALE;
    // Grass overhaul: SOFTEN the direct term (x0.6). Vertical blade cards rake the sun on
    // their faces and were blowing out to bright yellow slivers (reading as fake lit decals,
    // not grass). A gentler direct + the existing green ambient keeps a believable lit-grass
    // body with bright TIPS (via the AO gradient) instead of uniform blown-out blades..
    vec3 sunLit = vec3(ndl);
    float share = leafShare;
    if (page > 0 && share > 0.0) {
        // Leaf light, g_buffer.frag and lighting_pass.frag rules: the share is the
        // authored light that crosses the leaf (times thickness and cut-out), snow
        // stops it, and what remains is the tinted cosine from the far side.
        share *= 1.0 - localSnowCover(u_snowCover, fs_in.worldPos, N.y);
        float nl = dot(leafNormal, -normalize(u_sunDirection));
        sunLit = mix(sunLit, leafTint * scatterCosine(-nl, 0.0), share);
    }
    vec3 direct = (albedo / PI) * sunRadiance * sunLit * (1.0 - directLoss) * 0.6;

    vec3 color = (ambient + direct) * ao;
    if (surface.a < 0.85) {
        vec3 V = normalize(u_cameraPos - fs_in.worldPos);
        float glint = max(dot(reflect(normalize(u_sunDirection), N), V), 0.0);
        color += (0.85 - surface.a) * 0.1 * pow(glint, 24.0) * sunRadiance * ndl
                 * (1.0 - directLoss);
    }

    // Share the deferred key's radiance and scale, including phase and elevation.
    // Dim lunar irradiance preserves ground detail without a daylight wash.
    const float kMoonKeyScale = 0.16;
    float ndlMoon = max(dot(N, -normalize(u_moonDir)), 0.0);
    // Wrap the moon Lambert a little (half-lit) so vertical blade backs aren't pure
    // black under an overhead midnight moon; keep it dim. Blade albedo and the
    // cool moon colour retain a muted green hue with a cool cast.
    vec3 moonWrap = vec3(ndlMoon * 0.7 + 0.3);
    if (page > 0 && share > 0.0) {
        float nlMoon = dot(leafNormal, -normalize(u_moonDir));
        moonWrap = mix(moonWrap, leafTint * scatterCosine(-nlMoon, 0.0), share);
    }
    vec3 moonFill = (albedo / PI) * u_moonRadiance *
                    (kMoonKeyScale * u_moonIllum * SUN_IRRADIANCE_SCALE) * moonWrap;
    float moonLuma = dot(moonFill, LUMA);
    moonFill = mix(moonFill, moonLuma * vec3(0.70, 0.80, 1.05), 0.55);
    color += moonFill * (nightFactor * ao) * (1.0 - directLoss);

    // Scene-linear radiance: the lighting target this pass blends into is linear
    // HDR, and post.frag owns the display transform and the black floor.
    FragColor = vec4(color, alpha);
    vec2 currNdc = fs_in.currClip.w > 1e-5 ? fs_in.currClip.xy / fs_in.currClip.w : vec2(0.0);
    gMotionVector = (fs_in.currClip.w > 1e-5 && fs_in.prevClip.w > 1e-5)
        ? (fs_in.prevClip.xy / fs_in.prevClip.w - currNdc) * vec2(0.5, -0.5) * u_renderSize
        : vec2(0.0);
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
