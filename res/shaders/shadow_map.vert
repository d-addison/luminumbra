#version 450 core
layout (location = 0) in vec3 aPos;
#ifdef LUMIN_SHADOW_CASTER
#ifdef LUMIN_BODY_CASTER
// Same LMS2 attributes and palette as skinned_mesh.vert, including the head.
layout (location = 3) in uvec4 aJoints;
layout (location = 4) in vec4 aWeights;
layout (std430, binding = 0) readonly buffer JointPalette {
    mat4 u_jointMatrices[];
};
out vec2 casterUV;
uniform mat4 u_lightSpaceMatrix;
uniform mat4 u_model;

void main()
{
    mat4 skin =
        aWeights.x * u_jointMatrices[aJoints.x] +
        aWeights.y * u_jointMatrices[aJoints.y] +
        aWeights.z * u_jointMatrices[aJoints.z] +
        aWeights.w * u_jointMatrices[aJoints.w];
    casterUV = vec2(0.0);
    gl_Position = u_lightSpaceMatrix * (u_model * (skin * vec4(aPos, 1.0)));
}
#endif
#ifndef LUMIN_BODY_CASTER
layout (location = 2) in vec2 aUV;
layout (location = 3) in mat4 aInstanceMatrix;
out vec2 casterUV;
uniform mat4 u_lightSpaceMatrix;
uniform float u_time = 0.0;
uniform float u_windStrength = 0.0;

vec3 windSway(vec3 base, float t)
{
    if (u_windStrength <= 0.0) return base;
    float swayHeight = max(aPos.y, 0.0);
    float phase = base.x * 0.15 + base.z * 0.13;
    float sway = (sin(t * 1.3 + phase) * 0.06 +
                  sin(t * 2.7 + phase * 1.7) * 0.025) * swayHeight * u_windStrength;
    base.x += sway;
    base.z += sway * 0.6;
    return base;
}

void main()
{
    vec4 worldPos = aInstanceMatrix * vec4(aPos, 1.0);
    vec3 undisplaced = vec3(worldPos);
    worldPos = vec4(windSway(undisplaced, u_time), 1.0);
    casterUV = aUV;
    gl_Position = u_lightSpaceMatrix * worldPos;
}
#endif
#else
// per-DRAW chunk world origin (instanced attribute, divisor 1) for the
// glMultiDrawElementsIndirect live-terrain path shared with the G-buffer pass.
// The pool VAO always supplies this attribute; it is only USED when
// u_useInstanceOrigin == 1 (the legacy per-chunk u_model path is otherwise kept).
layout (location = 3) in vec3 aOrigin;

uniform mat4 u_lightSpaceMatrix;
uniform mat4 u_model;
uniform int u_useInstanceOrigin;

void main()
{
    vec3 worldPos = (u_useInstanceOrigin == 1)
        ? (aPos + aOrigin)
: vec3(u_model * vec4(aPos, 1.0));
    gl_Position = u_lightSpaceMatrix * vec4(worldPos, 1.0);
}
#endif
