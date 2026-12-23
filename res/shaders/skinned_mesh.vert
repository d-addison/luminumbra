#version 450 core
// skinned mesh vertex shader (non-instanced) feeding g_buffer.frag.
//
// Vertex layout matches the.lmesh v2 (LMS2) 40-byte SkinnedVertex:
//   0 = position, 1 = normal, 2 = uv, 3 = joints (u8x4), 4 = weights
//   (u8x4, normalized so they sum to 1.0).
// The joint palette (global * inverseBind per joint, column-major) is
// computed on the CPU by the fixed-tick animation runtime and
// uploaded to the SSBO at binding 0 before each draw.
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec3 aNormal;
layout (location = 2) in vec2 aUV;
layout (location = 3) in uvec4 aJoints;
layout (location = 4) in vec4 aWeights;
layout (location = 5) in vec3 aMorphPosition[4];
layout (location = 9) in vec3 aMorphNormal[4];
uniform vec4 u_morphWeights;

layout (std430, binding = 0) readonly buffer JointPalette {
    mat4 u_jointMatrices[];
};

// Output interface block matching g_buffer.frag ( adds world-space
// members;  will route UV/textured sampling for skinned creatures).
out VS_OUT {
    vec3 FragPos;      // VIEW SPACE
    vec3 Normal;       // VIEW SPACE
    vec3 WorldPos;     // WORLD SPACE
    vec3 WorldNormal;  // WORLD SPACE
    vec2 UV;           // mesh UV (skinned/creature texturing, )
    flat uint MaterialID;
    vec4 GroundWeights; // interpolated Stone, Soil, Grass, Sand coverage
    float DeepslateWeight;
    flat vec3 PropVariation;
    flat vec3 PropStory;
    flat vec4 PropMarks;
    vec3 Tint;         // per-instance tint (skinned: white = no-op, matches g_buffer.frag VS_OUT)
    vec3 PrevWorldPos; //  TAAU: camera-reprojected (prev-bone-palette skinning is a implementation note)
    vec3 FarRelativeWorldPos; // interface match; unused outside ladder terrain
    vec3 FarTileLocalPos; // unbiased stored vertex position, before camera subtraction
    flat uint FarRecord;
} vs_out;

uniform mat4 model;
uniform mat4 view;
uniform mat4 projection;
// Material comes from the entity (game data decides), not a hardcoded id.
uniform int u_materialId;

void main()
{
    mat4 skin = aWeights.x * u_jointMatrices[aJoints.x];
    if (aWeights.y > 0.0) {
        skin += aWeights.y * u_jointMatrices[aJoints.y];
    }
    if (aWeights.z > 0.0) {
        skin += aWeights.z * u_jointMatrices[aJoints.z];
    }
    if (aWeights.w > 0.0) {
        skin += aWeights.w * u_jointMatrices[aJoints.w];
    }

    // Disabled attributes on ordinary LMS2 meshes must never contribute.
    vec3 position = aPos;
    vec3 normal = aNormal;
    for (int i = 0; i < 4; ++i) {
        if (u_morphWeights[i] != 0.0) {
            position += u_morphWeights[i] * aMorphPosition[i];
            normal += u_morphWeights[i] * aMorphNormal[i];
        }
    }
    if (dot(normal, normal) == 0.0) normal = aNormal;
    vec4 skinnedPos = skin * vec4(position, 1.0);
    mat3 skinNormal = mat3(skin);

    // World-space position/normal (triplanar fallback;  interface match).
    vec4 worldPos = model * skinnedPos;
    vs_out.WorldPos = vec3(worldPos);
    vs_out.PrevWorldPos = vec3(worldPos); // Camera reprojection only; no previous bone pose.
    vs_out.WorldNormal = normalize(mat3(model) * (skinNormal * normal));

    mat4 viewModel = view * model;
    vec4 viewPos = viewModel * skinnedPos;
    vs_out.FragPos = vec3(viewPos);

    mat3 normalMatrix = mat3(transpose(inverse(viewModel)));
    vs_out.Normal = normalize(normalMatrix * (skinNormal * normal));
    vs_out.UV = aUV;

    vs_out.MaterialID = uint(u_materialId);
    vs_out.GroundWeights = vec4(0.0);
    vs_out.DeepslateWeight = 0.0;
    vs_out.PropVariation = vec3(0.0);
    vs_out.PropStory = vec3(0.0);
    vs_out.PropMarks = vec4(0.0);
    vs_out.Tint = vec3(1.0);  // skinned meshes are never per-instance tinted
    vs_out.FarRelativeWorldPos = vec3(0.0);
    vs_out.FarTileLocalPos = vec3(0.0);
    vs_out.FarRecord = 0u;

    gl_Position = projection * viewPos;
}
