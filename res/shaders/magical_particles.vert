#version 450 core

// ===========================================================================
// GPU particle framework vertex stage.
//
// Re-home of the magical_particles billboard onto the instanced, fixed-capacity
// persistent-mapped pool (ParticlePass). Each particle is drawn as an instanced
// quad: glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, instanceCount). The four
// corners are generated from gl_VertexID, so NO geometry shader is used by the
// live path (the Shader class is vert+frag only).
//
// The legacy magical_particles.geom is RETAINED so the render shader inventory
// (test/rendering/render_smoke_test.cpp) can still compile + link a
// vert+geom+frag program for the magical_particles entry. The output interface
// block below (VS_OUT) is shared by both the 2-stage (vert->frag) live link and
// the 3-stage (vert->geom->frag) inventory link, so both link cleanly.
//
// Per-instance attributes come from the 24-byte InstanceRecord:
//   0: pos (vec3), 1: size (float), 2: color (rgba8 -> vec4),
//   3: the last four bytes as one word: atlas layer (uint16), rotation (snorm8),
//      streak (unorm8). Locations 4 to 6 are unused.
// ===========================================================================

layout (location = 0) in vec3  aPos;
layout (location = 1) in float aSize;
layout (location = 2) in vec4  aColor;
// D3D12 fetches attributes only from 32-bit boundaries. Reading the two trailing
// bytes on their own made Mesa on WSL convert the whole buffer for every draw.
layout (location = 3) in uint  aLayerRotationStreak;

// Per-instance previous world position (xyz) and history validity flag (w > 0.5).
layout (location = 7) in vec4 aPrevPos;

uniform mat4  u_view;
uniform mat4  u_projection;
uniform mat4  u_unjitteredViewProj = mat4(1.0);
uniform mat4  u_prevViewProj = mat4(1.0);
uniform vec3  u_cameraRight;
uniform vec3  u_cameraUp;
uniform vec3  u_prevCameraRight = vec3(0.0);
uniform vec3  u_prevCameraUp = vec3(0.0);
uniform vec3  u_cameraPos;
uniform float u_time;
uniform vec2  u_screenSize;
uniform float u_nearPlane;
uniform float u_farPlane;
uniform int   u_motionValid = 0;
uniform int   u_geomExpand = 0;

// Shared interface block. Consumed directly by the fragment stage in the live
// (vert+frag) path, and re-emitted by the geometry stage in the inventory link.
out VS_OUT {
    vec2  texCoord;
    vec4  color;
    flat float atlasLayer;
    flat uint ambientMote;
    float distanceToCamera;
    float viewDepth;   // positive linear view-space depth of the billboard centre
    vec3  worldPos;    // billboard corner world position (soft-particle depth)
    flat float streakAspect;  // >1 = elongated rain streak; 1 = round sprite
    flat float particleSize;
    flat float particleAngle;
    vec4  currClip;    // unjittered current clip position
    vec4  prevClip;    // unjittered previous clip position
    flat uint hasMotion;
} vs_out;

const float PI_PARTICLE = 3.14159265358979323846;
const float MAX_STREAK_ASPECT = 16.0;

// rotationCode is the raw snorm8 rotation (angle/pi in [-1,1]); -128 is reserved
// for radial ambient dust, so it stays independent of every authored atlas layer.
// streak is the unorm8 aspect/16, which elongates the velocity-aligned billboard
// so rain renders as a wind-sheared streak instead of a round dot.
void unpackTail(uint word, out uint layer, out int rotationCode, out float streak) {
    layer = word & 0xFFFFu;
    rotationCode = bitfieldExtract(int(word), 16, 8);
    streak = float(word >> 24) / 255.0;
}

void main() {
    uint atlasLayer;
    int rotationCode;
    float streak;
    unpackTail(aLayerRotationStreak, atlasLayer, rotationCode, streak);
    float angle = max(float(rotationCode) / 127.0, -1.0) * PI_PARTICLE;
    float aspect = max(1.0, streak * MAX_STREAK_ASPECT);

    vec3 right = normalize(u_cameraRight);
    vec3 up    = normalize(u_cameraUp);
    vec3 prevRight = dot(u_prevCameraRight, u_prevCameraRight) > 0.0
                         ? normalize(u_prevCameraRight)
                         : right;
    vec3 prevUp = dot(u_prevCameraUp, u_prevCameraUp) > 0.0
                      ? normalize(u_prevCameraUp)
                      : up;

    vec2 corner = vec2(0.0);
    vec3 worldCorner = aPos;
    vec3 prevWorldCorner = aPrevPos.xyz;
    if (u_geomExpand == 0) {
        // Quad corner from gl_VertexID for a triangle strip:
        //   0 -> (-1,-1), 1 -> (+1,-1), 2 -> (-1,+1), 3 -> (+1,+1)
        corner = vec2(
            (gl_VertexID == 1 || gl_VertexID == 3) ? 1.0: -1.0,
            (gl_VertexID == 2 || gl_VertexID == 3) ? 1.0: -1.0);

        // ELONGATE the local quad along its streak axis
        // (local Y) by the aspect, and SLIM it across (local X) so the on-screen area
        // stays modest -- a thin tall streak rather than a fat dot. The subsequent
        // rotation aligns the streak to the screen-projected velocity (set on the CPU
        // as atan2(horiz, vert)), so a wind-slanted velocity renders a slanted streak.
        float widthScale = (aspect > 1.0) ? (1.0 / sqrt(aspect)): 1.0;
        vec2 shaped = vec2(corner.x * widthScale, corner.y * aspect);

        // Rotate the (elongated) billboard in its own plane.
        float c = cos(angle);
        float s = sin(angle);
        vec2 rotated = vec2(shaped.x * c - shaped.y * s,
                            shaped.x * s + shaped.y * c);

        worldCorner = aPos + (right * rotated.x + up * rotated.y) * aSize;
        prevWorldCorner = aPrevPos.xyz + (prevRight * rotated.x + prevUp * rotated.y) * aSize;
    }

    vec4 viewPos = u_view * vec4(worldCorner, 1.0);
    vec4 clipPos = u_projection * viewPos;

    vs_out.texCoord = corner * 0.5 + 0.5;
    vs_out.color = aColor;
    vs_out.atlasLayer = float(atlasLayer);
    vs_out.ambientMote = rotationCode == -128 ? 1u : 0u;
    vs_out.distanceToCamera = length(aPos - u_cameraPos);
    vs_out.viewDepth = -viewPos.z;
    vs_out.worldPos = worldCorner;
    vs_out.streakAspect = aspect;
    vs_out.particleSize = aSize;
    vs_out.particleAngle = angle;
    vs_out.currClip = (u_motionValid != 0) ? (u_unjitteredViewProj * vec4(worldCorner, 1.0)) : clipPos;
    vs_out.prevClip = (u_motionValid != 0) ? (u_prevViewProj * vec4(prevWorldCorner, 1.0)) : clipPos;
    vs_out.hasMotion = (u_motionValid != 0 && aPrevPos.w > 0.5) ? 1u : 0u;

    gl_Position = clipPos;
}
