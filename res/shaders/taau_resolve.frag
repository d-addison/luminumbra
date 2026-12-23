#version 450 core
//  TAAU resolve: temporal anti-aliasing (and the hook for upsampling). Blends the current
// jittered HDR frame with the motion-reprojected history, rejecting ghosting via a 3x3
// neighborhood AABB clamp of the history toward the current color box. Halton sub-pixel jitter on
// the G-buffer projection (applied in RenderPipeline) supplies the sub-sample variation that the
// history accumulation turns into anti-aliasing. Flag-gated (render.taau); OFF -> this pass never
// runs and the lighting color blits straight through (byte-identical default).
in vec2 TexCoords;
out vec4 FragColor;

uniform sampler2D u_current;    // this frame's lit HDR color (RGBA16F)
uniform sampler2D u_history;    // previous resolved color (RGBA16F)
uniform sampler2D u_motion;     // RG16F screen motion vector (NDC delta = curr - prev), G-buffer
uniform sampler2D u_sceneDepth; // reversed-Z: cleared depth has no geometry motion
uniform sampler2D u_reactive;
uniform sampler2D u_composition;
uniform sampler2D u_disocclusion;
uniform int u_masked;
uniform int u_resolveMode; // 0 color, 1 render-sized correspondence, 2 private history alpha
uniform vec2 u_texel;           // 1 / screen size
uniform float u_blend;          // history weight when stable (e.g. 0.9); first frame forced to 0
uniform float u_sharpness;      // post-resolve unsharp strength (recovers temporal-blur softness)
uniform int u_history_valid;    // 0 on the first frame / after a resize -> use current only

vec2 currentUv(vec2 uv) {
    // Clamp to texel centres, including when upsampling: the lighting input can
    // have REPEAT addressing, and filtering must never reach the opposite edge.
    return clamp(uv, u_texel * 0.5, vec2(1.0) - u_texel * 0.5);
}

vec3 sharpenLuma(vec3 color, vec3 mean, vec3 lower, vec3 upper) {
    const vec3 weights = vec3(0.2126, 0.7152, 0.0722);
    float luminance = dot(color, weights);
    float detail = luminance - dot(mean, weights);
    // Bound the shared adjustment, not individual RGB channels: independently
    // clipping a channel at a silhouette changes hue and feeds it into history.
    float gain = max(1.0 + u_sharpness * detail / max(luminance, 1e-6), 0.0);
    vec3 delta = color * (gain - 1.0);
    float fraction = 1.0;
    // Three channels only; color is already inside the current neighborhood box.
    for (int channel = 0; channel < 3; ++channel) {
        if (delta[channel] > 0.0) {
            fraction = min(fraction, (upper[channel] - color[channel]) / delta[channel]);
        } else if (delta[channel] < 0.0) {
            fraction = min(fraction, (lower[channel] - color[channel]) / delta[channel]);
        }
    }
    return color * (1.0 + clamp(fraction, 0.0, 1.0) * (gain - 1.0));
}

// The G-buffer uses current-minus-previous NDC. Convert once to the wrapper's
// top-left, previous-minus-current pixel convention without rewriting it.
vec2 historyUv(vec2 motion) {
    vec2 pixels = motion * vec2(-0.5, 0.5) / u_texel;
    return TexCoords + pixels * vec2(1.0, -1.0) * u_texel;
}

void main() {
    if (u_resolveMode != 0) {
        float depth = texture(u_sceneDepth, TexCoords).r;
        bool covered = texture(u_composition, TexCoords).r > 0.0;
        // Compare at the precision of the RGBA16F history. Its sign also
        // detects a moving silhouette entering or leaving a stationary pane.
        float stored = unpackHalf2x16(packHalf2x16(vec2(depth, 0.0))).x;
        float metadata = covered ? -stored : stored;
        if (u_resolveMode == 2) {
            FragColor = vec4(0.0, 0.0, 0.0, metadata);
            return;
        }
        vec2 prev = historyUv(texture(u_motion, TexCoords).rg);
        bool reject = u_history_valid == 0 || stored <= 0.0 ||
                      !all(greaterThanEqual(prev, vec2(0.0))) || !all(lessThan(prev, vec2(1.0)));
        if (!reject) {
            ivec2 prior = ivec2(prev * vec2(textureSize(u_history, 0)));
            reject = texelFetch(u_history, prior, 0).a != metadata;
        }
        FragColor = vec4(reject ? 1.0 : 0.0);
        return;
    }
    vec3 curr = texture(u_current, currentUv(TexCoords)).rgb;
    // The feedback blit copies all four channels. Keep the current frame's
    // water coverage at the nearest texel, independent of history and filtering.
    ivec2 texel = ivec2(currentUv(TexCoords) * vec2(textureSize(u_current, 0)));
    float domeMask = texelFetch(u_current, texel, 0).a;

    float reactive = 0.0;
    if (u_masked != 0) {
        reactive = max(texelFetch(u_reactive, texel, 0).r,
                       texelFetch(u_composition, texel, 0).r);
        if (reactive >= 1.0 || texelFetch(u_disocclusion, texel, 0).r > 0.0) {
            FragColor = vec4(curr, domeMask);
            return;
        }
    }

    // The sky is drawn after the G-buffer and has no motion vectors. Reusing
    // zero-motion history smears moving clouds/camera turns; sharpening that
    // stale color independently per channel creates cyan cloud fringes.
    // Keep temporal edge coverage when jitter puts a silhouette pixel on sky.
    float skyDepth = texture(u_sceneDepth, TexCoords).r;
    if (skyDepth <= 0.0) {
        // Clamp the fixed 3x3 scan at image borders instead of wrapping.
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                vec2 depthUV = clamp(TexCoords + vec2(float(dx), float(dy)) * u_texel,
                                     vec2(0.0), vec2(1.0));
                skyDepth = max(skyDepth, texture(u_sceneDepth, depthUV).r);
            }
        }
    }
    if (u_history_valid == 0 || skyDepth <= 0.0) {
        FragColor = vec4(curr, domeMask);
        return;
    }

    // Reproject: previous UV = current UV - motionNDC * 0.5 (uv = ndc*0.5+0.5, so duv = dndc*0.5).
    vec2 motion = texture(u_motion, currentUv(TexCoords)).rg;
    vec2 histUV = historyUv(motion);

    // Disoccluded / off-screen history: no reliable sample -> keep the current pixel (no ghosting).
    if (histUV.x < 0.0 || histUV.x >= 1.0 || histUV.y < 0.0 || histUV.y >= 1.0) {
        FragColor = vec4(curr, domeMask);
        return;
    }

    vec3 hist = texture(u_history, histUV).rgb;

    // Anti-ghosting: clamp the (possibly stale) history into the 3x3 current-color AABB so a
    // surface that changed shading/occlusion this frame cannot drag an old color forward.
    vec3 nmin = curr;
    vec3 nmax = curr;
    vec3 nsum = curr; // 3x3 sum (incl. centre) -> mean, for the unsharp sharpen below
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0)
                continue;
            vec2 sampleUV = currentUv(TexCoords + vec2(float(dx), float(dy)) * u_texel);
            vec3 c = texture(u_current, sampleUV).rgb;
            nmin = min(nmin, c);
            nmax = max(nmax, c);
            nsum += c;
        }
    }
    float speed = length(motion);
    float blend = u_blend * (1.0 - clamp(speed * 8.0, 0.0, 1.0) * 0.6);
    if (u_masked != 0) {
        // Large radiance changes on stationary receivers include moving tint
        // shadows. Reject these before clamping obscures their magnitude.
        const float excursion = 16.0 / 255.0;
        if (speed == 0.0 && any(greaterThan(abs(hist - curr), vec3(excursion))))
            reactive = 1.0;
        nmin = max(nmin, curr - excursion);
        nmax = min(nmax, curr + excursion);
        blend = (1.0 - reactive) * 0.5;
    }
    hist = clamp(hist, nmin, nmax);
    vec3 resolved = mix(curr, hist, blend);

    // Never sharpen a rejected sample, a composite or a moving silhouette.
    vec3 mean = nsum * (1.0 / 9.0);
    if (u_masked == 0 || (reactive == 0.0 && speed == 0.0))
        resolved = sharpenLuma(resolved, mean, nmin, nmax);
    FragColor = vec4(resolved, domeMask);
}
