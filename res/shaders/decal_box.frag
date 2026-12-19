#version 450 core

#include "far_world_position.glsl"

// Instanced oriented-box deferred decals. Runs after the G-buffer is complete and before SSAO and
// lighting. Reads the view-space position, the surface normal and the receiver class, then
// writes three things into the G-buffer, which lighting consumes unchanged:
//   pass 0  colour: albedo rgb (attachment 2) and the reoriented normal xy (attachment 1),
//           alpha blended by coverage.
//   pass 1  roughness delta, positive part, added to attachment 2 alpha.
//   pass 2  roughness delta, negative part, subtracted from attachment 2 alpha.
// The host sets the colour masks and blend equations for each pass; this stage only picks the
// values. Pixels outside the box, on a masked-out receiver, or beyond the angle fade write zero
// coverage, so a scene with no decals is untouched by construction.

#define LUMIN_MAX_DECAL_BATCH 64

struct DecalInstance {
    mat4 viewToBox;
    mat4 boxToView;
    vec4 atlasRect;
    vec4 tintOpacity;
    vec4 shape;
    vec4 angle;
    uvec4 ids;
};

layout(std140, binding = 0) uniform DecalBatch {
    DecalInstance u_instances[LUMIN_MAX_DECAL_BATCH];
};

layout(location = 1) out vec4 outNormal; // attachment 1: oct normal xy (blended), z/a masked
layout(location = 2) out vec4 outAlbedo; // attachment 2: albedo rgb / roughness a

uniform sampler2D u_gPosition;          // unit 0: view-space position
uniform sampler2D u_gDepth;             // unit 1: float depth, far-world ladder reconstruction
uniform sampler2D u_normalCopy;       // unit 2: copy of attachment 1 taken before the pass
uniform sampler2D u_authoredSurface;  // unit 3: authored kit flag in alpha
uniform sampler2D u_decalAtlas;       // unit 4: RGB colour, A coverage and height
uniform usampler2D u_receiverLut;     // unit 5: material id -> receiver class mask
uniform int u_decalPass = 0;          // 0 colour, 1 roughness plus, 2 roughness minus
uniform int u_authoredReceiverMask = 0; // class bits; an int because Shader sets ints only

flat in int vInstance;
flat in vec3 vFaceNormalView;
in vec3 vViewPos;

vec2 octWrap(vec2 v) {
    return (1.0 - abs(v.yx)) * (step(0.0, v.xy) * 2.0 - 1.0);
}

vec3 decodeOctahedral(vec2 encoded) {
    vec2 e = encoded * 2.0 - 1.0;
    vec3 v = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) v.xy = octWrap(v.xy);
    return normalize(v);
}

vec2 encodeOctahedral(vec3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    return n.z >= 0.0 ? n.xy : octWrap(n.xy);
}

// Height field slope of the stamp alpha at `uv`, in alpha per atlas texel.
vec2 atlasSlope(vec2 uv) {
    vec2 texel = 1.0 / vec2(textureSize(u_decalAtlas, 0));
    float right = texture(u_decalAtlas, uv + vec2(texel.x, 0.0)).a;
    float left = texture(u_decalAtlas, uv - vec2(texel.x, 0.0)).a;
    float up = texture(u_decalAtlas, uv + vec2(0.0, texel.y)).a;
    float down = texture(u_decalAtlas, uv - vec2(0.0, texel.y)).a;
    return 0.5 * vec2(right - left, up - down);
}

void main() {
    // Keep only the faces pointing away from the camera: one fragment per pixel and volume.
    if (dot(vFaceNormalView, vViewPos) <= 0.0) discard;

    DecalInstance decal = u_instances[vInstance];
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec2 uv = (vec2(pixel) + 0.5) / vec2(textureSize(u_gPosition, 0));

    vec3 viewPos = vec3(0.0);
    if (!farWorldPosition(u_gPosition, u_gDepth, uv, viewPos)) discard;
    if (dot(viewPos, viewPos) < 1e-8) discard; // sky and empty pixels

    // Receiver class: terrain and legacy meshes by material id, authored kit parts by flag.
    vec4 normalData = texelFetch(u_normalCopy, pixel, 0);
    bool authored = texelFetch(u_authoredSurface, pixel, 0).a > 0.5;
    uint materialId = uint(round(normalData.a * 255.0));
    uint receiver = authored ? uint(u_authoredReceiverMask)
                             : texelFetch(u_receiverLut, ivec2(int(materialId), 0), 0).r;
    if ((receiver & decal.ids.x) == 0u) discard;

    // Box space: the box spans [-0.5, 0.5] on every axis; +Z is the projection axis, pointing out
    // of the surface the stamp was placed on.
    vec3 box = (decal.viewToBox * vec4(viewPos, 1.0)).xyz;
    if (any(greaterThan(abs(box), vec3(0.5)))) discard;

    // Surface normal, decoded from the pre-pass copy so stacked decals never read their own writes.
    vec3 normal = decodeOctahedral(normalData.xy);
    vec3 axis = normalize(mat3(decal.boxToView) * vec3(0.0, 0.0, 1.0));
    float facing = dot(normal, axis);

    // Angle fade between the surface and the projection axis: full coverage up to the start angle,
    // none from the end angle. Surfaces turned away from the stamp receive nothing.
    float angleFade = smoothstep(decal.angle.y, decal.angle.x, facing);

    // Edge fade towards the box faces, as a fraction of the half extent.
    float margin = 0.5 - max(max(abs(box.x), abs(box.y)), abs(box.z));
    float width = max(decal.shape.z * 0.5, 1e-4);
    float edgeFade = smoothstep(0.0, width, margin);

    // Atlas lookup, kept half a texel inside the cell so filtering never bleeds a neighbour stamp.
    vec2 atlasTexel = 1.0 / vec2(textureSize(u_decalAtlas, 0));
    vec2 cellMin = decal.atlasRect.xy + 0.5 * atlasTexel;
    vec2 cellMax = decal.atlasRect.zw - 0.5 * atlasTexel;
    vec2 stampUv = clamp(decal.atlasRect.xy + (box.xy + 0.5) * (decal.atlasRect.zw - decal.atlasRect.xy),
                         cellMin, cellMax);
    vec4 atlas = texture(u_decalAtlas, stampUv);
    float coverage = atlas.a * decal.tintOpacity.w * angleFade * edgeFade;

    if (u_decalPass == 0) {
        // Reorient: tilt the receiver's own normal along the receiver's tangent plane, using the
        // stamp height slope. The decal axis never replaces the surface normal, so a stamp on a
        // slanted or curved receiver keeps that receiver's shading and only gains relief.
        vec3 boxX = mat3(decal.boxToView) * vec3(1.0, 0.0, 0.0);
        vec3 boxY = mat3(decal.boxToView) * vec3(0.0, 1.0, 0.0);
        vec3 tangent = boxX - normal * dot(normal, boxX);
        vec3 bitangent = boxY - normal * dot(normal, boxY);
        vec3 reoriented = normal;
        if (dot(tangent, tangent) > 1e-6 && dot(bitangent, bitangent) > 1e-6) {
            tangent = normalize(tangent);
            bitangent = normalize(bitangent - tangent * dot(bitangent, tangent));
            vec2 tilt = decal.shape.x * 1.5 * atlasSlope(stampUv);
            reoriented = normalize(normal - tilt.x * tangent - tilt.y * bitangent);
        }
        outNormal = vec4(encodeOctahedral(reoriented) * 0.5 + 0.5, 0.0, coverage);
        outAlbedo = vec4(atlas.rgb * decal.tintOpacity.rgb, coverage);
    } else {
        float delta = decal.shape.y;
        float amount = u_decalPass == 1 ? max(delta, 0.0) : max(-delta, 0.0);
        outNormal = vec4(0.0);
        outAlbedo = vec4(0.0, 0.0, 0.0, coverage * amount);
    }
}
