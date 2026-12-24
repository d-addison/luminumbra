#version 450 core
#include "season_ramp.glsl"
uniform mat4 u_leafRamp;
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec3 aNormal;
layout (location = 2) in vec2 aUV; // Mesh UV for the static-model texture lane.

// Instanced model matrix (each mat4 is 4 vec4s)
layout (location = 3) in mat4 aInstanceMatrix;
layout (location = 12) in mat4 aPreviousMatrix;
uniform bool u_hasPreviousModel;
layout (location = 8) in vec4 aWind; // normalized trunk, branch, flutter, phase
// Per-instance albedo TINT (vast-forest: genetic green/brown variation per tree). White for
// instances that don't carry one, so the multiply is a no-op for non-tinted static meshes.
layout (location = 7) in vec3 aTint;
layout (location = 9) in vec3 aPropVariation;
layout (location = 10) in vec4 aPropStory; // age, neglect, burn, flood line
layout (location = 11) in vec4 aPropMarks; // damage, flags, live char, ember glow

// Output interface block (must match g_buffer.frag VS_OUT, ).
out VS_OUT {
    vec3 FragPos;      // VIEW SPACE
    vec3 Normal;       // VIEW SPACE
    vec3 WorldPos;     // WORLD SPACE (triplanar projection)
    vec3 WorldNormal;  // WORLD SPACE
    vec2 UV;           // mesh UV (unused for instanced terrain props; )
    flat uint MaterialID;
    vec4 GroundWeights; // interpolated Stone, Soil, Grass, Sand coverage
    float DeepslateWeight;
    flat vec3 PropVariation;
    flat vec3 PropStory;
    flat vec4 PropMarks;
    flat vec2 PropFire;
    vec3 Tint;         // per-instance albedo tint (1,1,1 = no-op)
    vec3 PrevWorldPos; //  TAAU: world pos with PREVIOUS-frame wind sway
    vec3 FarRelativeWorldPos; // ladder terrain; x is the leaf share here
    vec3 FarTileLocalPos; // unbiased stored vertex position, before camera subtraction
    flat uint FarRecord;
} vs_out;

uniform mat4 projection;
uniform mat4 view;
// per-draw-group material id from StaticMeshComponent (the previous
// hardcoded MaterialID = 3u painted every static mesh as grass).
uniform int u_materialId;
//  wind (render-only): u_windStrength is per-draw-group (trees > 0, rigid props 0);
// u_time animates the sway. Render wall-clock; never feeds the sim.
uniform float u_time = 0.0;
uniform float u_prevTime = 0.0;   //  TAAU: previous frame's wind clock (for motion vectors)
uniform float u_windStrength = 0.0;
uniform bool u_hasWind = false;

// the wind sway displacement at a given wall-clock time. Kept as a function so the
// current and previous frames apply byte-identical math (only the time differs) — the
// motion vector is then exactly the per-frame sway delta, with no drift from a mismatch.
vec3 windSway(vec3 base, float t)
{
    if (u_windStrength <= 0.0) return base;
    if (u_hasWind) {
        // Sample one gust at the instance origin so an R-only tuft bends together.
        float gust = dot(aInstanceMatrix[3].xz, vec2(0.15, 0.13));
        float branch = gust + aWind.a * 6.28318530718;
        float bend = 0.060 * aWind.r * sin(t * 1.3 + gust);
        float sway = 0.018 * aWind.g * sin(t * 2.7 + branch);
        float flutter = 0.007 * aWind.b * sin(t * 10.1 + branch);
        base.xz += vec2(1.0, 0.6) * ((bend + sway + flutter) * u_windStrength);
        return base;
    }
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
    // World-space position for triplanar sampling + wind.
    vec4 worldPos = aInstanceMatrix * vec4(aPos, 1.0);

    mat4 previous = u_hasPreviousModel ? aPreviousMatrix : aInstanceMatrix;
    vec3 previousRest = vec3(previous * vec4(aPos, 1.0));
    worldPos = vec4(windSway(worldPos.xyz, u_time), 1.0);
    vs_out.PrevWorldPos = windSway(previousRest, u_prevTime);

    vs_out.WorldPos = vec3(worldPos);
    mat3 normalMatrix = transpose(inverse(mat3(aInstanceMatrix)));
    vs_out.WorldNormal = normalize(normalMatrix * aNormal);

    // View-space position from the (wind-displaced) world position.
    vec4 viewPos = view * worldPos;
    vs_out.FragPos = vec3(viewPos);

    // Camera views are rigid: rotate the same inverse-transposed world normal.
    vs_out.Normal = normalize(mat3(view) * vs_out.WorldNormal);
    vs_out.UV = aUV; // Pass UVs to the static-model texture lane.

    vs_out.MaterialID = uint(u_materialId);
    vs_out.GroundWeights = vec4(0.0);
    vs_out.DeepslateWeight = 0.0;
    vs_out.PropVariation = aPropVariation;
    vs_out.PropStory = aPropStory.xyz;
    vs_out.PropMarks = vec4(aPropStory.w, aPropMarks.xy, aInstanceMatrix[3].y);
    vs_out.PropFire = aPropMarks.zw;
    vs_out.Tint = aTint;
    if (u_leafRamp[0].w > 0.0)
        vs_out.Tint *= seasonTint(u_leafRamp, aInstanceMatrix[3].xz);
    // Static draws use this lane for the leaf share that the importer keeps in the length.
    vs_out.FarRelativeWorldPos = vec3(clamp(length(aNormal) - 1.0, 0.0, 1.0), 0.0, 0.0);
    vs_out.FarTileLocalPos = vec3(0.0);
    vs_out.FarRecord = 0u;

    gl_Position = projection * viewPos;
}
