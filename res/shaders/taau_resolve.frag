#version 450 core
//  TAAU resolve: temporal anti-aliasing (and the hook for upsampling). Blends the current
// jittered HDR frame with the motion-reprojected history, rejecting ghosting via a 3x3
// neighborhood AABB clamp of the history toward the current color box. Halton sub-pixel jitter on
// the G-buffer projection (applied in RenderPipeline) supplies the sub-sample variation that the
// history accumulation turns into anti-aliasing. Flag-gated (render.taau); OFF -> this pass never
// runs and the lighting color blits straight through (byte-identical default).
in vec2 TexCoords;
layout(location = 0) out vec4 FragColor;
layout(location = 1) out float HistoryDepth;

uniform sampler2D u_current;    // this frame's lit HDR color (RGBA16F)
uniform sampler2D u_history;    // previous resolved color (RGBA16F)
uniform sampler2D u_motion;     // RG16F previous minus current, right/down render pixels
uniform sampler2D u_sceneDepth; // reversed-Z: cleared depth has no geometry motion
uniform sampler2D u_historyDepth;
uniform mat4 u_previousClip = mat4(1.0);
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

void main() {
    vec3 curr = texture(u_current, currentUv(TexCoords)).rgb;
    // The feedback blit copies all four channels. Keep the current frame's
    // water coverage at the nearest texel, independent of history and filtering.
    ivec2 texel = ivec2(currentUv(TexCoords) * vec2(textureSize(u_current, 0)));
    float domeMask = texelFetch(u_current, texel, 0).a;

    // The sky is drawn after the G-buffer and has no motion vectors. Reusing
    // zero-motion history smears moving clouds/camera turns; sharpening that
    // stale color independently per channel creates cyan cloud fringes.
    // Keep temporal edge coverage when jitter puts a silhouette pixel on sky.
    // Store the actual surface on every path, including sky and reset frames.
    // Only the sky coverage decision uses the neighbourhood maximum.
    ivec2 size = textureSize(u_sceneDepth, 0);
    ivec2 surface = ivec2(TexCoords * vec2(size));
    HistoryDepth = texelFetch(u_sceneDepth, surface, 0).r;
    float skyDepth = HistoryDepth;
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

    // GL texture coordinates increase upward. The vector's Y axis points down.
    vec2 motion = texture(u_motion, currentUv(TexCoords)).rg;
    vec2 deltaUV = motion * u_texel * vec2(1.0, -1.0);
    vec2 histUV = TexCoords + deltaUV;

    // Disoccluded / off-screen history: no reliable sample -> keep the current pixel (no ghosting).
    if (!(histUV.x >= 0.0 && histUV.x < 1.0 && histUV.y > 0.0 && histUV.y <= 1.0)) {
        FragColor = vec4(curr, domeMask);
        return;
    }

    // Motion gives the previous XY, including object motion. Transform the
    // current depth into the prior camera's reversed-Z space for comparison.
    vec2 ndc = (vec2(surface) + 0.5) * (2.0 / vec2(size)) - 1.0;
    vec4 prior = u_previousClip * vec4(ndc, HistoryDepth, 1.0);
    float expected = 0.0;
    if (HistoryDepth > 0.0)
        expected = prior.w > 0.0 ? prior.z / prior.w : -1.0;
    ivec2 extent = textureSize(u_historyDepth, 0);
    // The top-left convention includes y=1 and excludes y=0 in GL.
    ivec2 previous = ivec2(histUV.x * float(extent.x), ceil(histUV.y * float(extent.y)) - 1.0);
    float stored = texelFetch(u_historyDepth, previous, 0).r;
    // Relative tolerance keeps clear distinct from even very distant geometry.
    float tolerance = max(expected, stored) / 1024.0;
    if ((HistoryDepth > 0.0 && expected <= 0.0) ||
        !(expected >= 0.0 && expected <= 1.0 && abs(stored - expected) <= tolerance)) {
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
    hist = clamp(hist, nmin, nmax);

    // Blend more toward history where motion is small (stable -> accumulate AA); fall toward the
    // current frame under fast motion so reprojection error / smearing stays bounded.
    float speed = 2.0 * length(deltaUV);
    float blend = u_blend * (1.0 - clamp(speed * 8.0, 0.0, 1.0) * 0.6);
    vec3 resolved = mix(curr, hist, blend);

    vec3 mean = nsum * (1.0 / 9.0);
    resolved = sharpenLuma(resolved, mean, nmin, nmax);
    FragColor = vec4(resolved, domeMask);
}
