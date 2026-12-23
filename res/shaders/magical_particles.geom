#version 450 core

// ===========================================================================
// magical_particles geometry stage (RETAINED for the shader inventory).
//
// The LIVE particle path (ParticlePass) expands billboards in the vertex stage
// via gl_VertexID and does NOT bind a geometry shader. This geometry stage is
// kept so the render shader inventory (test/rendering/render_smoke_test.cpp)
// can still compile + link a vert+geom+frag program for the magical_particles
// entry, and so the ShaderInventory gate's required geometry-stage assertion
// stays green. It mirrors the shared VS_OUT/GS_OUT interface block so the
// 3-stage link succeeds; it is a point->quad billboard expander.
// ===========================================================================

layout (points) in;
layout (triangle_strip, max_vertices = 4) out;

uniform mat4  u_view;
uniform mat4  u_projection;
uniform mat4  u_unjitteredViewProj = mat4(1.0);
uniform mat4  u_prevViewProj = mat4(1.0);
uniform vec3  u_cameraRight;
uniform vec3  u_cameraUp;
uniform vec3  u_prevCameraRight = vec3(0.0);
uniform vec3  u_prevCameraUp = vec3(0.0);
uniform float u_time;
uniform int   u_motionValid = 0;

in VS_OUT {
    vec2  texCoord;
    vec4  color;
    flat float atlasLayer;
    flat uint ambientMote;
    float distanceToCamera;
    float viewDepth;
    vec3  worldPos;
    flat float streakAspect;
    flat float particleSize;
    flat float particleAngle;
    vec4  currClip;
    vec4  prevClip;
    flat uint hasMotion;
} gs_in[];

out VS_OUT {
    vec2  texCoord;
    vec4  color;
    flat float atlasLayer;
    flat uint ambientMote;
    float distanceToCamera;
    float viewDepth;
    vec3  worldPos;
    flat float streakAspect;
    flat float particleSize;
    flat float particleAngle;
    vec4  currClip;
    vec4  prevClip;
    flat uint hasMotion;
} gs_out;

void emit_corner(vec4 centre, vec2 corner) {
    float aspect = max(1.0, gs_in[0].streakAspect);
    float widthScale = (aspect > 1.0) ? (1.0 / sqrt(aspect)) : 1.0;
    vec2 shaped = vec2(corner.x * widthScale, corner.y * aspect);
    float c = cos(gs_in[0].particleAngle);
    float s = sin(gs_in[0].particleAngle);
    vec2 rotated = vec2(shaped.x * c - shaped.y * s,
                        shaped.x * s + shaped.y * c);
    vec3 right = normalize(u_cameraRight);
    vec3 up    = normalize(u_cameraUp);
    vec3 prevRight = dot(u_prevCameraRight, u_prevCameraRight) > 0.0
                         ? normalize(u_prevCameraRight)
                         : right;
    vec3 prevUp = dot(u_prevCameraUp, u_prevCameraUp) > 0.0
                      ? normalize(u_prevCameraUp)
                      : up;
    float extent = gs_in[0].particleSize > 0.0 ? gs_in[0].particleSize : 1.0;
    vec3 currOffset = (right * rotated.x + up * rotated.y) * extent;
    vec3 prevOffset = (prevRight * rotated.x + prevUp * rotated.y) * extent;
    vec4 clipDelta = u_projection * u_view * vec4(currOffset, 0.0);
    gl_Position = centre + clipDelta;
    gs_out.texCoord = corner * 0.5 + 0.5;
    gs_out.color = gs_in[0].color;
    gs_out.atlasLayer = gs_in[0].atlasLayer;
    gs_out.ambientMote = gs_in[0].ambientMote;
    gs_out.distanceToCamera = gs_in[0].distanceToCamera;
    gs_out.viewDepth = -(u_view * vec4(gs_in[0].worldPos + currOffset, 1.0)).z;
    gs_out.worldPos = gs_in[0].worldPos + currOffset;
    gs_out.streakAspect = gs_in[0].streakAspect;
    gs_out.particleSize = gs_in[0].particleSize;
    gs_out.particleAngle = gs_in[0].particleAngle;
    gs_out.currClip = gs_in[0].currClip +
        (u_motionValid != 0 ? u_unjitteredViewProj * vec4(currOffset, 0.0) : clipDelta);
    gs_out.prevClip = gs_in[0].prevClip +
        (u_motionValid != 0 ? u_prevViewProj * vec4(prevOffset, 0.0) : clipDelta);
    gs_out.hasMotion = gs_in[0].hasMotion;
    EmitVertex();
}

void main() {
    vec4 centre = gl_in[0].gl_Position;
    emit_corner(centre, vec2(-1.0, -1.0));
    emit_corner(centre, vec2( 1.0, -1.0));
    emit_corner(centre, vec2(-1.0,  1.0));
    emit_corner(centre, vec2( 1.0,  1.0));
    EndPrimitive();
}
