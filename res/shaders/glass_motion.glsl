// The additive R8 attachment saturates on a second layer or a single
// untrackable sample. No per-layer velocity or depth is retained.
layout (location = 2) out float outDivergence;
uniform bool u_trackGlass;
uniform bool u_transformsChanged;
uniform mat4 u_previousViewProjection;
uniform sampler2D u_opaqueDepth;
uniform sampler2D u_opaqueMotion;

bool rejectGlass = false;

void checkRefraction(vec2 uv, vec2 offset) {
    if (!u_trackGlass || rejectGlass) return;
    vec2 tap = uv + offset;
    rejectGlass = length(offset * u_screenSize) > 1.0 ||
                  any(lessThan(tap, vec2(0.0))) || any(greaterThanEqual(tap, vec2(1.0)));
    if (rejectGlass || all(equal(offset, vec2(0.0)))) return;

    // A subpixel bilinear footprint can straddle an edge even when the
    // nearest depth texel is unchanged. Check the adjacent contributing taps.
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 stepPx = ivec2(sign(offset));
    ivec2 q = clamp(p + stepPx, ivec2(0), textureSize(u_opaqueDepth, 0) - 1);
    float depth = texelFetch(u_opaqueDepth, p, 0).r;
    rejectGlass = depth != texelFetch(u_opaqueDepth, q, 0).r ||
                  depth != texelFetch(u_opaqueDepth, ivec2(q.x, p.y), 0).r ||
                  depth != texelFetch(u_opaqueDepth, ivec2(p.x, q.y), 0).r;
}

float glassDivergence(vec2 uv) {
    if (!u_trackGlass) return 0.0;
    if (rejectGlass || u_transformsChanged) return 1.0;
    vec4 previous = u_previousViewProjection * vec4(vWorldPos, 1.0);
    if (previous.w <= 0.0) return 1.0;
    vec2 velocity = (previous.xy / previous.w * 0.5 + 0.5 - uv) * u_screenSize;
    vec2 opaque = -0.5 * texelFetch(u_opaqueMotion, ivec2(gl_FragCoord.xy), 0).rg * u_screenSize;
    // A fixed pane deliberately tracks the moving object behind it.
    if (length(velocity) > 0.001 && length(velocity - opaque) > 1.0) return 1.0;
    return 0.5;
}
