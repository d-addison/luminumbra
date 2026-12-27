#version 450 core
#include "season_ramp.glsl"
uniform mat4 u_leafRamp;
//  far-field tree impostor. One camera-facing billboard quad per distant tree, drawn instanced.
// gl_VertexID gives the quad corner (triangle strip); the per-instance attribute carries the tree's
// world base position + uniform scale. The quad faces the camera with WORLD-UP orientation so it lines
// up with the octahedral atlas tiles (each baked with up = +Y).

layout(location = 0) in mat4 iModel;
layout(location = 4) in vec4 iTint;

uniform mat4 u_view;
uniform mat4 u_proj;
uniform mat4 u_prev_view_proj;
uniform mat4 u_current_view_proj;
uniform vec2 u_quadExtent = vec2(1.0);
uniform vec3 u_cameraPos;
uniform vec3 u_prevCameraPos;
uniform float u_radius;   // tree local bounding-sphere radius
uniform vec3 u_center;   // tree local bounding-sphere center

out vec2 vQuadUV;   // [0,1] within-tile UV (the billboard surface)
out vec3 vViewDir;  // world direction tree -> camera (selects the octa tile)
out vec4 vPrevClip;
out vec4 vCurrClip;
flat out mat3 vObjectToWorld;
flat out vec3 vTint;
out vec3 vViewPos;  // view-space position (gPosition attachment)

vec3 billboardOffset(vec3 vd, vec3 up, vec2 corner) {
    vec3 right = cross(up, vd);
    float rl = length(right);
    right = (rl < 0.01) ? vec3(1.0, 0.0, 0.0) : right / rl;
    vec3 bUp = normalize(cross(vd, right));
    return right * corner.x + bUp * corner.y;
}

void main() {
    // Triangle-strip quad corners.
    vec2 corners[4] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0), vec2(1.0, 1.0));
    // Remove only the empty border. Apply the same crop to position and UV
    // to preserve the location, scale and sampling of every covered texel.
    vec2 c = corners[gl_VertexID] * u_quadExtent;

    vec3 treeCenter = (iModel * vec4(u_center, 1.0)).xyz;
    vec3 scale = vec3(length(iModel[0].xyz), length(iModel[1].xyz), length(iModel[2].xyz));
    mat3 orientation = mat3(iModel[0].xyz / scale.x, iModel[1].xyz / scale.y, iModel[2].xyz / scale.z);
    float halfSize = u_radius * max(scale.x, max(scale.y, scale.z));

    vec3 vd = normalize(u_cameraPos - treeCenter);
    vec3 worldPos = treeCenter + billboardOffset(vd, orientation[1], c * halfSize);
    vec3 prevDir = normalize(u_prevCameraPos - treeCenter);
    vec3 prevPos = treeCenter + billboardOffset(prevDir, orientation[1], c * halfSize);
    gl_Position = u_proj * u_view * vec4(worldPos, 1.0);

    vQuadUV = c * 0.5 + 0.5;
    vViewDir = transpose(orientation) * vd;
    vObjectToWorld = orientation;
    vTint = iTint.rgb;
    if (u_leafRamp[0].w > 0.0)
        vTint *= seasonTint(u_leafRamp, iModel[3].xz);
    vCurrClip = u_current_view_proj * vec4(worldPos, 1.0);
    vPrevClip = u_prev_view_proj * vec4(prevPos, 1.0);
    vViewPos = (u_view * vec4(worldPos, 1.0)).xyz;
}
