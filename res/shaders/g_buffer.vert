#version 450 core
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec4 aNormal; // Ladder tiles keep the octahedral normal in ZW.
// Both vertex layouts retain the same unsigned material input.
layout (location = 2) in uint aMaterialID;
// per-DRAW chunk world origin (instanced attribute, divisor 1). Live
// terrain is submitted with glMultiDrawElementsIndirect from the shared
// geometry pool; each draw's baseInstance selects this origin, replacing the
// per-draw 'model' uniform. Only consumed when u_useInstanceOrigin == 1.
layout (location = 3) in vec3 aOrigin;
layout(location = 8) in uint aFarRecord;

// redeclare the built-in output block sized for
// one clip distance (some GL drivers ignore gl_ClipDistance writes otherwise).
out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
};

// Define the output interface block to match g_buffer.frag
out VS_OUT {
    vec3 FragPos;      // VIEW SPACE (g-buffer position output)
    vec3 Normal;       // VIEW SPACE (octahedral-encoded into the g-buffer)
    vec3 WorldPos;     // WORLD SPACE (triplanar projection, )
    vec3 WorldNormal;  // WORLD SPACE (triplanar blend weights + normal mapping)
    vec2 UV;           // mesh UV (terrain has none -> 0; )
    flat uint MaterialID;
    vec4 GroundWeights; // interpolated Stone, Soil, Grass, Sand coverage
    float DeepslateWeight;
    flat vec3 PropVariation;
    flat vec3 PropStory;
    flat vec4 PropMarks;
    flat vec2 PropFire;
    vec3 Tint;         // per-instance tint (terrain: white = no-op, matches g_buffer.frag VS_OUT)
    vec3 PrevWorldPos; //  TAAU: terrain is static -> == WorldPos (camera-only reprojection)
    vec3 FarRelativeWorldPos; // ladder-only, unbiased and never view-rotated
    vec3 FarTileLocalPos; // unbiased stored vertex position, before camera subtraction
    flat uint FarRecord;
} vs_out;

// Uniforms for transforming the entire chunk mesh
uniform mat4 model;
uniform mat4 view;
uniform mat4 projection;
uniform mat3 normalMatrix;
// world->view normal rotation for the instanced live-terrain path
// (== mat3(view); the pass already sets this). The camera view is rigid, so this
// equals the legacy transpose(inverse(mat3(view*model))) for translation-only
// chunk models.
uniform mat3 u_normalViewMatrix;
// when 1, the model transform is a pure translation by aOrigin (live
// terrain pool draw) and the world->view normal uses u_normalViewMatrix
// (== mat3(view)); when 0 the legacy per-draw 'model' / 'normalMatrix' uniforms
// drive it (far-LOD region draws, which set those uniforms per region).
uniform int u_useInstanceOrigin;
// Explicit ladder origin transform for distance and rasterization only.
// The CPU subtracts camera in double before narrowing this relative origin.
// std430 mirror of FarDrawRecord: 16-byte alignment, 112-byte array stride.
struct FarDrawRecord {
    vec3 relative_origin; int arrival_eligible; // 0, 12
    vec3 world_origin; uint vertex_word_base;   // 16, 28
    ivec3 origin_chunk; uint index_base;        // 32, 44
    vec3 origin_remainder; uint reserved;       // 48, 60 (reserved stays zero)
    vec2 child_local_y_spans[4];                // 64, stride 8
    vec4 tier_values;                          // 96: edge, outer, finer, bias
};
layout(std430, binding = 4) readonly buffer FarWorldDrawRecords {
    FarDrawRecord u_farRecords[];
};
#ifdef LUMIN_FAR_FLAT_RECORDS
flat out FarDrawRecord farRecord;
#endif
uniform int u_farUseRecords;

uniform int u_farWorldLadder;
uniform vec3 u_farRelativeOrigin;
uniform vec3 u_farWorldOrigin;
uniform float u_farTileEdge;
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
uniform float u_farRayBiasMeters;
#endif

// far-region geometry clip band (meters). Set > 0
// only for far draws (live/static/skinned keep them 0 -> clip inert).
//   u_farClipNearRadius: clip far geometry CLOSER than this (radial). Removes
//     the camera-straddling near triangles (one vertex behind the near plane,
//     whose perspective divide blew up and the near-plane clip drew as a streak).
//   u_farClipFarRadius: clip far geometry FARTHER than this (radial). Removes the
//     far/edge triangles near the camera far plane (1000 m) and frustum corner
//     that rasterized as the thick horizon streak. Both bands are invisible
//     (inside the live ring / past the far plane), so nothing visible is lost.
uniform float u_farClipNearRadius;
uniform float u_farClipFarRadius;

vec3 octDecode(vec2 encoded) {
    vec3 decoded = vec3(encoded.x, 1.0 - abs(encoded.x) - abs(encoded.y), encoded.y);
    if (decoded.y < 0.0) {
        decoded.xz = (1.0 - abs(decoded.zx)) *
                     vec2(decoded.x < 0.0 ? -1.0 : 1.0, decoded.z < 0.0 ? -1.0 : 1.0);
    }
    return normalize(decoded);
}

void main()
{
    // World-space position/normal for triplanar terrain sampling.
    // the live-terrain pool path applies a pure translation by the
    // per-draw chunk origin (mat3(model) is identity, so the world normal is
    // the mesh normal); the world->view normal uses u_normalViewMatrix, which
    // equals mat3(view) and -- because the camera view is a rigid (orthonormal)
    // transform -- is identical to the legacy transpose(inverse(mat3(view*model)))
    // when model is translation-only. Far-LOD draws keep the uniform path.
    vs_out.FarRecord = 0u;
    vec3 relativeOrigin = u_farRelativeOrigin;
    vec3 worldOrigin = u_farWorldOrigin;
    if (u_farWorldLadder == 1 && u_farUseRecords == 1) {
        vs_out.FarRecord = aFarRecord;
#ifdef LUMIN_FAR_FLAT_RECORDS
        farRecord = u_farRecords[aFarRecord];
#endif
        relativeOrigin = u_farRecords[aFarRecord].relative_origin;
        worldOrigin = u_farRecords[aFarRecord].world_origin;
    }
    vec3 localPosition = aPos;
    vec3 localNormal = aNormal.xyz;
    if (u_farWorldLadder == 1) {
        float edge = u_farUseRecords == 1 ? u_farRecords[aFarRecord].tier_values.x : u_farTileEdge;
        localPosition = aPos * vec3(edge / 32768.0, edge / 8192.0, edge / 32768.0);
        localNormal = octDecode(aNormal.zw);
    }
    vec3 worldPos3;
    vec3 worldNormal;
    vec3 viewNormal;
    if (u_farWorldLadder == 1) {
        worldPos3 = localPosition + worldOrigin;
        worldNormal = localNormal;
        viewNormal = normalize(u_normalViewMatrix * localNormal);
    } else if (u_useInstanceOrigin == 1) {
        worldPos3 = aPos + aOrigin;
        worldNormal = normalize(aNormal.xyz);
        viewNormal = normalize(u_normalViewMatrix * aNormal.xyz);
    } else {
        worldPos3 = vec3(model * vec4(aPos, 1.0));
        worldNormal = normalize(mat3(model) * aNormal.xyz);
        viewNormal = normalize(normalMatrix * aNormal.xyz);
    }
    vec4 worldPos = vec4(worldPos3, 1.0);
    vs_out.WorldPos = worldPos3;
    vs_out.PrevWorldPos = worldPos3; // Terrain does not move in world space.
    vs_out.WorldNormal = worldNormal;

    // Calculate view-space position
    // The relative origin was subtracted in double on the CPU before narrowing.
    // Carry this directly for unrotated distance clips. Ownership and arrival
    // instead carry decoded local positions, avoiding camera-relative round trips.
    vs_out.FarTileLocalPos = u_farWorldLadder == 1 ? localPosition : vec3(0.0);
    vs_out.FarRelativeWorldPos = u_farWorldLadder == 1 ? localPosition + relativeOrigin : vec3(0.0);
    vec4 viewPos = u_farWorldLadder == 1 ? vec4(mat3(view) * (localPosition + relativeOrigin), 1.0)
                                         : view * worldPos;
    vs_out.FragPos = vec3(viewPos);
    vs_out.Normal = viewNormal;
    vs_out.UV = vec2(0.0); // terrain uses triplanar projection, not mesh UVs
    // Refined render vertices retain the flat ID in the low byte and carry
    // five coverage numerators in sixths. Ordinary live/far IDs stay one-hot.
    vs_out.MaterialID = aMaterialID;
    if ((aMaterialID & 0x80000000u) != 0u) {
        vs_out.MaterialID = aMaterialID & 255u;
        vs_out.GroundWeights = vec4((uvec4(aMaterialID) >> uvec4(8u, 11u, 14u, 17u)) & 7u) / 6.0;
        vs_out.DeepslateWeight = float((aMaterialID >> 20u) & 7u) / 6.0;
    } else {
        vs_out.GroundWeights = vec4(equal(uvec4(aMaterialID), uvec4(1u, 2u, 3u, 4u)));
        vs_out.DeepslateWeight = aMaterialID == 5u ? 1.0 : 0.0;
    }
    vs_out.PropVariation = vec3(0.0);
    vs_out.PropStory = vec3(0.0);
    vs_out.PropMarks = vec4(0.0);
    vs_out.PropFire = vec2(0.0);
    vs_out.Tint = vec3(1.0);  // terrain is never per-instance tinted

    // Far-region radial clip band: positive only between the near and far radii.
    // gl_ClipDistance[0] < 0 -> the GL clips the primitive before rasterization.
    if (u_farWorldLadder == 1) {
        // Near-only guard: endpoint radii cannot clip an outer-crossing triangle.
        gl_ClipDistance[0] = length(viewPos.xyz) - 176.0;
    } else if (u_farClipNearRadius > 0.0 || u_farClipFarRadius > 0.0) {
        float d = length(viewPos.xyz);
        gl_ClipDistance[0] = min(d - u_farClipNearRadius, u_farClipFarRadius - d);
    } else {
        gl_ClipDistance[0] = 1.0;
    }

    // Calculate the final clip-space position for rasterization
    gl_Position = projection * viewPos;
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
    // Push distant land back along the view ray so that nearer land wins. Moving a point p to
    // p * (1 + bias / r) is, in homogeneous terms, (p, r / (r + bias)). Under a perspective
    // projection only clip z changes, so coverage, w and every varying stay as they were. Doing
    // it here instead of writing fragment depth keeps the early depth test for all land.
    if (u_farWorldLadder == 1) {
        float bias = u_farUseRecords == 1 ? u_farRecords[aFarRecord].tier_values.w
                                          : u_farRayBiasMeters;
        float radius = length(viewPos.xyz);
        // The fragment stage refuses an invalid bias, position or zero radius.
        if (bias > 0.0 && radius > 0.0)
            gl_Position = projection * vec4(viewPos.xyz, radius / (radius + bias));
    }
#endif
}
