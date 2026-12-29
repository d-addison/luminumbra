#version 450 core

#ifdef LUMIN_SHADOW_CASTER
in vec2 casterUV;
uniform int u_alphaTest;
layout (binding = 3) uniform sampler2DArray u_staticTextures;
uniform int u_albedoLayer;
// Authored cutouts bring their own texture, texture transform and cutoff.
layout (binding = 4) uniform sampler2D u_cutout;
uniform mat3 u_cutoutUv;
uniform float u_cutoutAlpha;
uniform float u_cutoutCutoff;

void main()
{
    if (u_alphaTest == 2) {
        vec2 leaf = casterUV * 2.0 - 1.0;
        leaf.x *= 1.0 + 0.10 * sin(casterUV.y * 22.0);
        if (dot(leaf, leaf) > 1.0) discard;
    }
    if (u_alphaTest == 3 &&
        texture(u_staticTextures, vec3(casterUV, float(u_albedoLayer))).a < 0.5) discard;
    if (u_alphaTest == 4 &&
        texture(u_cutout, (u_cutoutUv * vec3(casterUV, 1.0)).xy).a * u_cutoutAlpha <
            u_cutoutCutoff) discard;
}
#else
// This shader is intentionally left blank.
// We only need to write to the depth buffer during the shadow pass.
void main()
{
    // gl_FragDepth = gl_FragCoord.z;
}
#endif
