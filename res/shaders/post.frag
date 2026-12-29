#version 450 core
// The only display transform. Every scene pass writes linear HDR radiance; this
// draw adds bloom, applies exposure, the fitted ACES curve, the grade, gamma
// and the optional look table exactly once (see docs/hdr-post.md).
in vec2 TexCoords;
out vec4 FragColor;
uniform sampler2D u_scene;
uniform sampler2D u_bloom;
uniform sampler3D u_lookLut;
// Reversed-Z G-buffer depth: the cleared sky dome reads exactly zero.
uniform sampler2D u_sceneDepth;
// 1 when world depth is bound. Only uncovered dome skips the grade and floor.
uniform int u_skyDomeUngraded = 0;

// 0 presents. 1 extracts and downsamples, 2 downsamples, 3 upsamples and adds
// the same-scale level bound to u_bloom.
uniform int u_bloomStage = 0;
uniform float u_bloomGain = 0.0;
uniform int u_lutEnabled = 0;
// The studio clears uncovered texels to an authored display colour, alpha zero.
uniform int u_staticStudio = 0;
uniform float u_exposure = 1.0;
uniform float u_saturation = 1.0;
uniform float u_contrast = 1.0;
uniform vec3 u_lightWarmth = vec3(1.0);
uniform vec3 u_shadowTint = vec3(1.0);
uniform vec3 u_highlightTint = vec3(1.0);
uniform float u_splitToneStrength = 0.0;
// The authored look (docs/lighting-settings.md). Zero skips it entirely.
uniform int u_lookEnabled = 0;
uniform float u_lookToneCurve = 1.0;
uniform vec3 u_lookRampLow = vec3(1.0);
uniform vec3 u_lookRampHigh = vec3(1.0);
uniform float u_lookQuantization = 0.0;
uniform float u_lookBanding = 0.0;

// Scene units. Nothing at or below the threshold contributes. The quadratic
// knee joins the linear segment with matching value and slope at 2 * knee.
const float BLOOM_THRESHOLD = 1.0;
const float BLOOM_KNEE = 0.5;

vec3 bloomExtract(vec3 color) {
    color = max(color, vec3(0.0));
    float peak = max(color.r, max(color.g, color.b));
    float over = peak - BLOOM_THRESHOLD;
    if (over <= 0.0)
        return vec3(0.0);
    float kept = over < 2.0 * BLOOM_KNEE ? over * over / (4.0 * BLOOM_KNEE) : over - BLOOM_KNEE;
    return color * (kept / peak);
}

vec3 bloomTap(vec2 uv) {
    vec3 color = texture(u_scene, uv).rgb;
    return u_bloomStage == 1 ? bloomExtract(color) : color;
}

// Dual-Kawase downsample: the centre plus four diagonal half-texel taps.
vec3 bloomDown() {
    vec2 offset = 0.5 / vec2(textureSize(u_scene, 0));
    vec3 sum = bloomTap(TexCoords) * 4.0;
    sum += bloomTap(TexCoords + vec2(-offset.x, -offset.y));
    sum += bloomTap(TexCoords + vec2(offset.x, -offset.y));
    sum += bloomTap(TexCoords + vec2(-offset.x, offset.y));
    sum += bloomTap(TexCoords + vec2(offset.x, offset.y));
    return sum / 8.0;
}

// Dual-Kawase upsample tent over the coarser level, averaged with the finer one.
vec3 bloomUp() {
    vec2 offset = 0.5 / vec2(textureSize(u_scene, 0));
    vec3 sum = texture(u_scene, TexCoords + vec2(-2.0 * offset.x, 0.0)).rgb;
    sum += texture(u_scene, TexCoords + vec2(2.0 * offset.x, 0.0)).rgb;
    sum += texture(u_scene, TexCoords + vec2(0.0, -2.0 * offset.y)).rgb;
    sum += texture(u_scene, TexCoords + vec2(0.0, 2.0 * offset.y)).rgb;
    sum += texture(u_scene, TexCoords + vec2(-offset.x, -offset.y)).rgb * 2.0;
    sum += texture(u_scene, TexCoords + vec2(offset.x, -offset.y)).rgb * 2.0;
    sum += texture(u_scene, TexCoords + vec2(-offset.x, offset.y)).rgb * 2.0;
    sum += texture(u_scene, TexCoords + vec2(offset.x, offset.y)).rgb * 2.0;
    return 0.5 * (sum / 12.0 + texture(u_bloom, TexCoords).rgb);
}

// The cinematic grade, gamma and display floor for tonemapped [0,1] colour.
vec3 gradeForDisplay(vec3 color) {
    // Restore the saturation and contrast the filmic curve washes out, in
    // tonemapped [0,1] space. Neutral uniforms leave the curve unchanged.
    float gradeLuma = dot(color, vec3(0.2126, 0.7152, 0.0722));
    color = mix(vec3(gradeLuma), color, u_saturation);
    // Endpoint-preserving luminance contrast scales RGB together, so shaded
    // material detail survives and black stays black.
    float y = clamp(gradeLuma, 0.0, 1.0);
    float contrast = max(u_contrast, 0.01);
    float toe = min(y, 1.0 - y);
    float curvedToe = toe / (contrast + (1.0 - contrast) * 2.0 * toe);
    float gradedY = y < 0.5 ? curvedToe : 1.0 - curvedToe;
    color = clamp(color * (gradedY / max(y, 0.000001)), 0.0, 1.0);
    // Cinematic split-tone: cool shadows to warm highlights, blended by luma.
    float toneT = smoothstep(0.12, 0.88, gradeLuma);
    vec3 splitTint = mix(u_shadowTint, u_highlightTint, toneT);
    color = mix(color, color * splitTint, clamp(u_splitToneStrength, 0.0, 1.0));
    color *= u_lightWarmth;
    color = clamp(color, 0.0, 1.0);

    color = pow(color, vec3(1.0 / 2.2));
    // A tiny floor keeps lit dark surfaces out of the PlayerView void-cluster
    // band (max channel <= 2/255) while staying inside the night-darkness band.
    color = max(color, vec3(4.0 / 255.0));
    return color;
}

const vec3 LOOK_LUMA = vec3(0.2126, 0.7152, 0.0722);
const float LOOK_BANDS = 8.0;
const float LOOK_STEPS = 15.0;

// Tone curve and colour ramp, on the filmic curve's linear [0,1] output. A
// curve above one deepens the midtones and keeps black and white in place.
vec3 lookCurveAndRamp(vec3 color) {
    color = pow(clamp(color, 0.0, 1.0), vec3(max(u_lookToneCurve, 0.01)));
    color *= mix(u_lookRampLow, u_lookRampHigh, dot(color, LOOK_LUMA));
    return clamp(color, 0.0, 1.0);
}

// Light bands with a soft step between them, like paint edges, then flatter
// colour steps. The darkest band stays smooth so night scenes keep their detail. Both work on display-encoded values so shadows get their share.
vec3 lookPosterise(vec3 color) {
    float luma = dot(color, LOOK_LUMA);
    if (u_lookBanding > 0.0 && luma > 0.0) {
        float band = luma * LOOK_BANDS;
        float stepped = band < 1.0 ? luma : (floor(band) + smoothstep(0.35, 0.65, fract(band))) / LOOK_BANDS;
        color *= mix(1.0, stepped / luma, clamp(u_lookBanding, 0.0, 1.0));
    }
    vec3 steps = floor(color * LOOK_STEPS + 0.5) / LOOK_STEPS;
    color = mix(color, steps, clamp(u_lookQuantization, 0.0, 1.0));
    return clamp(color, 0.0, 1.0);
}

void main()
{
    if (u_bloomStage == 1 || u_bloomStage == 2) {
        FragColor = vec4(bloomDown(), 1.0);
        return;
    }
    if (u_bloomStage == 3) {
        FragColor = vec4(bloomUp(), 1.0);
        return;
    }
    // Clamp to source texel centres so internal-to-destination bilinear sampling
    // matches GL_LINEAR blits even when the source texture uses repeat wrapping.
    vec2 halfTexel = 0.5 / vec2(textureSize(u_scene, 0));
    vec4 scene = texture(u_scene, clamp(TexCoords, halfTexel, 1.0 - halfTexel));
    if (u_staticStudio != 0 && scene.a == 0.0) {
        FragColor = scene;
        return;
    }
    vec3 color = max(scene.rgb, vec3(0.0));
    if (u_bloomGain > 0.0)
        color += u_bloomGain * texture(u_bloom, TexCoords).rgb;

    // Exposure lifts midtones before the filmic curve.
    color *= u_exposure;
    color = color * (2.51 * color + 0.03) / (color * (2.43 * color + 0.59) + 0.14);
    if (u_lookEnabled != 0)
        color = lookCurveAndRamp(color);

    // The dome authors its own colour for exposure and this curve alone, so its
    // stars and moon keep that look: no grade, no floor, the look LUT still applies.
    bool skyDome = false;
    if (u_skyDomeUngraded != 0) {
        ivec2 depthSize = textureSize(u_sceneDepth, 0);
        ivec2 depthTexel = clamp(ivec2(TexCoords * vec2(depthSize)), ivec2(0), depthSize - 1);
        bool clearedDepth = texelFetch(u_sceneDepth, depthTexel, 0).r == 0.0;
        // Both dome paths write one. Water reduces alpha and particles clear
        // it. Fetch the same internal texel as depth so upscaling cannot spread
        // the grade to an adjacent sky pixel through bilinear filtering.
        skyDome = clearedDepth && texelFetch(u_scene, depthTexel, 0).a == 1.0;
        scene.a = 1.0; // The world is opaque at presentation. Studio keeps its own alpha.
    }
    if (skyDome) {
        color = pow(clamp(color, 0.0, 1.0), vec3(1.0 / 2.2));
    } else {
        color = gradeForDisplay(color);
    }
    if (u_lookEnabled != 0) {
        color = lookPosterise(color);
        if (!skyDome)
            color = max(color, vec3(4.0 / 255.0)); // keep the grade's display floor
    }

    if (u_lutEnabled != 0) {
        vec3 size = vec3(textureSize(u_lookLut, 0));
        vec3 uvw = color * (size - 1.0) / size + 0.5 / size;
        color = texture(u_lookLut, uvw).rgb;
    }
    FragColor = vec4(color, scene.a);
}
