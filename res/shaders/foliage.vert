#version 450 core
#include "season_ramp.glsl"

// ===========================================================================
// instanced foliage scatter vertex stage.
//
// One instanced CROSSED blade/clutter sprite per scatter instance, drawn from
// the persistent-mapped FoliageInstance pool (FoliagePass). Each instance is a
// pair of vertical (world-up) cards crossed at 90 degrees so the blade reads as
// upright ground cover from ANY view angle (a single flat card read as a neon
// playing-card decal from the down-pitched cells -- ).
// The 12 verts per instance are two quads (2 triangles each) generated from
// gl_VertexID; NO geometry shader (the Shader class is vert+frag only), matching
// the  ParticlePass. Draw: glDrawArraysInstanced(GL_TRIANGLES, 0, 12, count).
//
// WIND SWAY (documented design): the TOP of each card is displaced by the
// per-instance wind vector (the  wind field sampled CPU-side and packed into
// the instance) scaled by the per-archetype sway flag. The base stays pinned to
// the ground so the card  from the root.: the sway never feeds
// the sim/world_hash (one-way, regression contract).
//
// Visibility comes from the camera frustum, distance fade, and scene depth.
// Uphill and down-pitched terrain can occupy any part of the screen.
//
// Per-instance attributes come from the 40-byte FoliageInstance:
//   0: pos (vec3)        ground anchor (world)
//   1: size (vec2)       half-width / height (world units)
//   2: color (rgba8)     albedo tint (a = sway flag scale 0..1)
//   3: sway (vec2)       per-instance raw wind input (world XZ)
//   4: phase (f16)       per-instance sway phase offset (radians)
//   5: facing (f16)      yaw of the card in the XZ plane (radians)
//   6: rampIndex (f32)   one-based seasonal palette index, plus 1024 * cover
//                        surface page (0 = the procedural blade, no page)
// ===========================================================================

layout (location = 0) in vec3  aPos;
layout (location = 1) in vec2  aSize;
layout (location = 2) in vec4  aColor;
layout (location = 3) in vec2  aSway;
layout (location = 4) in float aPhase;
layout (location = 5) in float aFacing;
layout (location = 6) in float aRampIndex;

// Four keys packed per channel, matching SeasonRamp::Pack.
uniform uvec3 u_seasonRamps[256];
const int COVER_PAGES = 16;
uniform vec4 u_coverPage[COVER_PAGES * 3];

uniform mat4  u_view;
uniform mat4  u_projection;
uniform vec3  u_cameraPos;
uniform vec3  u_prevCameraPos;
uniform float u_time;
uniform float u_prevTime = 0.0;
uniform mat4  u_prev_view_proj = mat4(0.0);
uniform mat4  u_unjittered_view_proj = mat4(0.0);
uniform vec2  u_jitter_ndc = vec2(0.0);
uniform int   u_swayMotionEnabled = 1;
uniform float u_swayAmplitude; // global sway strength multiplier
uniform float u_swaySpeed;     // global sway oscillation speed
uniform float u_fadeStart;     // world distance where foliage begins fading
uniform float u_fadeEnd;       // world distance where foliage is fully gone

out VS_OUT {
    vec2  texCoord;
    vec4  color;
    float fade;       // [0,1] distance fade (0 == culled at the tip)
    float heightT;    // 0 at the blade root.. 1 at the tip (base-to-tip gradient)
    vec3  worldPos;
    vec3  worldNormal;
    vec4  currClip;   // unjittered current clip position (for motion vectors)
    vec4  prevClip;   // unjittered previous clip position (previous-time sway)
    flat int coverPage; // one-based cover surface page, 0 for the procedural blade
} vs_out;

// Consolidated wind sway displacement at a given wall-clock time. Both current
// and previous frames apply identical math to the undisplaced position so the
// emitted motion vector tracks the exact per-frame sway delta under jitter.
vec3 foliageSway(vec3 base, float bend, float swayScale, float t) {
    float osc = sin(t * u_swaySpeed + aPhase);
    vec2 windDisp = aSway * u_swayAmplitude * swayScale * bend * (0.6 + 0.4 * osc);
    // Wind is a field velocity, not a blade-size multiplier. Bound displacement
    // by this blade's height so short ground cover cannot stretch into long spikes.
    float maxBend = max(aSize.y, 0.0) * 0.45 * bend;
    windDisp *= min(1.0, maxBend / max(length(windDisp), 0.0001));
    base.x += windDisp.x;
    base.z += windDisp.y;
    return base;
}

// Emit a degenerate (off-screen) vertex so an entire blade is culled cheaply.
void emitCulled(vec3 worldPos) {
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0); // outside clip space -> clipped
    vs_out.texCoord = vec2(0.0);
    vs_out.color = vec4(0.0);
    vs_out.fade = 0.0;
    vs_out.heightT = 0.0;
    vs_out.worldPos = worldPos;
    vs_out.worldNormal = vec3(0.0, 1.0, 0.0);
    vs_out.currClip = vec4(0.0);
    vs_out.prevClip = vec4(0.0);
    vs_out.coverPage = 0;
}

void main() {
    // All vertices share the root distance. Increasing edges keep smoothstep
    // defined on both backends. Skip even the wind calculation outside the ring.
    float dist = length(aPos - u_cameraPos);
    float distT = (dist - u_fadeStart) / max(0.001, u_fadeEnd - u_fadeStart);
    float fade = 1.0 - smoothstep(0.0, 1.0, distT);
    // Even full silhouette coverage is discarded below this alpha in foliage.frag.
    if (fade < 0.02) {
        emitCulled(aPos);
        return;
    }

    // Two crossed quads, 6 verts each (two triangles): vertex within a quad is
    // gl_VertexID % 6, the quad index is gl_VertexID / 6 (0 or 1). The two quads
    // share the same base anchor but are rotated 90 degrees about world-up, so
    // the blade always presents a face toward the viewer (never a flat decal).
    int vInQuad = gl_VertexID % 6;
    int quad    = gl_VertexID / 6;

    // Unit quad corner for a 2-triangle quad: (0,0)(1,0)(0,1) / (1,0)(1,1)(0,1).
    // cornerX in {-1,+1}, cornerY in {0 (base), 1 (tip)}.
    vec2 q;
    if      (vInQuad == 0) q = vec2(-1.0, 0.0);
    else if (vInQuad == 1) q = vec2( 1.0, 0.0);
    else if (vInQuad == 2) q = vec2(-1.0, 1.0);
    else if (vInQuad == 3) q = vec2( 1.0, 0.0);
    else if (vInQuad == 4) q = vec2( 1.0, 1.0);
    else                   q = vec2(-1.0, 1.0);
    float cornerX = q.x;
    float cornerY = q.y;

    // Card basis: a yaw-rotated horizontal axis + world up. The second quad is
    // offset by 90 degrees so the pair forms a cross. Fixed per-instance yaw (no
    // camera spin) so the scatter looks like planted ground cover.
    float yaw = aFacing + (quad == 1 ? 1.5707963: 0.0);
    float cf = cos(yaw);
    float sf = sin(yaw);
    vec3 cardRight = vec3(cf, 0.0, sf);
    vec3 cardUp    = vec3(0.0, 1.0, 0.0);

    // Settle the procedural blades into the turf as coverage falls. Preserve
    // the proportions and palette of textured cover and rigid ground clutter.
    // A cover page without bound maps falls back to the procedural blade, matching foliage.frag.
    int coverPage = int(clamp(floor(aRampIndex / 1024.0), 0.0, float(COVER_PAGES)));
    bool hasCover = coverPage > 0 && u_coverPage[(coverPage - 1) * 3 + 2].z >= 0.5;
    float settle = aColor.a > 0.5 && !hasCover ? 1.0 - fade : 0.0;
    float taper = 1.0 - 0.28 * settle;
    float vy = cornerY * aSize.y * taper;
    vec3 local = cardRight * (cornerX * aSize.x) + cardUp * vy;

    // WIND SWAY: displace only the upper part of the card (quadratic in height
    // so the base is pinned). The sway flag scale rides in aColor.a; pebbles /
    // clutter pack a 0 there so they do not sway. Evaluate both current and
    // previous times with the taper seen from each eye.
    vec3 undisplaced = aPos + local;
    float swayScale = aColor.a;
    float bend = cornerY * cornerY * taper;
    vec3 worldPos = foliageSway(undisplaced, bend, swayScale, u_time);
    float prevDist = length(aPos - u_prevCameraPos);
    float prevT = (prevDist - u_fadeStart) / max(0.001, u_fadeEnd - u_fadeStart);
    float prevSettle = aColor.a > 0.5 && !hasCover ? smoothstep(0.0, 1.0, prevT) : 0.0;
    float prevTaper = 1.0 - 0.28 * prevSettle;
    vec3 prevBase = aPos + cardRight * (cornerX * aSize.x)
                    + cardUp * (cornerY * aSize.y * prevTaper);
    float prevBend = cornerY * cornerY * prevTaper;
    vec3 prevWorldPos = u_swayMotionEnabled != 0
        ? foliageSway(prevBase, prevBend, swayScale, u_prevTime)
        : worldPos;

    vec4 clip = u_projection * (u_view * vec4(worldPos, 1.0));
    // Use the CPU-composed unjittered view-projection matrix when supplied so
    // stationary blades match u_prev_view_proj bit-for-bit across Halton jitter.
    bool hasUnjitVp = (u_unjittered_view_proj[2][3] != 0.0) || (u_unjittered_view_proj[3][3] != 0.0);
    if (hasUnjitVp) {
        vs_out.currClip = u_unjittered_view_proj * vec4(worldPos, 1.0);
    } else {
        vs_out.currClip = vec4(clip.xy + u_jitter_ndc * clip.w, clip.zw);
    }
    vs_out.prevClip = u_prev_view_proj * vec4(prevWorldPos, 1.0);

    vs_out.texCoord = vec2(cornerX * 0.5 + 0.5, cornerY);
    vs_out.color = aColor;
    // Calibrated linear Grass albedo, before the seasonal palette and lighting.
    const vec3 turf = vec3(0.062, 0.086, 0.024);
    vs_out.color.rgb = mix(aColor.rgb, turf, 0.75 * settle);
    // A cover surface page rides above the ramp: rampIndex = ramp + 1024 * page.
    // Every value below 1024 (all kits without a surface) splits to page 0 and the
    // unchanged ramp, bit for bit.
    float page = clamp(floor(aRampIndex / 1024.0), 0.0, 16.0);
    float ramp = aRampIndex - page * 1024.0;
    vs_out.coverPage = int(page);
    if (ramp >= 1.0 && ramp <= 256.0) {
        uvec3 keys = u_seasonRamps[int(ramp) - 1];
        mat4 ramp = transpose(mat4(unpackUnorm4x8(keys.r), unpackUnorm4x8(keys.g),
                                   unpackUnorm4x8(keys.b), vec4(0.0)));
        vs_out.color.rgb *= seasonTint(ramp, aPos.xz) * (255.0 / 64.0);
    }
    vs_out.fade = fade;
    vs_out.heightT = cornerY;
    vs_out.worldPos = worldPos;
    // Two-sided card; approximate normal as the card normal biased toward up so
    // the cover catches sky/sun light from above (reads as ground vegetation).
    vs_out.worldNormal = normalize(vec3(-sf, 1.6, cf));

    gl_Position = clip;
}
