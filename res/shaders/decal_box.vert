#version 450 core

// Instanced oriented-box deferred decal volume. One box per decal instance, generated from
// gl_VertexID (36 vertices, no vertex buffer). Per-instance data comes from a uniform block so a
// batch is one draw call. Everything is in G-buffer view space: the view-to-box and box-to-view
// matrices already contain the decal transform, so the shader never sees world space.
//
// The box faces are not culled. The fragment stage keeps only the faces that point away from the
// camera (see vFaceNormalView), which covers the volume exactly once whether the camera is outside
// or inside the box and does not depend on triangle winding or the projection handedness.

#define LUMIN_MAX_DECAL_BATCH 64

struct DecalInstance {
    mat4 viewToBox;
    mat4 boxToView;
    vec4 atlasRect;   // u0, v0, u1, v1 of the stamp cell
    vec4 tintOpacity; // linear tint rgb, opacity
    vec4 shape;       // normal strength, roughness delta, edge fade, unused
    vec4 angle;       // cos(fade start), cos(fade end), unused, unused
    uvec4 ids;        // receiver class mask, unused...
};

layout(std140, binding = 0) uniform DecalBatch {
    DecalInstance u_instances[LUMIN_MAX_DECAL_BATCH];
};

uniform mat4 u_projection;

flat out int vInstance;
flat out vec3 vFaceNormalView;
out vec3 vViewPos;

const int kIndices[36] = int[36](0, 2, 1, 1, 2, 3,   // -Z
                                 4, 5, 6, 5, 7, 6,   // +Z
                                 0, 4, 2, 2, 4, 6,   // -X
                                 1, 3, 5, 3, 7, 5,   // +X
                                 0, 1, 4, 1, 5, 4,   // -Y
                                 2, 6, 3, 3, 6, 7);  // +Y

const vec3 kFaceNormals[6] = vec3[6](vec3(0, 0, -1), vec3(0, 0, 1), vec3(-1, 0, 0),
                                    vec3(1, 0, 0), vec3(0, -1, 0), vec3(0, 1, 0));

void main() {
    DecalInstance decal = u_instances[gl_InstanceID];
    int corner = kIndices[gl_VertexID];
    vec3 local = vec3(float(corner & 1), float((corner >> 1) & 1), float((corner >> 2) & 1)) - 0.5;
    vec4 view = decal.boxToView * vec4(local, 1.0);
    vViewPos = view.xyz;
    vInstance = gl_InstanceID;
    // Inverse transpose of the box-to-view matrix, so non-uniform box scale keeps normals correct.
    vFaceNormalView = normalize(kFaceNormals[gl_VertexID / 6] * mat3(decal.viewToBox));
    vec4 clip = u_projection * view;
    // Depth is not tested; pin z so the near and far planes never clip a decal volume.
    gl_Position = vec4(clip.xy, 0.0, clip.w);
}
