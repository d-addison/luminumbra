#version 450 core
// Glass panes and authored indexed meshes into the WBOIT accumulation targets.
layout (location = 0) in vec3 aPos;

layout (location = 1) in vec3 aNormal;
layout (location = 2) in vec2 aUv;
uniform bool u_mesh;
uniform mat3 u_normal;
uniform mat4 u_model;
uniform mat4 u_view;
uniform mat4 u_projection;

out vec2 vUv;
out vec3 vWorldPos;
out vec3 vWorldNormal;
out float vViewDepth;
out float vSlabScale;

void main() {
    vec4 world = u_model * vec4(aPos, 1.0);
    vWorldPos = world.xyz;
    // The pane quad lies in its local XY plane; +Z is its face normal.
    vWorldNormal = u_mesh ? normalize(u_normal * aNormal)
                          : normalize(mat3(u_model) * vec3(0.0, 0.0, 1.0));
    // Distance between parallel planes after the model transform. The normal
    // matrix is inverse-transpose, including for non-uniform or mirrored scale.
    vSlabScale = u_mesh ? length(aNormal) / max(length(u_normal * aNormal), 1e-20) : 1.0;
    vUv = aUv;
    vec4 view = u_view * world;
    vViewDepth = -view.z;
    gl_Position = u_projection * view;
}
