#version 450 core
out vec4 FragColor;

in vec3 WorldPos;

// Enhanced atmospheric uniforms
uniform vec3 u_sunDirection;
uniform vec3 u_moonDirection;
uniform float u_sunIntensity;
// continuous day->twilight->night factor from the sun
// elevation (1 sun high, ~0 sun below horizon). Drives the dome's brightness
// and tint so the dusk dome warms/darkens and the night dome goes genuinely
// dark, instead of riding the clamped u_sunIntensity that saturates to 1 while
// the sun is still low. Defaulted so older callers fall back to a lit day dome.
uniform float u_skyDayFactor = 1.0;
// Eye adaptation of diffuse night/twilight radiance, independent of the solar
// LUT exposure and the star/disc emitters. Bound by the CPU lunar/twilight model.
uniform float u_nightSkyGain = 1.0;
uniform float u_moonSkyLight = 0.0;
uniform float u_time;
uniform float u_atmosDensity = 1.0;
uniform float u_cloudCoverage = 0.5;
uniform vec3 u_skyTint = vec3(1.0, 0.95, 0.8);

// wind-advected 2.5D cloud coverage field. The coverage is a pure
// function of world XZ position, a wind-driven scroll offset, the weather-derived
// coverage amount, and a biome variation factor. The IDENTICAL coverage function
// (cloudCoverageAt below) is evaluated here for the sky-dome cloud layer AND in
// lighting_pass.frag for the projected cast shadow, so the drifting dome clouds
// and the crawling terrain shadows stay registered. Render-only: nothing here
// writes back into any sim/world_hash input (regression contract, one-way render->sim).
//   u_cloudScrollOffset  - wind * tick-phase, in world metres (drift vector)
//   u_cloudCoverageAmount - [0,1] sky fraction the weather state wants covered
//   u_cloudBiomeVariation - biome-driven coverage bias (e.g. wetter biomes cloudier)
//   u_cloudPlaneHeight    - world Y of the cloud sheet (for dome projection + shadow)
//   u_cloudShadowStrength - how much the projected coverage darkens the sun
uniform vec2  u_cloudScrollOffset = vec2(0.0);
uniform float u_cloudCoverageAmount = 0.45;
uniform float u_cloudBiomeVariation = 0.0;
uniform float u_cloudPlaneHeight = 900.0;
uniform float u_cloudShadowStrength = 0.0;

// PBR atmospheric scattering. The authored vertical gradient + ad-hoc
// rayleigh/mie haze is replaced by the precomputed Hillaire 2020 sky-view LUT
// (192x108 sky dome radiance for the current sun) plus the transmittance LUT
// (256x64). The sun disc is colored by the transmittance toward the sun, so the
// disc, the dome, the lighting-pass ambient and the aerial-perspective fog all
// share ONE transmittance and the low-sun palette (pinks/purples/oranges from
// Rayleigh/Mie at long optical paths) emerges coherently. u_skyDayFactor is
// kept as the night-darkening brightness envelope; the star + aurora layers are
// kept unchanged. u_skyExposure scales LUT radiance into the display range.
uniform sampler2D u_skyViewLut;
uniform sampler2D u_transmittanceLut;
uniform float u_sunCosZenith = 1.0;   // dot(toward-sun, up)
uniform float u_skyExposure = 38.0;   // LUT radiance -> HDR display scale
uniform int u_useSkyLut = 1;          // 0 falls back to the legacy gradient

// Twilight glow from the CPU twilight model (SkyTwilightModel.h): u_skyTwilight is 0 while the
// sun is below -18 degrees, so deep night has no horizon glow. u_skyTwilightWarmth runs from
// a cool deep blue (nautical twilight) to warm orange (sun near the horizon).
uniform float u_skyTwilight = 0.0;
uniform float u_skyTwilightWarmth = 0.0;

//  (defect 5): aurora is a DEEP-NIGHT-ONLY phenomenon.
// u_skyDayFactor alone cannot cleanly separate DUSK (sun on the horizon ->
// dayFactor ~0.02) from NIGHT (sun well below -> dayFactor ~0): both round to a
// hair above zero and the old envelope let the aurora bleed into the twilight
// dome. So the CPU computes a dedicated aurora strength from the sun's RAW
// elevation (1 only once the sun is clearly below the horizon, 0 through dusk)
// and pushes it here. 0 == no aurora; the dusk dome stays clean.
uniform float u_auroraStrength = 0.0;

// Storm intensity also suppresses stars through heavy overcast.
uniform float u_stormSkyFloor = 0.0;

//  isolation/layer mode: when > 0 the skybox renders a flat neutral BACKDROP
// (the no-geometry background) instead of the sky dome, so an isolated subsystem
// can be reviewed against a void/greenscreen/checker. 0 = normal sky (default).
//   1 = void (flat u_backdropColor), 2 = greenscreen, 3 = checker.
// No GLSL initializer for the int (non-core); SkyboxPass sets these every frame
// and GL defaults unset ints to 0, so every non-isolation render is byte-stable.
uniform int  u_backdropMode;
uniform vec3 u_backdropColor;

const float PI_SKY = 3.14159265359;

// Enhanced noise functions for atmospheric effects
float hash(vec2 p) {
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

float noise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f*f*(3.0-2.0*f);
    float a = hash(i + vec2(0.,0.));
    float b = hash(i + vec2(1.,0.));
    float c = hash(i + vec2(0.,1.));
    float d = hash(i + vec2(1.,1.));
    return mix(mix(a,b,f.x), mix(c,d,f.x), f.y);
}

// Fractal noise for clouds
float fbm(vec2 p, int octaves) {
    float value = 0.0;
    float amplitude = 0.5;
    float frequency = 1.0;

    for(int i = 0; i < octaves; i++) {
        value += amplitude * noise(p * frequency);
        amplitude *= 0.5;
        frequency *= 2.0;
    }
    return value;
}

// Value noise on an x-periodic lattice; period is a positive integer cell count.
float noisePeriodicX(vec2 p, float period) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f*f*(3.0-2.0*f);
    float x0 = mod(i.x, period);
    float x1 = mod(i.x + 1.0, period);
    float a = hash(vec2(x0, i.y));
    float b = hash(vec2(x1, i.y));
    float c = hash(vec2(x0, i.y + 1.0));
    float d = hash(vec2(x1, i.y + 1.0));
    return mix(mix(a,b,f.x), mix(c,d,f.x), f.y);
}

float fbmPeriodicX(vec2 p, int octaves, float period) {
    float value = 0.0;
    float amplitude = 0.5;
    float frequency = 1.0;

    for(int i = 0; i < octaves; i++) {
        value += amplitude * noisePeriodicX(p * frequency, period * frequency);
        amplitude *= 0.5;
        frequency *= 2.0;
    }
    return value;
}

// the SHARED wind-advected cloud coverage field. Returns the cloud
// optical density [0,1] at a world XZ position. This EXACT function is duplicated
// verbatim in lighting_pass.frag (GLSL has no shared includes here); the dome
// clouds below and the projected cast shadow there evaluate the same field at the
// same world XZ, so a dome cloud and its ground shadow stay registered as both
// drift with the wind. f(noise, wind offset, weather coverage, biome):
//   - the world XZ is scrolled by u_cloudScrollOffset (wind * tick-phase) so the
//     whole field translates with the large-scale wind direction;
//   - two fbm octave-stacks at different scales give billowy structure;
//   - u_cloudCoverageAmount (+ biome bias) sets the smoothstep threshold so a
//     low coverage yields sparse fair-weather puffs and a high coverage an
//     overcast sheet. PARTLY-CLOUDY is the mid range the CloudShadow gate uses.
float cloudCoverageAt(vec2 worldXZ) {
    // larger cloud clusters (~2400 m feature scale, was 1200) for bolder,
    // more pronounced cloud masses. MUST stay identical to
    // lighting_pass.frag::cloudCoverageAt so the dome cloud and its cast shadow
    // remain registered.
    vec2 p = (worldXZ + u_cloudScrollOffset) * (1.0 / 2400.0);
    float base = fbm(p, 5);
    float detail = fbm(p * 2.7 + vec2(11.3, 4.7), 3);
    float field = base * 0.72 + detail * 0.28;
    // Coverage threshold: higher coverage -> lower threshold -> more sky covered.
    float cov = clamp(u_cloudCoverageAmount + u_cloudBiomeVariation, 0.0, 1.0);
    float lo = mix(0.62, 0.30, cov);
    float hi = mix(0.82, 0.55, cov);
    return smoothstep(lo, hi, field);
}

// sample the sky-view LUT for a view direction. u = azimuth around the
// sun [0,2pi]->[0,1]; v = view zenith [0 (up), pi (down)]->[0,1].
vec3 sampleSkyView(vec3 viewDir) {
    float cosV = clamp(viewDir.y, -1.0, 1.0);
    float zenith = acos(cosV);
    vec2 vh = normalize(vec2(viewDir.x, viewDir.z) + 1e-5);
    vec2 sh = normalize(vec2(u_sunDirection.x, u_sunDirection.z) + 1e-5);
    float az = acos(clamp(dot(vh, sh), -1.0, 1.0));   // [0, pi]
    float u = az / (2.0 * PI_SKY);
    float v = clamp(zenith / PI_SKY, 0.0, 1.0);
    return texture(u_skyViewLut, vec2(u, v)).rgb;
}

// Transmittance toward the sun for a ground viewer (mu = cos sun-zenith remapped
// [-1,1]->[0,1]; altitude row 0).
vec3 sunTransmittance(float cosZenith) {
    float u = clamp((cosZenith + 1.0) * 0.5, 0.0, 1.0);
    return texture(u_transmittanceLut, vec2(u, 0.0)).rgb;
}

// ===========================================================================
//  #2: VOLUMETRIC clouds (tier-2, Nubis-style raymarch)..
//
// The tier-1 layer projected the view ray onto a single cloud PLANE and shaded
// a 2.5D coverage sheet -- it had no depth, no parallax, no real silhouette
// (the CLOUDS_FLAT_NO_STRUCTURE risk). This replaces that with a bounded
// view-ray raymarch through a cloud SLAB [kCloudBottom, kCloudTop]:
//   * horizontal density still comes from the SHARED cloudCoverageAt field,
//     so the dome clouds stay registered with the ground shadow the lighting
//     pass projects from the SAME field (CloudShadow gate intact, render-only);
//   * a vertical PROFILE (rounded base, anvil-tapered top) shapes the slab;
//   * 3D EROSION fbm carves billows/cauliflower into the body;
//   * a short LIGHT-MARCH toward the sun gives Beer-Lambert self-shadowing and
//     a Henyey-Greenstein forward-scatter silver lining;
//   * scattering is integrated front-to-back with transmittance (energy-
//     conserving), composited over the LUT sky by the accumulated alpha.
//
// GATE SAFETY: clear-sky pixels (coverage ~0 at the slab) take a CHEAP reject
// and return the base gradient BYTE-FOR-BYTE, so the SkyboxVisual horizon->
// zenith luminance-drop / monotonicity gate sees an untouched fair-weather
// dome -- only genuinely cloudy pixels pay the march. Storm decks (high
// coverage) fill the dome with a structured overcast (high luma variance ->
// not CLOUDS_FLAT). Render-only: nothing writes back to sim/world_hash.
// ===========================================================================

// Cloud slab in metres (world Y). Anchored on the shared u_cloudPlaneHeight so
// the horizontal registration with the ground-shadow field is preserved.
float cloudSlabBottom() { return u_cloudPlaneHeight; }
float cloudSlabTop()    { return u_cloudPlaneHeight + 420.0; }

// Henyey-Greenstein phase: g>0 forward scatter (bright silver lining toward sun).
float hgPhase(float cosTheta, float g) {
    float g2 = g * g;
    float denom = 1.0 + g2 - 2.0 * g * cosTheta;
    return (1.0 - g2) / (4.0 * PI_SKY * pow(max(denom, 1e-4), 1.5));
}

// Trilinear value noise keeps the vertical axis independent of XZ. Folding Y
// into 2D lookups produces parallel sheets instead of rounded cloud volumes.
float cloudNoise3D(vec3 p) {
    vec3 cell = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    vec2 lower = cell.xz + cell.y * vec2(37.0, 113.0);
    vec2 upper = lower + vec2(37.0, 113.0);
    float a = mix(mix(hash(lower), hash(lower + vec2(1.0, 0.0)), f.x),
                  mix(hash(lower + vec2(0.0, 1.0)), hash(lower + vec2(1.0)), f.x), f.z);
    float b = mix(mix(hash(upper), hash(upper + vec2(1.0, 0.0)), f.x),
                  mix(hash(upper + vec2(0.0, 1.0)), hash(upper + vec2(1.0)), f.x), f.z);
    return mix(a, b, f.y);
}

float cloudHorizonFade(float elevation, float structureWeight) {
    return mix(smoothstep(0.0, 0.22, elevation),
               smoothstep(0.0, 0.10, elevation), structureWeight);
}

// Azimuth-weighted twilight gradient: cool deep blue at nautical twilight, warming toward the
// sun's azimuth as the sun nears the horizon. Strongest at the horizon, fading smoothly with
// height and across the horizon row. Exactly zero when u_skyTwilight is zero (sun below -18 degrees).
// The cool tint keeps a red-to-blue ratio above the night floor's (0.20), so even the first
// nautical glow reads warmer toward the sun than the sky 180 degrees away.
vec3 twilightGlow(vec3 viewDir) {
    if (u_skyTwilight <= 0.0) {
        return vec3(0.0);
    }
    vec2 viewH = viewDir.xz;
    vec2 sunH = u_sunDirection.xz;
    float viewLen = length(viewH);
    float sunLen = length(sunH);
    float az = 0.5;
    if (viewLen > 1e-4 && sunLen > 1e-4) {
        az = clamp(0.5 + 0.5 * dot(viewH / viewLen, sunH / sunLen), 0.0, 1.0);
    }
    float lobe = 0.12 + 0.88 * az * az * az;
    float height = 1.0 - smoothstep(-0.25, 0.65, viewDir.y);
    vec3 cool = vec3(0.030, 0.040, 0.110);
    vec3 warm = vec3(0.42, 0.17, 0.07);
    return mix(cool, warm, clamp(u_skyTwilightWarmth, 0.0, 1.0))
           * (u_skyTwilight * lobe * height * u_nightSkyGain);
}

// Volumetric cloud density at a world-space sample p. Combines the shared 2D
// coverage field (registration), a vertical profile, and 3D erosion. Returns
// [0,1]; also outputs the raw horizontal coverage for the caller's cheap reject.
// structureWeight (0 fair.. 1 storm) fills the slab into an overcast deck.
float cloudDensity(vec3 p, float structureWeight, out float coverageOut) {
    float coverage = cloudCoverageAt(p.xz);
    // Storm fills holes: lift a coverage floor so a heavy deck is unbroken.
    coverage = mix(coverage, max(coverage, mix(0.55, 0.95, structureWeight)), structureWeight);
    coverageOut = coverage;
    if (coverage <= 0.002) return 0.0;

    float hf = clamp((p.y - cloudSlabBottom()) / (cloudSlabTop() - cloudSlabBottom()), 0.0, 1.0);
    // Both scales travel with the same wind as coverage and the cast shadow.
    vec3 advected = p + vec3(u_cloudScrollOffset.x, 0.0, u_cloudScrollOffset.y);
    float shape = cloudNoise3D(advected * (1.0 / 430.0));
    float erosion = cloudNoise3D(advected * (1.0 / 120.0));
    // Vary the base within the slab, with a wider feather to resolve its rounded
    // underside at the bounded march spacing. Density is zero outside the slab.
    float base = shape * 0.24;
    float profile = smoothstep(base, base + 0.24, hf) * (1.0 - smoothstep(0.50, 1.0, hf));

    float d = coverage * profile;
    // Modulate the body by the billow shape, then erode the edges (less erosion
    // where coverage is high so a storm deck stays solid).
    d *= (0.45 + 0.85 * shape);
    d -= erosion * 0.32 * (1.0 - coverage * 0.6);
    return clamp(d, 0.0, 1.0);
}

//  #2: bounded volumetric raymarch through the cloud slab. Replaces the
// tier-1 single-plane projection. dayFactor lights the clouds; at night they
// fall to a faint dark silhouette.
vec3 renderClouds(vec3 viewDir, vec3 baseColor, float dayFactor) {
    if (viewDir.y <= 0.0) return baseColor;

    float structureWeight = smoothstep(0.55, 0.80, u_cloudCoverageAmount);

    // Eye at the origin of the (translation-stripped) sky cube. The slab spans
    // [tEnter, tExit] along the ray; p.xz = viewDir.xz * t matches the lighting
    // pass world XZ (same as the tier-1 plane projection -> registration kept).
    float tEnter = cloudSlabBottom() / max(viewDir.y, 1e-3);
    float tExit  = cloudSlabTop()    / max(viewDir.y, 1e-3);

    // Probe the bounded slab at bottom, middle, and top. A midpoint-only reject
    // can miss tilted columns that clip cloud near a slab edge.
    float lowCov = cloudCoverageAt(viewDir.xz * tEnter);
    float midCov = cloudCoverageAt(viewDir.xz * (0.5 * (tEnter + tExit)));
    float highCov = cloudCoverageAt(viewDir.xz * tExit);
    midCov = max(midCov, max(lowCov, highCov));
    midCov = mix(midCov, max(midCov, mix(0.55, 0.95, structureWeight)), structureWeight);
    if (midCov <= 0.01) return baseColor;

    // Horizon fade: fair weather thins to clear haze at the horizon (clear-sky
    // gate intact); a storm keeps near-full cover right down to the horizon band.
    float horizonFade = cloudHorizonFade(viewDir.y, structureWeight);

    // --- Raymarch the slab front-to-back. ---
    const int   kSteps      = 28;
    const int   kLightSteps = 5;
    float dt = (tExit - tEnter) / float(kSteps);
    // Stable per-pixel jitter breaks slab-entry bands without temporal swimming.
    float jitter = hash(gl_FragCoord.xy);

    // Lighting palette. Sun colour reddens at low sun via the transmittance LUT
    // (coherent with the disc/aerial); ambient is a cool sky fill.
    float sunlight = smoothstep(0.0, 0.06, u_sunCosZenith);
    vec3 sunLight = sunTransmittance(u_sunCosZenith) * (2.4 * sunlight);
    vec3 ambient = mix(vec3(0.025, 0.028, 0.035), vec3(0.42, 0.47, 0.58), dayFactor);
    // Scattered twilight can illuminate the underside without direct sunlight.
    float twilightLightWeight = mix(0.6, 1.0, smoothstep(0.10, 0.80, u_cloudCoverageAmount));
    ambient += twilightGlow(viewDir) * (1.0 - dayFactor) * twilightLightWeight;
    if (structureWeight > 0.0) {
        // An opaque slab integrates constant ambient to a flat colour even with
        // density erosion. Vary its incident fill on two wind-advected scales.
        // Intersect a gently curved underside: unlike clamping the ray elevation,
        // this bounded distance has a nonzero elevation derivative at the horizon.
        // Keep the density/shadow projection on the original world-space ray.
        float deckDistance = 2.0 * cloudSlabBottom()
                             / (viewDir.y + sqrt(viewDir.y * viewDir.y + 0.012));
        vec3 deckBase = viewDir * deckDistance
                        + vec3(u_cloudScrollOffset.x, 0.0, u_cloudScrollOffset.y);
        float deckMass = cloudNoise3D(deckBase * (1.0 / 1600.0));
        float deckDetail = cloudNoise3D(deckBase * (1.0 / 430.0));
        float deckLight = smoothstep(0.32, 0.68, deckMass * 0.55 + deckDetail * 0.45);
        // Aerial perspective removes unresolved distant contrast, not high-band
        // structure. The unmodified base deck and horizon fade remain underneath.
        float deckHaze = exp(-pow(deckDistance / 6500.0, 2.0));
        ambient *= mix(1.0, mix(0.45, 2.3, deckLight), structureWeight * deckHaze);
    }
    float cosToSun = dot(viewDir, u_sunDirection);
    // Blend a forward (silver lining) and a near-isotropic lobe.
    float phase = mix(hgPhase(cosToSun, 0.20), hgPhase(cosToSun, 0.76), 0.5);

    const float kSigma      = 0.085; // extinction per metre-density
    const float kLightSigma = 0.090;

    float transmittance = 1.0;
    vec3  scatter = vec3(0.0);

    for (int i = 0; i < kSteps; ++i) {
        float t = tEnter + (float(i) + jitter) * dt;
        vec3 p = viewDir * t;
        float cov;
        float density = cloudDensity(p, structureWeight, cov);
        if (density > 0.001) {
            // Light march toward the sun for self-shadowing (Beer-Lambert).
            // Light sampling distance is a property of the cloud, independent of
            // the viewer's elevation (grazing rays must not darken its lighting).
            float lightDt = (cloudSlabTop() - cloudSlabBottom()) / float(kLightSteps);
            float lightDensity = 0.0;
            for (int j = 0; j < kLightSteps; ++j) {
                vec3 lp = p + u_sunDirection * (lightDt * (float(j) + 0.5));
                float lc;
                lightDensity += cloudDensity(lp, structureWeight, lc);
            }
            float lightTrans = exp(-lightDensity * lightDt * kLightSigma);
            // Beer-Powder: the powder term restores the dark-edge / bright-core
            // look multiple scattering would give (Nubis, SIGGRAPH 2015).
            float powder = 1.0 - exp(-density * dt * kSigma * 2.0);
            vec3 sunTerm = sunLight * lightTrans * phase * powder;
            vec3 stepColor = sunTerm + ambient;

            float stepExt = exp(-density * dt * kSigma);
            // Energy-conserving front-to-back integration.
            scatter += transmittance * stepColor * (1.0 - stepExt);
            transmittance *= stepExt;
            if (transmittance < 0.02) break;
        }
    }

    float alpha = clamp((1.0 - transmittance) * horizonFade, 0.0, 1.0);
    // The integral already contains opacity. Unpremultiply before grading and
    // the straight-alpha composite below; applying alpha twice darkens fringes.
    vec3 cloudColor = scatter / max(1.0 - transmittance, 1e-4);

    // Storm deck reads charcoal-grey (menacing), not bright white.
    cloudColor = mix(cloudColor, cloudColor * 0.66, structureWeight);
    // GOLDEN HOUR: warm the lit cloud body toward the low-sun colour so dawn/dusk
    // clouds GLOW orange/pink from the side instead of going to flat silhouette.
    // sunTransmittance reddens at low sun; ramp this in as the sun drops (peaks at
    // the horizon, off at high noon) and weight by the sun-facing phase already in
    // `scatter`. Render-only.
    {
        vec3 warmSun = sunTransmittance(u_sunCosZenith);
        float lowSun = 1.0 - smoothstep(0.10, 0.55, u_sunCosZenith); // 0 noon -> 1 low sun
        float lit = clamp(dot(viewDir, u_sunDirection) * 0.5 + 0.5, 0.0, 1.0); // sun-facing
        vec3 warmCloud = mix(cloudColor, cloudColor * (vec3(1.0) + warmSun * 1.6),
                             lowSun * (0.35 + 0.65 * lit) * dayFactor * sunlight);
        // Golden hour changes hue, not energy. Otherwise this second channel
        // grade amplifies overcast dusk above noon before the display grade.
        const vec3 lumaWeights = vec3(0.2126, 0.7152, 0.0722);
        cloudColor = warmCloud * (dot(cloudColor, lumaWeights)
                                 / max(dot(warmCloud, lumaWeights), 1e-6));
    }
    // Keep clouds bright through twilight (was dayFactor*1.04 -> halved at dusk).
    float cloudBright = 0.5 + 0.55 * dayFactor;
    cloudColor *= cloudBright;

    return mix(baseColor, cloudColor, alpha);
}

// Compact radial stars. The centre stays at least 0.25 from each cell edge,
// beyond the 0.18 support radius, so adjacent cells meet at zero radiance.
float starProfile(float radius) {
    return 1.0 - smoothstep(0.0, 0.18, radius);
}

// Integer cells span [-320, 320]; conversion is exact before unsigned mixing.
uint starCellSeed(ivec3 cell) {
    uvec3 p = uvec3(cell);
    uint seed = (p.x * 0x8da6b343u) ^ (p.y * 0xd8163841u) ^ (p.z * 0xcb1ab31fu);
    seed ^= seed >> 16u;
    seed *= 0x7feb352du;
    seed ^= seed >> 15u;
    seed *= 0x846ca68bu;
    return seed ^ (seed >> 16u);
}

float starRandom(uint seed) {
    seed ^= seed >> 16u;
    seed *= 0x7feb352du;
    seed ^= seed >> 15u;
    seed *= 0x846ca68bu;
    seed ^= seed >> 16u;
    return float(seed >> 8u) * (1.0 / 16777216.0);
}

// Keep the twilight sky through -18 degrees. As the sun sinks to -20,
// spread the moonlit column and compensate stars seen through it.
float deepNightWeight() {
    return smoothstep(0.31, 0.333, -u_sunCosZenith);
}

// A 3D field avoids projection seams and axis-aligned noise peaks. Intersecting
// each spherical spot with the view sphere gives a round, soft stellar disc.
vec3 renderStars(vec3 viewDir, float nightIntensity) {
    if (nightIntensity < 0.1 || viewDir.y <= 0.0) return vec3(0.0);
    vec3 p = viewDir * 320.0;
    uint seed = starCellSeed(ivec3(floor(p)));
    float brightness = starRandom(seed);
    vec3 centre = vec3(starRandom(seed ^ 0x9e3779b9u),
                       starRandom(seed ^ 0x85ebca6bu),
                       starRandom(seed ^ 0xc2b2ae35u)) * 0.5 + 0.25;
    float radial = starProfile(length(fract(p) - centre));
    float horizonFade = smoothstep(0.0, 0.1, viewDir.y);
    float twinkle = 0.8 + 0.2 * sin(u_time * 3.0 + brightness * 1000.0);
    vec3 starColor = vec3(0.9, 0.9, 1.0);
    float totalStars = radial * smoothstep(0.94, 1.0, brightness) * twinkle
                       * nightIntensity * horizonFade;
    // Recover contrast lost against diffuse moonlight in the half-resolution
    // dome. Taper the boost to zero at half radiance so already bright cores
    // stay below the speck budget. Keep the same radial support and zenith.
    float column = 1.0 - smoothstep(0.10, 0.45, viewDir.y);
    float faint = max(0.0, 1.0 - 2.0 * totalStars);
    float contrast = 1.0 + 2.0 * faint * faint * u_moonSkyLight * deepNightWeight() * column;
    return starColor * totalStars * contrast;
}

// Aurora effect for magical atmosphere. : aurora is a
// NIGHT-ONLY phenomenon, gated by u_auroraStrength (CPU-derived from the sun's RAW
// elevation): a hard 0 through day + dusk + dawn, only opening once the sun is well
// below the horizon, so the twilight dome stays clean .
//
// the aurora is rebuilt as flowing vertical
// CURTAINS (draped sheets), NOT the old soft circular blobs. The previous version
// took a product sin(uv.x)*cos(uv.y) of the raw screen-space viewDir.x/.y and
// smoothstep(abs(.)) -> isolated 2D lobes that read as discrete green/magenta ORBS
// and, because they keyed off viewDir.x, hugged/cut hard at the frame edge.
//
// The rewrite parameterizes the dome by AZIMUTH around the horizon (continuous,
// wraps seamlessly -> no frame-edge hard cut) and HEIGHT. A curtain is a set of
// thin azimuthal RIDGES that wander slowly with the flow (the draped sheet seen
// edge-on), with fine vertical striations running up the sheet and a height
// envelope so the curtain hangs from the upper dome and feathers out at the
// horizon and the zenith. The result is band/sheet structure, not splotches.
vec3 renderAurora(vec3 viewDir, float dayFactor) {
    // Suppress aurora in a STORM/overcast sky in addition to the local cloud
    // occlusion applied in main(). Gate the aurora OFF as the
    // sky-wide cloud coverage rises into the overcast band: clear/fair-weather night
    // keeps its full green curtains (the night-aurora gate), a storm night shows
    // NONE. Keyed on the same u_cloudCoverageAmount the cloud deck uses, so the gate
    // tracks the actual overcast level (clear ~0.45 -> 1.0, storm ~0.85 -> 0.0).
    float overcastGate = 1.0 - smoothstep(0.55, 0.72, u_cloudCoverageAmount);
    // The explicit storm floor closes the gate even if coverage state lags a
    // frame behind the active storm lighting.
    float stormGate = 1.0 - smoothstep(0.05, 0.35, u_stormSkyFloor);
    float nightEnvelope = clamp(u_auroraStrength, 0.0, 1.0) * overcastGate * stormGate;
    // Curtains hang above the horizon band; start the fade a little above y=0 so
    // nothing snaps on at the frame edge, but allow them well up the dome.
    if (nightEnvelope <= 0.0 || viewDir.y < 0.12) return vec3(0.0);

    float t = u_time * 0.06;

    // Azimuth around the dome [-pi,pi] -> [0,1], continuous and seamless so a
    // curtain does not hard-cut where the view frustum clips the dome. Height is
    // the view elevation [0 horizon.. 1 zenith].
    float az = atan(viewDir.z, viewDir.x);     // [-pi, pi]
    float azu = az / (2.0 * PI_SKY) + 0.5;     // [0, 1], wraps
    float height = clamp(viewDir.y, 0.0, 1.0);

    // --- curtain placement: a few wandering vertical sheets in azimuth ---------
    // Warp the azimuth coordinate slowly so the sheets drape and flow rather than
    // sitting on fixed meridians. fbm of (azimuth, slow time) gives the meander.
    // azu jumps from 1 back to 0 at az = +-pi. A periodic domain makes every
    // azimuth-driven noise term repeat after one turn, with curtainCoord advancing
    // exactly seven sheets. This keeps the wrap continuous (issue 1536) with one
    // evaluation per noise term instead of cross-fading duplicate evaluations.
    float meander = fbmPeriodicX(vec2(azu * 6.0, t * 1.3), 4, 6.0) - 0.5;
    // Bend each sheet with altitude. Three complete azimuth cycles keep the
    // bend and its slope continuous where the dome wraps.
    float bend = 0.12 * sin(az * 3.0 + height * 11.0 + t * 0.8);
    float curtainCoord = azu * 7.0 + meander * 2.2 + t * 0.35
                       + bend * smoothstep(0.5, 1.0, nightEnvelope);

    // RIDGE function: fract->triangular gives evenly-ish spaced sheets; sharpen
    // into narrow bright filaments (the curtain seen near edge-on). The width is
    // modulated by a second slow noise so some sheets are broad, some are thin.
    float ridgePhase = fract(curtainCoord);
    float ridge = abs(ridgePhase - 0.5) * 2.0;                    // 0 at sheet core, 1 between
    float widthMod = 0.45 + 0.40 * fbmPeriodicX(vec2(curtainCoord * (5.0 / 7.0), t), 3, 5.0);
    float sheet = 1.0 - smoothstep(0.0, widthMod, ridge);         // bright sheet cores

    // Vary sheet brightness so the curtain breaks into separate draped panels
    // rather than a uniform ring -- but as VERTICAL panels, never round blobs. The
    // panel only DIMS sheets (floor 0.45) instead of fully dropping them, so some
    // green curtain is always present whatever azimuth a view frames (the night
    // aurora gate needs a reliable green fraction in its sky ROI).
    // Lower floor (0.45 -> 0.28) so the curtains break into more distinct draped
    // panels with dark sky GAPS between them, instead of an always-on green wash
    // across the whole dome (which read as GREEN_SKY_SPECKLE). Some green is still
    // always present for the night-aurora-presence gate.
    float panelCell = floor(curtainCoord);
    float panelBlend = smoothstep(0.0, 1.0, fract(curtainCoord));
    float cellA = mod(panelCell, 7.0);
    float cellB = mod(panelCell + 1.0, 7.0);
    float panelNoise = mix(fbm(vec2(cellA * 1.7, t * 0.5), 3),
                           fbm(vec2(cellB * 1.7, t * 0.5), 3), panelBlend);
    float panel = 0.28 + 0.62 * smoothstep(0.30, 0.80, panelNoise);
    sheet *= panel;

    // --- vertical structure: striations running UP the sheet -------------------
    // Fine vertical filaments give the curtain its rayed texture; they scroll
    // upward slowly. Kept SMOOTH + low-contrast (lower amplitude + frequency) so the
    // aurora reads as soft luminous curtains rather than high-frequency green specks
    // sharp striations registered as firefly speckle in the up-view sky critique.
    float striation = 0.82 + 0.18 * fbmPeriodicX(vec2(curtainCoord * 3.0, height * 5.0 - t * 1.5), 3, 21.0);
    sheet *= striation;

    // --- height envelope: curtains hang from the upper dome --------------------
    // Feather in above the horizon (0.12 -> 0.30), brightest through the mid dome,
    // and ease off toward the zenith so the sheets read as draped, bottom-lit
    // sheets rather than a flat overhead wash.
    float lowerEdge = smoothstep(0.12, 0.30, height);
    // Extend the curtain well up the dome so its GREEN body fills the upper-sky
    // band a horizon-framed view sees (the TimeOfDaySweep night ROI is the top
    // third of the frame -> mid/high view elevation); only feather out near the
    // zenith. A too-low upper fade left only the magenta tips in that ROI and the
    // night-only aurora gate read zero green.
    float upperFade = 1.0 - smoothstep(0.78, 0.99, height);
    // Bottom-emphasis: aurora curtains are brightest along their lower fringe.
    float bottomGlow = 0.60 + 0.40 * (1.0 - smoothstep(0.12, 0.60, height));
    float vertEnv = lowerEdge * upperFade * bottomGlow;

    // Dimmer overall (0.46 -> 0.30): aurora reads as luminous curtains, not a
    // sky-filling green wash. Still clearly present in the night ROI.
    float auroraIntensity = sheet * vertEnv * nightEnvelope * 0.30;

    // Colour: a tall GREEN body  topped by a thin magenta/violet fringe
    // only near the zenith. The split is driven by HEIGHT plus a slow azimuthal
    // drift, so a single sheet grades vertically. The green is held dominant
    // through almost the whole dome (transition pushed near the zenith); the
    // TimeOfDaySweep night ROI spans view elevation ~0.43..0.97 (pitch +30, 90 deg
    // FOV, top 55%), so the green body must reach high to register the night-only
    // aurora curtain there -- only a thin violet cap sits above it.
    float hue = clamp((height - 0.74) * 3.0 + 0.16 * sin(t * 1.7 + az * 2.0), 0.0, 1.0);
    vec3 auroraColor = mix(vec3(0.12, 0.85, 0.45),   // green base
                           vec3(0.55, 0.22, 0.85),   // violet tips
                           hue);

    return auroraColor * auroraIntensity;
}

// Legacy authored gradient supplies daylight when the LUT is unavailable.
// Twilight and the night floor are composed in main() for both paths.
vec3 legacyGradient(vec3 viewDir) {
    vec3 dayTopColor = vec3(0.22, 0.45, 0.92) * u_skyTint;
    vec3 dayBottomColor = vec3(0.9, 0.95, 1.0) * u_skyTint;
    float horizonBlend = smoothstep(-0.2, 0.6, viewDir.y);
    return mix(dayBottomColor, dayTopColor, horizonBlend);
}

// Night base colour. A wide, smooth horizon-to-zenith blend (no step across the horizon row),
// lifted from near black to a dark blue. Matches SkyNightFloorBlend in SkyTwilightModel.h.
// There is no broad moon lobe: a pow-6 lobe spread tens of degrees from a low full moon and
// read as a horizon glow through astronomical night (issue #2199).
float moonElevationFade() {
    return smoothstep(-0.10, 0.25, u_moonDirection.y);
}

vec3 nightSkyFloor(vec3 viewDir) {
    const vec3 nightHorizon = vec3(0.010, 0.020, 0.050);
    const vec3 nightZenith = vec3(0.004, 0.009, 0.028);
    vec3 base = mix(nightHorizon, nightZenith, smoothstep(-0.35, 0.6, viewDir.y));
    // Diffuse moonlight through the lower atmosphere. Extinction at grazing
    // angles leaves the horizon floor intact, then the scattering column thins
    // toward the zenith. Keep this azimuth-independent so a low moon cannot
    // light up one side of the horizon. Twilight replaces it as the sun rises.
    float twilightColumn = smoothstep(0.012, 0.065, viewDir.y)
                         * (1.0 - smoothstep(0.12, 0.45, viewDir.y));
    // A wider rise meeting the falloff directly removes the flat shelf. Keep
    // the mean radiance over the low grove view and the last sky row stable.
    float nightColumn = smoothstep(0.005, 0.085, viewDir.y)
                      * (1.0 - smoothstep(0.085, 0.45, viewDir.y));
    float scattering = mix(twilightColumn, nightColumn, deepNightWeight());
    vec3 moonlight = vec3(0.048, 0.0624, 0.1104) * u_moonSkyLight;
    return base * u_nightSkyGain + moonlight * scattering * (1.0 - u_skyTwilight);
}

// Preserve the input luminance, then reduce chroma along its constant-luminance
// line until every channel fits inside the display gamut. Out-of-gamut chroma
// rolls below the boundary instead of pinning a band to it. Normalizing the tint
// alone only preserves grey inputs; clipping channels changes luminance.
vec3 preserveSkyLuminance(vec3 color, vec3 graded) {
    const vec3 lumaWeights = vec3(0.2126, 0.7152, 0.0722);
    color = clamp(color, vec3(0.0), vec3(1.0));
    graded = max(graded, vec3(0.0));
    float luminance = dot(color, lumaWeights);
    float gradedLuminance = dot(graded, lumaWeights);
    if (gradedLuminance <= 0.0) {
        return color;
    }
    vec3 chroma = graded * (luminance / gradedLuminance) - vec3(luminance);
    float saturation = 1.0;
    // Three channels: constant work per fragment, including black and white.
    for (int channel = 0; channel < 3; ++channel) {
        if (chroma[channel] > 0.0) {
            saturation = min(saturation, (1.0 - luminance) / chroma[channel]);
        } else if (chroma[channel] < 0.0) {
            saturation = min(saturation, -luminance / chroma[channel]);
        }
    }
    if (saturation < 1.0) {
        // For edge distance d and chroma c, d/c becomes d/(c + (c - d)):
        // include the overshoot, keeping safe grades and luminance unchanged.
        saturation /= 2.0 - saturation;
    }
    return clamp(vec3(luminance) + saturation * chroma, vec3(0.0), vec3(1.0));
}

void main()
{
    // isolation backdrop — flat-fill the background, skip the sky dome.
    if (u_backdropMode > 0) {
        if (u_backdropMode == 3) {  // checker (scale/alignment reference)
            vec2 c = floor(gl_FragCoord.xy / 64.0);
            float k = mod(c.x + c.y, 2.0);
            FragColor = vec4(mix(vec3(0.18), vec3(0.6, 0.1, 0.6), k), 1.0);
        } else {                    // 1 = void colour, 2 = greenscreen (via u_backdropColor)
            FragColor = vec4(u_backdropColor, 1.0);
        }
        return;
    }
    vec3 viewDir = normalize(WorldPos);
    float dayFactor = clamp(u_skyDayFactor, 0.0, 1.0);
    float nightFactor = 1.0 - dayFactor;
    // The daylight LUT/corona are not twilight models: their Mie lobe can
    // contribute neutral light while the sun is below the horizon (issue 1518).
    // Hand that interval to the explicitly coloured twilight model in both paths.
    float solarVisibility = smoothstep(-0.035, 0.0, u_sunCosZenith);

    // aerial warm-grade factors, computed once and applied POST-tonemap
    // (section 7). The dome is bright (~0.8-1.0 after exposure), which is exactly
    // the ACES saturating region where R,G,B all crush toward white -- a
    // pre-tonemap chroma tint is flattened back to neutral (the root-cause "the
    // tonemap eats the warmth" failure that left the dome too-blue at noon and
    // paradoxically BLUER at dusk). So the warm shift is applied to the FINAL
    // tonemapped color where it survives. The hue is the physical sun-path
    // transmittance (blue scattered OUT along the long aerial path), shared with
    // the sun disc / aerial fog -> one coherent warm palette, no authored color.
    vec3 aerialTrans = sunTransmittance(u_sunCosZenith);
    float aerialNorm = max(aerialTrans.r, max(aerialTrans.g, aerialTrans.b));
    vec3 aerialHue = aerialTrans / max(aerialNorm, 1e-4);   // pure hue, peak = 1
    // Deepen the hue so the bright midday sky still resolves a clearly warm
    // (pale-amber) band rather than the too-blue Rayleigh dome. R stays ~1
    // (peak), G/B pushed DOWN (exponent > 1 on a sub-unit value shrinks it). At
    // low sun the hue is already deeply red, so its weight must stay bounded.
    aerialHue = pow(clamp(aerialHue, vec3(0.0), vec3(1.0)), vec3(1.0, 1.45, 2.6));
    float aerialHorizonF = 1.0 - 0.55 * smoothstep(0.25, 1.0, max(viewDir.y, 0.0));
    float aerialTowardSun = 0.80 + 0.20 * clamp(dot(viewDir, u_sunDirection), -1.0, 1.0);
    // Sun-elevation ramp: enough at noon to lift the SkyboxVisual horizon band
    // over the warm threshold, rising to a STRONGER warm at low sun so dusk warms
    // MORE than noon (the required dusk-over-noon warm SHIFT). The luminance-
    // preserving post grade means raising noon warmth does NOT brighten the dome.
    float aerialLowSun = mix(1.05, 1.45, 1.0 - smoothstep(0.10, 0.85, u_sunCosZenith));
    // Night fade: hold the warm grade through dusk (dayFactor ~0.43); only fade
    // it out at deep night. A plain `* dayFactor` halved the warmth at dusk.
    float aerialNightFade = smoothstep(0.0, 0.22, dayFactor);
    // A broad low-sun lobe warms the sun-side horizon without a floor on the
    // opposite side. Retain only 20% of the band overhead and cap its weight at
    // 0.65: at full low-sun blend, even a pure-red hue retains 35% of the blue.
    // Blend back to the original weight as the sun climbs, leaving noon unchanged.
    float duskLobe = clamp(dot(viewDir, u_sunDirection) * 2.0, 0.0, 1.0);
    float duskBand = 1.0 - 0.80 * smoothstep(0.25, 1.0, max(viewDir.y, 0.0));
    float duskWarm = clamp(duskLobe * duskBand * 2.0, 0.0, 0.65);
    float lowSunAmount = 1.0 - smoothstep(0.10, 0.45, u_sunCosZenith);
    float aerialWarm = mix(clamp(aerialHorizonF * aerialTowardSun * aerialLowSun, 0.0, 1.0),
                           duskWarm, lowSunAmount)
                       * aerialNightFade;

    // --- 1. SCATTERING COLOR FROM THE SKY-VIEW LUT ---
    // The LUT supplies the COLOR (coherent low-sun pinks/oranges); u_skyDayFactor
    // supplies the night-darkening brightness envelope so the dome still goes
    // genuinely dark at night and stars/moon read against it.
    vec3 skyColor;
    vec3 daylightSky;
    if (u_useSkyLut != 0) {
        daylightSky = sampleSkyView(viewDir) * u_skyExposure;
        //  FIX: the night envelope must DARKEN the warm scattering, not
        // CROSS-FADE it to a fixed blue base. The old `mix(nightBase, lut,
        // dayFactor)` blended ~57% deep-blue base into the dusk dome (dayFactor
        // ~0.43 at the t=0.22 dusk), pulling the sun-side r/b DOWN below noon --
        // the "dusk got bluer" regression. Instead we (1) scale the LUT radiance
        // by dayFactor so the dome darkens through dusk into night while KEEPING
        // its warm scattering hue, and (2) add a wide smooth deep-night ADDITIVE floor
        // that only matters once dayFactor ~ 0 (true night), so stars/moon still
        // read against a dark dome. The warm low-sun palette now survives dusk.
        //  FIX (aerial reddening of the dome): the sky-view LUT in-scatter
        // is Rayleigh/multi-scatter blue-dominant at ALL sun angles, and at a low
        // sun the (faint, reddened) single-scatter is overpowered by the
        // ISOTROPIC multi-scatter blue floor, so the dome paradoxically read
        // BLUER at dusk than noon. The terrain already warms (m_sun.color carries
        // the sun-path transmittance); the DOME must redden the same way. The
        // in-scattered sunlight reaching the eye along a near-horizon / toward-sun
        // ray traversed a long atmospheric path, so it is the sun-path
        // transmittance (blue scattered OUT) that survives. We tint the dome
        // toward the chromatic sun transmittance, normalized to a pure HUE shift
        // (so luminance/exposure are preserved and noon-overhead -- neutral
        // transmittance -- is untouched), weighted by a horizon factor, a
        // toward-sun factor, and a LOW-SUN factor so the effect vanishes at high
        // noon and rises as the sun drops. This is the same transmittance the sun
        // disc + aerial fog use -> one coherent warm palette, no authored color.
        // The aerial warm grade is applied POST-tonemap (section 7) only, so it
        // does NOT darken the HDR scattering here (a pre-tonemap multiply by the
        // sub-unit warm hue dimmed the dome and broke the noon>dusk luminance
        // ordering). The LUT radiance feeds the tonemap at full brightness.
    } else {
        daylightSky = legacyGradient(viewDir);
    }
    vec3 nightFloor = nightSkyFloor(viewDir);
    skyColor = (daylightSky * dayFactor * solarVisibility + nightFloor * nightFactor) * u_atmosDensity;
    skyColor += twilightGlow(viewDir) * nightFactor * u_atmosDensity;

    // --- 2. SUN DISC (colored by the transmittance toward the sun) ---
    float sunDot = dot(viewDir, u_sunDirection);
    // Sun disc / corona ride dayFactor so a low dusk sun renders a soft warm disc
    // and the disc fades out below the horizon.
    float sunMask = smoothstep(0.9985, 0.9999, sunDot) * dayFactor;
    //  ( part B): NOON sun-disc localization. At a HIGH sun the broad
    // pow(sunDot,32) corona washed a wide swath of the already-bright pale dome up
    // past the disc-detection luminance, so the SkyboxVisual "brightest cluster
    // sits at the sun" check could not localize (cluster_fraction ~0.22 vs 0.6).
    // Tighten the corona's angular falloff as the sun climbs (steeper exponent +
    // lower gain at high sun) so the high-noon corona collapses to a tight halo
    // hugging the disc, and add a punchy localized disc CORE at the true sun
    // position so the brightest pixels concentrate there. Gated on u_sunCosZenith
    // so DAWN/DUSK (low sun) keep their original soft warm corona untouched
    // (TimeOfDaySweep dusk warmth + sun-glow are unaffected). Render-only.
    float highSun = smoothstep(0.45, 0.85, u_sunCosZenith); // 0 low sun -> 1 high noon
    // Corona exponent: 32 at low sun (soft) -> 220 at high noon (tight halo).
    float coronaExp = mix(32.0, 220.0, highSun);
    // Corona gain: 0.5 at low sun (unchanged) -> 0.22 at high noon (dimmer halo
    // so the dome around the sun stops blowing out past the disc threshold).
    float coronaGain = mix(0.5, 0.22, highSun);
    float sunCorona = pow(max(0.0, sunDot), coronaExp) * dayFactor * coronaGain;
    sunCorona *= smoothstep(0.0, 0.2, viewDir.y); // fade near horizon
    // Tight high-sun disc core: a narrow, bright punch right at the sun so the
    // brightest cluster localizes at the true sun position at noon. Only adds at
    // high sun (highSun gate); low sun keeps the original sunMask disc alone.
    float sunCore = smoothstep(0.99965, 0.99995, sunDot) * dayFactor * highSun;

    // the disc color IS the atmospheric transmittance toward the sun
    // (same LUT the lighting pass + aerial fog read). At low sun the long path
    // eats blue first, so the disc reddens to deep orange coherently with the
    // warm horizon scattering -- no hand-authored sunset color.
    vec3 sunTrans = sunTransmittance(u_sunCosZenith);
    vec3 sunColor = sunTrans * 4.0;
    skyColor += sunColor * (sunMask + sunCorona + sunCore * 2.2) * solarVisibility;

    // --- 3. MOON ---
    float moonDot = dot(viewDir, u_moonDirection);
    float moonMask = smoothstep(0.996, 0.9999, moonDot) * nightFactor;
    // Tight aureole (half-strength within about 4 degrees) that fades as the moon sinks,
    // so a low or set moon does not leave a broad glow on the horizon. pow 48 still added
    // about 40% of the night floor 20 degrees from a low full moon (issue #2199).
    float moonGlow = pow(max(0.0, moonDot), 256.0) * nightFactor * 0.16 * moonElevationFade();
    float craterNoise = fbm(viewDir.xy * 25.0, 4);
    vec3 moonSurface = vec3(0.8, 0.8, 0.7) * (0.7 + 0.3 * craterNoise);
    vec3 moonGlowColor = vec3(0.8, 0.9, 1.0) * moonGlow;
    skyColor = mix(skyColor + moonGlowColor, moonSurface, moonMask);

    // --- STARS (before clouds so the cloud layer OCCLUDES them) ---
    // Stars were added AFTER the clouds, so they shone through overcast. Adding them
    // into the base sky here means renderClouds' front-to-back composite covers them
    // wherever there is cloud, and leaves them where the sky is clear.
    skyColor += renderStars(viewDir, nightFactor);

    // Aurora lies above the cloud slab and shares its occlusion with stars.
    skyColor += renderAurora(viewDir, dayFactor);

    // --- 4. CLOUDS WITH ATMOSPHERIC LIGHTING ---
    skyColor = renderClouds(viewDir, skyColor, dayFactor);

    // --- 7. HDR TONEMAPPING AND COLOR GRADE ---
    // The filmic fit asymptotes above one. Bound its result before grading and
    // fractional powers, including very bright LUT radiance and cloud highlights.
    skyColor = clamp(skyColor * (2.51 * skyColor + 0.03)
                     / (skyColor * (2.43 * skyColor + 0.59) + 0.14), 0.0, 1.0);
    vec3 graded = skyColor;
    // The fallback intentionally has no aerial grade: its gradient has no scattering hue.
    // Both paths share the twilight and night composition above.
    if (u_useSkyLut != 0) {
        vec3 tint = mix(vec3(1.0), aerialHue, clamp(aerialWarm, 0.0, 1.0));
        graded *= tint;

        // Remove a low-sun green lead before luminance/gamut correction. Keep
        // deep-night stars and aurora, and the high-sun gradient, untouched.
        float brightDome = smoothstep(0.08, 0.40, dot(skyColor, vec3(0.2126, 0.7152, 0.0722)));
        float lowSunGate = 1.0 - smoothstep(0.55, 0.78, u_sunCosZenith);
        // Ease green toward the subordinate blue as well as red so removing
        // a green lead produces amber rather than equal-red/green yellow.
        float warmGreen = mix(graded.r, min(graded.r, graded.b), 0.25);
        float greenLead = max(graded.g - max(warmGreen, graded.b), 0.0);
        graded.g -= greenLead * brightDome * lowSunGate
                    * clamp(aerialNightFade, 0.0, 1.0);
    }
    // Include the fantasy channel powers in the same luminance-preserving grade.
    // Night uses unit exponents, retaining the supplied cloud/aurora palette.
    graded = pow(graded, mix(vec3(1.0), vec3(0.9, 0.95, 1.05), dayFactor));
    skyColor = preserveSkyLuminance(skyColor, graded);

    // Gamma precedes the localized white core. Reserve only the top display
    // highlights for that core: ordinary dome, halo and clouds stop at 252/255
    // after quantization. Midtones and the night floor retain their brightness.
    skyColor = min(pow(skyColor, vec3(1.0/2.2)), vec3(0.99));

    // A tight high-sun core is the sole display-white emitter in the sky.
    // Low sun retains its warm disc and night retains its stars/moon/aurora.
    {
        float discCore = smoothstep(0.99975, 0.99997, sunDot)
                         * highSun * dayFactor * smoothstep(0.05, 0.20, viewDir.y);
        skyColor = mix(skyColor, vec3(1.0), clamp(discCore, 0.0, 1.0));
    }

    FragColor = vec4(skyColor, 1.0);
}
