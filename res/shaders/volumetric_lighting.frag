#version 450 core
#include "far_world_position.glsl"
layout (location = 0) out vec4 FragColor;
layout (location = 1) out float outReactive;
layout (location = 2) out float outComposition;

in vec2 TexCoords;

// ANALYTIC aerial-perspective (distance fog) term.
//
// This previously-dormant shader is now wired as the aerial-perspective pass
// (RenderPipeline::execute_aerial_pass). It is a CHEAP per-pixel ANALYTIC term
// (no raymarch loop, no froxel volume -- regression contract scope stop): a single
// exponential extinction over view distance whose in-scatter color comes from
// the SAME sky scattering as the dome (the sky-view + transmittance LUTs), so
// distance fog, sky, sun and ambient share one transmittance and the low-sun
// palette stays coherent. Output composites the aerial haze OVER the lit scene
// via standard SRC_ALPHA / ONE_MINUS_SRC_ALPHA blending (alpha = fog).

uniform sampler2D gDepth;      // scene depth

// Sky scattering LUTs (shared with the skybox dome).
uniform sampler2D u_skyViewLut;        // 192x108 sky dome radiance
uniform sampler2D u_transmittanceLut;  // 256x64 transmittance

uniform mat4 u_inverseView;
uniform mat4 u_inverseProjection;
uniform vec3 u_viewPos;
uniform vec3 u_sunDirection;   // TOWARD-sun unit vector (sun disc convention)
uniform float u_sunCosZenith;  // dot(sunDir, up)
uniform float u_skyDayFactor;  // night-darkening envelope (matches the dome)

// Aerial-perspective tuning. Distance at which fog reaches ~63% opacity scales
// inversely with this; kept modest so near terrain stays clear and only the
// far field hazes (the FarLodHorizon sky-ratio premise is unaffected).
uniform float u_aerialDensity = 0.00045;
uniform float u_aerialMaxDistance = 1600.0;
// The artist's scatter control scales both the sky sample and the diffuse veil.
#define DEFAULT_INSCATTER_STRENGTH 60.0
uniform float u_inscatterStrength = DEFAULT_INSCATTER_STRENGTH;
// Sky in-scatter shares the dome's exposure exemption: post.frag multiplies by
// this value, so the veil colour divides it out and meets the dome at the horizon.
uniform float u_displayExposure = 1.0;
uniform float u_atmosphereWarmth = 1.0;
uniform float u_stormIntensity = 0.0;
// VALLEY / GROUND FOG: a ground-hugging mist layer that pools in low terrain and
// fades with altitude, so valleys fill with morning/evening mist while hilltops
// stay clear. Defaulted (C++ need not set them); stronger at low sun (dawn/dusk).
uniform float u_groundFogDensity = 0.0022; // extinction per metre in the full layer
uniform float u_fogHeight = 26.0;          // world Y where the mist top fades out
uniform float u_fogThickness = 18.0;       // metres of vertical falloff to the top

// UNDERWATER: when the camera is submerged this pass becomes a murky-water volume
// instead of atmospheric haze — a blue-green tint thickening with view distance
// (limited visibility), applied over EVERYTHING including the surface/sky above.
uniform float u_underwater = 0.0;             // 1.0 when the camera is below a water surface
uniform vec3  u_underwaterTint = vec3(0.04, 0.18, 0.26);
uniform float u_underwaterVisibility = 26.0;  // metres to near-full murk

//  froxel volumetrics: the integrated froxel media volume — rgb = the
// accumulated in-scatter (HDR-linear) in front of a given depth, a = the
// transmittance to it. Mode 0 (default) skips the sampling: byte-identical to
// the pre-froxel analytic-only render. Slice mapping mirrors FroxelGrid.h.
uniform int u_volumetricMode = 0;
uniform sampler3D u_froxelIntegrated;
const float FROXEL_NEAR = 0.5;
const float FROXEL_FAR = 160.0;

const float PI = 3.14159265359;

vec3 worldPositionFromDepth(vec2 uv, float depth) {
    float z = depth; // reversed-Z already uses [0,1] clip depth
    vec4 clip = vec4(uv * 2.0 - 1.0, z, 1.0);
    vec4 viewSpace = u_inverseProjection * clip;
    viewSpace /= viewSpace.w;
    vec4 world = u_inverseView * viewSpace;
    return world.xyz;
}

// Sample the sky-view LUT in the view direction so the in-scatter color matches
// the warm low-sun horizon the dome shows.
vec3 sampleSkyInscatter(vec3 viewDir) {
    // This LUT is integrated from ground level; downward rays hit the planet
    // almost immediately and carry no air radiance. Use its horizon air colour
    // for downward aerial perspective instead of turning distant land black.
    float cosV = clamp(viewDir.y, 0.02, 1.0);
    float zenith = acos(cosV);              // 0 = up, pi = down
    vec2 vh = normalize(vec2(viewDir.x, viewDir.z) + 1e-5);
    vec2 sh = normalize(vec2(u_sunDirection.x, u_sunDirection.z) + 1e-5);
    float az = acos(clamp(dot(vh, sh), -1.0, 1.0));   // [0, pi]
    float u = az / (2.0 * PI);
    float v = clamp(zenith / PI, 0.0, 1.0);
    return texture(u_skyViewLut, vec2(u, v)).rgb;
}

// Transmittance toward the sun (ground viewer), the warm aerial hue shared with
// the skybox dome grade.
vec3 sunTransmittance(float cosZenith) {
    float u = clamp((cosZenith + 1.0) * 0.5, 0.0, 1.0);
    return texture(u_transmittanceLut, vec2(u, 0.0)).rgb;
}

// Largest channel gain the warm sun-path tint may apply to the in-scatter.
const float WARM_TINT_MAX_GAIN = 1.5;
// Keep the daylight diffuse ceiling for distant ground contrast. At sunset
// the thinner valley layer can carry more of the coloured horizon light.
const float MIST_RADIANCE = 0.35;
const float DUSK_MIST_RADIANCE = 0.55;

// Full below the layer, then exponential falloff rescaled to reach zero at
// the top. Integrate only the portion of the ray inside each interval, so a
// glimpse of the valley floor from a high ridge cannot fog the entire ray.
float meanValleyDensity(float eyeY, float endY) {
    float thickness = max(u_fogThickness, 1.0);
    float bottom = u_fogHeight - thickness;
    float h0 = (min(eyeY, endY) - bottom) / thickness;
    float h1 = (max(eyeY, endY) - bottom) / thickness;
    if (h0 >= 1.0) return 0.0;
    if (h1 <= 0.0) return 1.0;

    const float top = exp(-1.0);
    float dh = h1 - h0;
    if (dh < 0.001) {
        // Horizontal limit avoids cancellation between almost equal exponentials.
        float h = clamp(0.5 * (h0 + h1), 0.0, 1.0);
        return (exp(-h) - top) / (1.0 - top);
    }
    float full = max(-h0, 0.0);
    h0 = max(h0, 0.0);
    h1 = min(h1, 1.0);
    float column = (exp(-h0) - exp(-h1) - top * (h1 - h0)) / (1.0 - top);
    return clamp((full + column) / dh, 0.0, 1.0);
}

// The mist may desaturate the veil, but cannot add illumination.
// Preserve the authored day colour whenever the sky can actually light it.
vec3 litValleyMist(vec3 inscatter, vec3 hue) {
    const vec3 weights = vec3(0.2126, 0.7152, 0.0722);
    vec3 pale = mix(vec3(0.82, 0.84, 0.90), hue, 0.35);
    float illumination = max(dot(inscatter, weights), 0.0);
    return pale * min(MIST_RADIANCE, illumination / max(dot(pale, weights), 1e-4));
}

// Thin haze over land shares the valley layer's diffuse light scale. Otherwise
// leaving the mist replaces a muted source with the full HDR horizon, even when
// the optical depth barely changes. Keep dim light and the twilight palette.
vec3 daylightHaze(vec3 inscatter, vec3 hue, float warmth) {
    float gain = max(u_inscatterStrength, 0.0) / DEFAULT_INSCATTER_STRENGTH;
    float diffuse = MIST_RADIANCE * gain;
    float light = dot(inscatter, vec3(0.2126, 0.7152, 0.0722));
    if (light <= diffuse || diffuse <= 0.0) {
        return inscatter;
    }

    // Use the daytime takeover of TwilightAmbientWeight in ExposureModel.h.
    // As the directional light exceeds the diffuse scale, give the excess
    // fraction of the warm tint the same pale hue as the mist. At zero warmth
    // keep the original sky chromaticity.
    float daylight = smoothstep(0.10, 0.30, u_sunCosZenith);
    float retained = diffuse / mix(diffuse, light, daylight);
    // Evaluate the palette at reference strength so gain is applied only once.
    vec3 pale = litValleyMist(inscatter / gain, hue) * gain;
    return mix(inscatter * retained, pale, (1.0 - retained) * warmth);
}

// Extinction without illumination paints black over already-lit ground. Fade
// opacity with the SAME sky radiance that lights both distance haze and mist;
// these bounds are HDR radiance, before filmic mapping. Zero radiance is neutral,
// before composition and the mandatory Ladder fade. Day radiance is unchanged.
float aerialLitOpacity(float skyLuminance) {
    return smoothstep(0.01, 0.08, skyLuminance);
}

// Mirrors FarWorldFog.h, including the two historical caps. Output stays linear.
float aerialOuterFade(float rayDistance, float outerRadius) {
    return 1.0 - smoothstep(0.9 * outerRadius, outerRadius, rayDistance);
}

vec4 composeFinalFog(float analyticFog, vec3 inscatter, bool froxelOn,
                     vec4 fx, float rawRayDistance, bool ladder) {
    float fog = min(analyticFog, 0.94);
    if (froxelOn) {
        vec3 fxL = fx.rgb;
        float fxFog = clamp(1.0 - fx.a, 0.0, 1.0);
        vec3 blended_num = inscatter * fog * fx.a + fxL * fxFog;
        float outFog = clamp(fog * fx.a + fxFog, 0.0, 0.94);
        if (outFog > 1e-4) {
            inscatter = blended_num / outFog;
        }
        fog = outFog;
    }
    // A unit fade is an identity: 1 - (1 - fog) would lose low alpha bits.
    if (ladder && aerialOuterFade(rawRayDistance, 16384.0) < 1.0) {
        float finalTransmittance = (1.0 - fog) * aerialOuterFade(rawRayDistance, 16384.0);
        fog = 1.0 - finalTransmittance;
    }
    return vec4(inscatter, fog);
}

void main() {
    outReactive = outComposition = 0.0;
    float sceneDepth = texture(gDepth, TexCoords).r;

    // UNDERWATER volume: fog EVERYTHING (scene + the surface/sky above) with a
    // blue-green murk that thickens with view distance, so submerging reads as
    // being underwater (limited visibility) rather than dry air with a tint.
    if (u_underwater > 0.5) {
        float d;
        if (sceneDepth <= 0.0) {
            d = u_underwaterVisibility * 4.0; // far/surface -> deep murk
        } else {
            if (u_farWorldLadder != 0) {
                vec3 vp = vec3(0.0);
                d = reconstructFarWorldDepthPosition(TexCoords, sceneDepth, u_inverseProjection, vp)
                    ? length(vp) : u_underwaterVisibility * 4.0;
            } else {
                vec3 wp = worldPositionFromDepth(TexCoords, sceneDepth);
                d = length(wp - u_viewPos);
            }
        }
        float murk = 1.0 - exp(-d / max(1.0, u_underwaterVisibility));
        FragColor = vec4(u_underwaterTint, clamp(murk, 0.0, 0.92));
        outReactive = outComposition = FragColor.a;
        return;
    }

    // Only cleared reversed-Z depth is sky. Positive depth, however small,
    // still describes terrain and must receive aerial perspective.
    if (sceneDepth <= 0.0) {
        FragColor = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    vec3 worldPos;
    vec3 toFrag;
    float rawRayDistance;
    if (u_farWorldLadder != 0) {
        vec3 viewPosition = vec3(0.0);
        if (!reconstructFarWorldDepthPosition(TexCoords, sceneDepth, u_inverseProjection, viewPosition)) {
            FragColor = vec4(0.0);
            return;
        }
        // Distance stays in view space: large world translations cannot weaken the fade.
        rawRayDistance = length(viewPosition);
        toFrag = mat3(u_inverseView) * viewPosition;
        worldPos = u_viewPos + toFrag;
    } else {
        worldPos = worldPositionFromDepth(TexCoords, sceneDepth);
        toFrag = worldPos - u_viewPos;
        rawRayDistance = length(toFrag);
    }
    float dist = min(rawRayDistance, u_aerialMaxDistance);
    vec3 viewDir = normalize(toFrag);

    // Integrate an exponential aerosol density along the sightline. A uniform
    // ground-level density applied over a kilometre of clear air above the
    // ground turned downward views opaque white. The 250 m scale height keeps
    // lowland haze while reducing its column density for elevated views.
    const float aerosolScaleHeight = 250.0;
    float h0 = max(u_viewPos.y, 0.0) / aerosolScaleHeight;
    float h1 = max(worldPos.y, 0.0) / aerosolScaleHeight;
    float dh = h1 - h0;
    float meanDensity = abs(dh) < 0.001 ? exp(-0.5 * (h0 + h1))
                                      : (exp(-h0) - exp(-h1)) / dh;
    float fog = 1.0 - exp(-dist * u_aerialDensity * meanDensity);
    fog = clamp(fog, 0.0, 1.0);

    // Skip the valley integral at midday and at night. Clip its endpoint to
    // the same distance used for extinction, including in the far world.
    float lowSunMist = 1.0 - smoothstep(0.08, 0.42, u_sunCosZenith);
    float groundFog = 0.0;
    if (lowSunMist > 0.0 && u_skyDayFactor > 0.0) {
        float valley = meanValleyDensity(u_viewPos.y, u_viewPos.y + viewDir.y * dist);
        groundFog = (1.0 - exp(-dist * u_groundFogDensity * valley)) * lowSunMist;
        groundFog *= clamp(u_skyDayFactor, 0.0, 1.0);
        groundFog = clamp(groundFog, 0.0, 0.55);
        fog = max(fog, groundFog);
    }

    // In-scatter color from the shared sky scattering, as HDR radiance.
    // Apply the dome's radiance envelope once to the colour.
    vec3 inscatter = sampleSkyInscatter(viewDir) * u_inscatterStrength;
    inscatter *= clamp(u_skyDayFactor, 0.0, 1.0);
    float skyLuminance = dot(inscatter, vec3(0.2126, 0.7152, 0.0722));
    vec3 rawInscatter = inscatter; // un-warmed sky-view hue (crisp/aerial blue)

    // The daylight grade keeps blue haze over distant land distinct from sky.
    vec3 aerialTrans = sunTransmittance(u_sunCosZenith);
    float aNorm = max(aerialTrans.r, max(aerialTrans.g, aerialTrans.b));
    vec3 aHue = pow(clamp(aerialTrans / max(aNorm, 1e-4), vec3(0.0), vec3(1.0)),
                    vec3(1.0, 1.4, 2.4));
    float aLuma = max(dot(aHue, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
    // Warm hue, luminance preserved. A low sun leaves almost pure red, whose
    // luminance-preserving scale reaches 1/0.2126 and turned dusk haze neon in
    // linear light, so blend the tint towards neutral above the gain limit.
    vec3 warmTint = aHue / aLuma;
    float warmPeak = max(warmTint.r, max(warmTint.g, warmTint.b));
    warmTint = mix(vec3(1.0), warmTint, min(1.0, (WARM_TINT_MAX_GAIN - 1.0) / max(warmPeak - 1.0, 1e-4)));
    inscatter *= warmTint;
    inscatter.b = min(inscatter.b, inscatter.g);

    float warmth = clamp(u_atmosphereWarmth, 0.0, 1.0);
    float dusk = 1.0 - smoothstep(0.06, 0.18, u_sunCosZenith);
    inscatter = mix(rawInscatter, inscatter, warmth * (1.0 - dusk));

    vec3 mistColor = litValleyMist(inscatter, aHue);
    inscatter = daylightHaze(inscatter, aHue, warmth);
    if (dusk > 0.0 && u_skyDayFactor > 0.0 && warmth > 0.0) {
        // Follow the dome's broad sun lobe from violet to peach. The same
        // directional LUT sample supplies the light and increasingly the hue
        // as the view approaches the horizon. Neutral sunlight needs no tint.
        float sunward = smoothstep(-0.28, 0.43, dot(viewDir, u_sunDirection));
        vec3 palette = mix(vec3(0.80, 0.61, 1.0), vec3(1.0, 0.61, 0.43), sunward);
        float peak = max(rawInscatter.r, max(rawInscatter.g, rawInscatter.b));
        vec3 hue = mix(palette, rawInscatter / max(peak, 1e-4), 0.25);
        float light = skyLuminance / max(dot(hue, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
        float tint = dusk * warmth * max(aHue.r - aHue.b, 0.0);
        mistColor = mix(mistColor, hue * min(DUSK_MIST_RADIANCE, light), tint);
        vec3 horizon = mix(hue * light, rawInscatter, 0.6 * smoothstep(200.0, 2400.0, dist));
        inscatter = mix(inscatter, horizon * (26.0 / DEFAULT_INSCATTER_STRENGTH), tint);
    }
    // Both sources stay scene-linear. Only the mist's share of opacity
    // contributes its diffuse colour.
    float mistShare = clamp(groundFog / max(fog, 1e-4), 0.0, 1.0);
    inscatter = mix(inscatter, mistColor, mistShare);
    // This veil is composited after the weather overlay. A storm deck blocks
    // the low sun's tint. Preserve the lit mist's luma and opacity.
    if (u_stormIntensity > 0.0) {
        float luma = dot(inscatter, vec3(0.2126, 0.7152, 0.0722));
        inscatter = mix(inscatter, vec3(luma), smoothstep(0.0, 1.0, u_stormIntensity));
    }

    // Evaluation uses the clamped distance. Only the final fade uses the raw ray.
    vec4 fx = vec4(0.0, 0.0, 0.0, 1.0);
    if (u_volumetricMode == 1) {
        float dClamped = clamp(dist, FROXEL_NEAR, FROXEL_FAR);
        float w = clamp(log(dClamped / FROXEL_NEAR) / log(FROXEL_FAR / FROXEL_NEAR), 0.0, 1.0);
        fx = texture(u_froxelIntegrated, vec3(TexCoords, w));
    }
    // Gate only analytic extinction; froxel emission lights its own medium.
    fog *= aerialLitOpacity(skyLuminance);
    FragColor = composeFinalFog(fog, inscatter, u_volumetricMode == 1,
                               fx, rawRayDistance, u_farWorldLadder != 0);
    FragColor.rgb /= max(u_displayExposure, 1e-4);
    outComposition = FragColor.a;
    // Froxel integration has no published temporal correspondence yet.
    outReactive = u_volumetricMode == 1 && FragColor.a > 0.0 ? 1.0 : FragColor.a;
}
