#pragma once

//  rendering ( /  ): the photo-mode MANUAL exposure model.
//
// This is the shared, header-only seam that turns the photographer's lens
// (aperture / shutter / ISO -> a photographic Exposure Value) into the RENDER
// exposure multiplier fed to the post pass via RenderContext.exposure, plus
// the precedence rule that lets that manual override win over the automatic
// time-of-day exposure curve. BOTH the client push site (main_client.cpp)
// and the pipeline's RenderContext assembly (RenderPipeline.cpp) call these exact
// functions, so the gate that unit-tests them exercises the SAME code the shipping
// frame uses -- there is no second copy to drift.
//
// DETERMINISM. Render-only. The exposure multiplier feeds u_exposure in the
// post pass. It never feeds world_hash. Because it is not
// hashed it is free to use std::exp2 (libm) -- unlike PhotoCamera.h, which is
// sim-adjacent and libm-free by contract. ExposureValue itself (from PhotoCamera.h)
// stays on its in-house libm-free Log2Approx, so the EV the HUD meter shows and the
// EV this mapping consumes are bit-identical.

#include <cmath>
#include <optional>

#include <glm/glm.hpp> // glm::smoothstep / glm::mix for the auto TOD exposure curve

#include "luminumbra_common/game/PhotoCamera.h" // luminumbra::game::LensSettings + ExposureValue
#include <glm/gtc/constants.hpp>

namespace Luminumbra::Rendering {

// The day/noon exposure anchor: manual exposure equals this when the lens sits at
// the default (see ManualExposureEvRef), so TOGGLING into photo mode at the default
// lens is continuous with the noon look. MUST equal RenderPipeline's kDayExposure
// (== m_scene_exposure default) -- the analytic TOD curve's DAY value.
inline constexpr float kManualExposureM0 = 1.12f;

// Usable clamp band for the manual multiplier (~3.5 stops below M0 to ~2.8 above).
// Extreme lens settings would otherwise crush to pure black / blow to pure white;
// bounding keeps the tool expressive but sane (and the gate's assertions finite).
inline constexpr float kManualExposureMin = 0.1f;
inline constexpr float kManualExposureMax = 8.0f;

// The reference EV at which manual exposure == kManualExposureM0. Defined as the EV
// of the DEFAULT lens (LensSettings{}), computed through the SAME ExposureValue the
// mapping uses, so ManualExposureMultiplier(default lens) == M0 exactly (self-
// calibrating -- no magic EV constant that could drift from the default lens).
inline float ManualExposureEvRef() {
    return luminumbra::game::ExposureValue(luminumbra::game::LensSettings{});
}

// Map a photographic lens to the RENDER exposure multiplier. PURE-MANUAL (scene-
// INDEPENDENT, per the photography model): stopping down / faster shutter / lower ISO
// RAISE the lens EV and DARKEN the frame; opening up / slower shutter / higher ISO
// LOWER the EV and BRIGHTEN it. Each stop of EV mismatch is a factor of two
// (mult = M0 * 2^(EV_ref - lens_ev)), clamped to the usable band. Render-only.
inline float ManualExposureMultiplier(const luminumbra::game::LensSettings& lens) {
    const float ev_ref = ManualExposureEvRef();
    const float lens_ev = luminumbra::game::ExposureValue(lens);
    float mult = kManualExposureM0 * std::exp2(ev_ref - lens_ev);
    if (mult < kManualExposureMin)
        mult = kManualExposureMin;
    if (mult > kManualExposureMax)
        mult = kManualExposureMax;
    return mult;
}

// Automatic time-of-day exposure fallback, used when GPU metering is disabled.
// It is a pure function of render-derived sun elevation (zero readback and
// deterministic). The atmosphere model spans orders of magnitude day to night; a
// fixed exposure leaves night a flat crush and golden hour over-bright. DAY == kManualExposureM0
// (1.12) so the noon image is preserved and toggling photo mode at the default lens is continuous;
// a gentle dip through the low-sun golden band adds mood/contrast. This raw
// adaptation target is bounded by MoonScaledAutoExposure at each lit pass.
// GPU metering replaces the target; manual photo EV overrides the bounded result.
// Render-only; never included in world_hash.
inline float AutoExposureForElevation(float sunUpFactor) {
    constexpr float kNightExposure = 1.75f; // lift so a moonlit night stays dim-but-navigable
    constexpr float kGoldenExposure =
        1.02f; // gentle dip through the low-sun golden band (mood/contrast)
    const float day = glm::smoothstep(-0.05f, 0.30f, sunUpFactor); // 1 high sun -> 0 below horizon
    const float golden =
        day * (1.0f - glm::smoothstep(0.18f, 0.45f, sunUpFactor)); // peaks low-but-positive
    float exposure = glm::mix(kNightExposure, kManualExposureM0, day);
    exposure = glm::mix(exposure, kGoldenExposure, golden);
    return exposure;
}

// Render-only lunar irradiance: no moonlight from a body below the horizon.
inline float MoonLightFactor(float illumination, float moonUpFactor) {
    return glm::clamp(illumination, 0.0f, 1.0f) * glm::smoothstep(0.0f, 0.35f, moonUpFactor);
}

// Scene ambient luminance at peak twilight; noon ambient is approximately 0.45.
inline constexpr float kTwilightAmbientLuminance = 0.20f;

inline float TwilightAmbientWeight(float sunUp) {
    // Peak just before sunset so the fade offsets rising camera exposure
    // at the horizon. Keep the daylight taper and astronomical cutoff.
    return glm::smoothstep(-0.32f, 0.05f, sunUp) * (1.0f - glm::smoothstep(0.10f, 0.30f, sunUp));
}

inline glm::vec3 TwilightAmbientFloor(float sunUp) {
    const glm::vec3 hue(0.75f, 0.85f, 1.0f); // Cool twilight, normalized to unit luminance.
    const glm::vec3 luminanceWeights(0.2126f, 0.7152f, 0.0722f); // Rec.709 luminance.
    return (hue / glm::dot(hue, luminanceWeights)) * kTwilightAmbientLuminance *
           TwilightAmbientWeight(sunUp);
}

// Ease diffuse fill and eye adaptation together. The flat ends keep crescents
// close to starlight and preserve shadow detail as a full moon rises. The
// directional key still follows phase linearly in the terrain and foliage shaders.
inline float MoonAdaptation(float illumination, float moonUpFactor) {
    return glm::smoothstep(0.0f, 1.0f, MoonLightFactor(illumination, moonUpFactor));
}

// Limit the directional key so shaded soil keeps its low-moon fill.
// The deferred shader rolls off bright diffuse fill separately, keeping
// high-reflectance ground below half its daylight luma after grading.
inline constexpr float kMoonRadianceGain = 0.50f;

inline glm::vec3 MoonKeyRadiance(const glm::vec3& base, float moonUpFactor) {
    return base * kMoonRadianceGain * MoonLightFactor(1.0f, moonUpFactor);
}

// Full-moon ambient irradiance is about 0.19 before albedo. This keeps a
// shaded 12% diffuse receiver readable while leaving room for the lunar key.
inline constexpr float kNightAmbientGain = 6.0f;
// Preserve the original absolute starlight fill (3.0 * 0.12) without a lunar key.
inline constexpr float kStarlightFillFloor = 0.36f / kNightAmbientGain;

inline glm::vec3 NightAmbientColor(float illumination, float moonUpFactor) {
    const float fill =
        glm::mix(kStarlightFillFloor, 1.0f, MoonAdaptation(illumination, moonUpFactor));
    return glm::vec3(0.008f, 0.010f, 0.015f) * kNightAmbientGain * glm::pi<float>() * fill;
}

// The setting sky and rising moon illuminate the same shaded receiver.
// Taking just the brighter source creates a trough at their crossover.
// Count only the lunar increment here. Starlight is already in the night
// ambient, which takes over as the last twilight fades.
inline glm::vec3 TwilightAmbientFloor(float sunUp, const glm::vec3& nightAmbient) {
    const auto lunar = nightAmbient - NightAmbientColor(0.0f, 0.0f);
    return TwilightAmbientFloor(sunUp) + lunar;
}

// Shared by atmospheric and surface lighting. The sky-view LUT already
// contains the cosine-weighted integral, including multiple scattering.
inline glm::vec3 ComputeSkyAmbient(std::optional<glm::vec3> skyIrradiance,
                                   const glm::vec3& nightAmbient,
                                   const glm::vec3& seasonTint,
                                   float dayFactor,
                                   float sunUp) {
    // The LUT integrates a unit sun over the upper hemisphere. Preserve the
    // calibrated noon Y (0.05291 * 8.49 ~= 0.449) and the PI-scaled fallback.
    constexpr float kSkyAmbientRenderScale = 8.49f;
    const auto dayAmbient = skyIrradiance.has_value()
                                ? *skyIrradiance * kSkyAmbientRenderScale
                                : glm::vec3(0.1f, 0.15f, 0.2f) * glm::pi<float>();
    auto ambient = glm::mix(nightAmbient, dayAmbient, dayFactor);
    const auto luminance = [](const glm::vec3& c) {
        return c.r * 0.2126f + c.g * 0.7152f + c.b * 0.0722f;
    };
    // Retain the original scattering hue during the day/night transition.
    if (skyIrradiance.has_value()) {
        const float scatterY = luminance(*skyIrradiance);
        if (scatterY > 1e-6f) {
            const auto tinted = (*skyIrradiance / scatterY) * luminance(ambient);
            ambient = glm::mix(ambient, tinted, 0.9f * dayFactor);
        }
    }
    const float before = luminance(ambient);
    ambient = glm::mix(ambient, ambient * seasonTint, dayFactor);
    const float after = luminance(ambient);
    if (after > 1e-6f) {
        ambient *= before / after;
    }
    return glm::max(ambient, TwilightAmbientFloor(sunUp, nightAmbient));
}

// Apply only to the surface lighting passes. Volumetric scattering and
// particles keep the original ambient, and the visible dome keeps its LUT.
inline glm::vec3 SurfaceSkyAmbient(const glm::vec3& ambient, float sunElevationRad) {
    // Clear skylight on a horizontal surface averages about 8000 K in
    // Sekine's daylight model (CIE D at 8000 K gives B/R ~1.34 in linear
    // Rec.709). Allow a cooler cast, but keep the Rayleigh-heavy dome from
    // acting as a saturated blue illuminant. Preserve lunar and warm light.
    constexpr float kMaxBlueRed = 1.5f;
    const float excess = ambient.b - kMaxBlueRed * ambient.r;
    if (sunElevationRad < 0.0f || excess <= 0.0f) {
        return ambient;
    }
    // Solve B = kMaxBlueRed * R along the line to equal-Y neutral grey.
    // Doing this after the component-wise twilight floor preserves its Y too.
    const float y = glm::dot(ambient, glm::vec3(.2126f, .7152f, .0722f));
    const float neutral = excess / (excess + (kMaxBlueRed - 1.0f) * y);
    return glm::mix(ambient, glm::vec3(y), neutral);
}

// Automatic exposure ceiling without a visible lunar key.
inline constexpr float kNightExposureCeilingNewMoon = 0.75f;
// Automatic exposure ceiling for an elevated full moon, below the 4.0 metering maximum.
inline constexpr float kNightExposureCeilingFullMoon = 1.40f;

// Sky light does not consume surface exposure: the dome and aerial in-scatter
// divide out the exposure that the shared filmic transfer in post.frag applies.
// This uniform gain belongs only to twilight. At night it stays at unity so
// the sky and distant terrain meet at the same dark horizon. The dome adds
// diffuse moonlight separately above that horizon.
inline float NightSkyRadianceGain(float twilight) {
    return 1.0f + 2.0f * glm::clamp(twilight, 0.0f, 1.0f);
}

// Bound both analytic and GPU-metered adaptation so neither restores daylight
// brightness at night. Preserve the daytime curve and apply manual EV afterwards.
inline float MoonScaledAutoExposure(float automaticExposure,
                                    float sunUpFactor,
                                    float illumination,
                                    float moonUpFactor) {
    const float nightCeiling = glm::mix(kNightExposureCeilingNewMoon,
                                        kNightExposureCeilingFullMoon,
                                        MoonAdaptation(illumination, moonUpFactor));
    // Keep the analytic lift through civil twilight; introduce the night ceiling
    // only after the sun passes -5.7 degrees, finishing at -17.5 degrees.
    const float day = glm::smoothstep(-0.30f, -0.10f, sunUpFactor);
    return glm::mix(glm::min(automaticExposure, nightCeiling), automaticExposure, day);
}

// Precedence for the RenderContext.exposure seam: a photo-mode manual override (> 0)
// WINS over the analytic time-of-day base; a negative override (the -1
// sentinel set when photo mode is inactive) falls back to the base. This is the exact
// rule applied at RenderPipeline's ctx assembly.
inline float SelectRenderExposure(float manual_override, float tod_base) {
    return (manual_override > 0.0f) ? manual_override : tod_base;
}

} // namespace Luminumbra::Rendering
