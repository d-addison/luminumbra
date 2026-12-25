#version 450 core
#include "leaf_light.glsl"
#include "lod_fade.glsl"
#include "prop_variation.glsl"
#include "specular_aa.glsl"
#include "surface_weather.glsl"

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif
#ifdef LUMIN_DIAG_SURFACE
// Raw diagnostic plane: RGB selected quantity, A exact raster depth for coverage validation.
layout(location = 6) out vec4 gDiagnosticSurface;
uniform int u_surfaceMode;
float diagnosticMip = -1.0;
float diagnosticRasterDepth = 0.0;
float diagnosticTerrainMips[6] = float[6](0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
float diagnosticSandMip = 0.0;
vec3 diagnosticUvMips = vec3(0.0);
float diagnosticDensity = -128.0;
vec3 diagnosticWeights = vec3(0.0);
bool diagnosticHasWeights = false;
bool diagnosticBadWeights = false;
bool diagnosticNonfinite = false;
void diagnosticCheck(vec4 value) {
    diagnosticNonfinite = diagnosticNonfinite || any(isnan(value)) || any(isinf(value));
}
void diagnosticFootprint(sampler2DArray image, vec2 dx, vec2 dy) {
    vec2 size = vec2(textureSize(image, 0).xy);
    float rho = max(length(dx * size), length(dy * size));
    float lambda = log2(max(rho, 1e-8));
    diagnosticCheck(vec4(dx, dy));
    diagnosticCheck(vec4(rho, lambda, 0.0, 0.0));
    diagnosticDensity = max(diagnosticDensity, lambda);
}
void diagnosticRecordMip(float lod) {
    diagnosticCheck(vec4(lod, 0.0, 0.0, 0.0));
    diagnosticMip = max(diagnosticMip, lod);
}
#endif
layout (location = 5) out vec4 gAuthoredSurface; // RGB emission, A material lane
layout (location = 0) out vec3 gPosition;          // RGB16F: full view-space position
layout (location = 1) out vec4 gNormalMaterial;    // RGBA8: Oct normal, marker emissivity, material ID
layout (location = 2) out vec4 gAlbedoRoughness;   // RGBA8: RGB albedo + roughness
layout (location = 3) out vec2 gMetallicAO;        // RG16F: Metallic + AO
layout (location = 4) out vec2 gMotionVector;      // RG16F, previous minus current in right/down pixels

// Octahedral normal encoding functions
vec2 octWrap(vec2 v) {
    return (1.0 - abs(v.yx)) * (step(0.0, v.xy) * 2.0 - 1.0);
}

vec2 encode_octahedral(vec3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    return n.z >= 0.0 ? n.xy: octWrap(n.xy);
}

// Material lookup texture (256 x 4 rows, //). Row centers for a
// 4-tall NEAREST texture are v = (row+0.5)/4 = 0.125, 0.375, 0.625, 0.875:
//   row 0 (v=0.125): [metallic, roughness, ao, magical]
//   row 1 (v=0.375): [texture_layer/255, normal_layer/255, tiling/64, has_texture]
//   row 2 (v=0.625): [emissive_intensity/scale, albedo_scale, reserved] (emissive read by lighting)
//   row 3 (v=0.875): [albedo_tint.rgb, reserved]  ( dusty-warm palette palette)
uniform sampler2D u_materialLUT;
// single source of truth for the LUT row count. Row-center v-coords are
// derived from it so a future row-count bump can't leave stale literals that
// silently sample the wrong row under NEAREST filtering. MUST match
// RenderPipeline::init_material_lut ROWS.
const int LUT_ROWS = 4;
float lutRowV(int row) { return (float(row) + 0.5) / float(LUT_ROWS); }

//  triplanar terrain arrays (texture arrays, not bindless — design ).
// Layer indices come from the material LUT texture_layer / normal_layer columns.
uniform sampler2DArray u_terrainTextures;   // sRGB albedo
uniform sampler2DArray u_terrainNormals;    // tangent-space (OpenGL) normal maps
// terrain PBR roughness-map: per-material roughness-map array (linear; roughness in.r). When
// u_terrainRoughnessValid == 0 (a layer failed to load) the shader keeps the flat
// per-material scalar instead of a wrong constant.
uniform sampler2DArray u_terrainRoughness;
uniform int u_terrainRoughnessValid;

// Reduced internal resolution needs log2(render_scale) mip compensation.
// UV arrays use sampleBias; terrain uses explicit gradients so mixed-material
// branches retain defined sampling. The material LUT is not mipmapped.
uniform float u_lodBias = 0.0;
uniform bool u_mipDebug = false;
vec4 sampleBias(sampler2DArray s, vec3 uvw) {
#ifdef LUMIN_DIAG_SURFACE
    // Same UV derivatives and bias as the production implicit sample below.
    diagnosticFootprint(s, dFdx(uvw.xy) * exp2(u_lodBias), dFdy(uvw.xy) * exp2(u_lodBias));
    diagnosticCheck(u_lodBias != 0.0 ? texture(s, uvw, u_lodBias) : texture(s, uvw));
#endif
    return u_lodBias != 0.0 ? texture(s, uvw, u_lodBias): texture(s, uvw);
}

// View rotation (mat3 of the camera view matrix). The normal-mapped normal is
// perturbed in world space then rotated into view space here, so the G-buffer
// keeps storing a VIEW-SPACE octahedral normal (lighting pass unchanged).
uniform mat3 u_normalViewMatrix;

//  skinned (UV-mapped) texturing. Skinned creatures sample an albedo (and
// optional normal) layer by their mesh UVs instead of the terrain triplanar
// path. Layers < 0 disable it (terrain/static draws set these to -1).
uniform sampler2DArray u_skinnedTextures;
layout(binding = 5) uniform sampler2DArray u_staticNormals;
uniform int u_staticNormalsBound = 0;
layout(binding = 6) uniform sampler2DArray u_staticSurface;
uniform int u_staticSurfaceLayer = -1;
// LMS4 material, alpha test, base texture and emission mask respectively.
uniform int u_kitFlags = 0;
// Kit tree page: transmitted tint and share. Zero for every other draw.
uniform vec4 u_leafLight = vec4(1.0, 1.0, 1.0, 0.0);
uniform vec4 u_kitBaseFactor;
uniform vec4 u_kitEmission; // linear RGB and independent HDR intensity
uniform float u_kitCutoff;
layout(binding = 7) uniform sampler2D u_kitBase;
layout(binding = 8) uniform sampler2D u_kitMask;
uniform int u_staticDoubleSided = 0;
uniform float u_staticMetallicFactor = 1.0;
uniform int u_skinnedAlbedoLayer = -1;
uniform int u_skinnedNormalLayer = -1;
//  procedural creatures: per-creature albedo tint (linear RGB), set per skinned
// draw from the species base_color. Defaults to white so an unset/uninitialised creature
// renders exactly as authored; only multiplies the skinned albedo sample below, so no
// other (terrain/static) path is affected.
uniform vec3 u_albedo_tint = vec3(1.0);
// Fur or feathers on a creature: world direction they lie along, and strength.
uniform vec4 u_coat = vec4(0.0);
uniform int u_alphaTest = 0; // 0 opaque, 1 texture-luma cutout, 2 procedural leaf silhouette, 3 authored alpha cutoff.

// macro ROCK-on-steep-faces overlay is a TERRAIN-only macro-variation
// (natural cliffs read as scree). Terrain explicitly enables it for live and far draws. Other users
// of this shader (models and isolated material plates) retain their authored
// material unless the draw opts into terrain slope substitution.
uniform int u_macroRockOverlay = 0;

// force the cheap FLAT-material path (skip ALL triplanar sampling) for the
// procedural foliage cards (leaves + bushes). These are alpha-keyed, heavily overdrawn, and
// get their colour almost entirely from the per-instance green tint — the world-projected
// grass triplanar (6-9 texture-array samples/fragment) is invisible on a fluttering leaf card
// but was the single largest G-buffer cost in the forest. The flat grass base colour × Tint
// reads the same at the densities this draws. Terrain/bark/rock keep triplanar (set to 0).
uniform int u_forceFlat = 0;
// 1: procedural leaf reflectance without the card silhouette (closed distant shrub hulls).
uniform int u_leafSurface = 0;

//  far-LOD: view-space radius (meters) inside which far-region mesh
// fragments are discarded - the live chunk ring owns that space (live wins;
// the under-terrain far fill must not show through live LOD seam cracks at
// close range, where shadow/SSAO render it near-black). Default 0.0 disables
// the clip; live chunk and static mesh draws never set it.
uniform float u_farClipInnerRadius;
uniform float u_farClipFarRadius;

// Worldgen-preview far-field: a CENTER-relative (world-space XZ) variant of the
// inner clip above. The preview is an external orbit camera looking at a fixed
// diorama centre, so the camera-relative u_farClipInnerRadius would discard a
// moving 176 m disc around the orbiting camera (wrong). Instead, far-region
// fragments whose world XZ lies within u_farPreviewInnerRadius of
// u_farPreviewCenterXZ are discarded — the small bounded live slice owns that
// space, so the coarse far mesh cannot poke through it. Default radius 0.0
// disables it (every game draw + live/static mesh draw); only the preview far
// draws set it > 0.
uniform vec2 u_farPreviewCenterXZ;
uniform float u_farPreviewInnerRadius;

// Unjittered matrices for both samples. Raster depth still uses the jittered projection.
uniform mat4 u_current_view_proj;
uniform mat4 u_prev_view_proj;
uniform vec2 u_inv_screen_size;
uniform vec2 u_jitter_ndc;

// Ladder-only ownership and clipping. All other shared shader paths are inert.
// std430 mirror of FarDrawRecord: 16-byte alignment, 112-byte array stride.
struct FarDrawRecord {
    vec3 relative_origin; int arrival_eligible; // 0, 12
    vec3 world_origin; uint vertex_word_base;   // 16, 28
    ivec3 origin_chunk; uint index_base;        // 32, 44
    vec3 origin_remainder; uint reserved;       // 48, 60 (reserved stays zero)
    vec2 child_local_y_spans[4];                // 64, stride 8
    vec4 tier_values;                          // 96: edge, outer, finer, bias
};
// Only the terrain MDI variant carries these values. Keep the ordinary
// uniform path and the reference record shader free of extra varyings.
#ifdef LUMIN_FAR_FLAT_RECORDS
flat in FarDrawRecord farRecord;
#define FAR_RECORD farRecord
#else
#define FAR_RECORD u_farRecords[fs_in.FarRecord]
layout(std430, binding = 4) readonly buffer FarWorldDrawRecords {
    FarDrawRecord u_farRecords[];
};
#endif
uniform int u_farUseRecords;

uniform int u_farWorldLadder;
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
uniform float u_farRayBiasMeters;
// Shared with the vertex stage: exactly the projection used for rasterization.
uniform mat4 projection;
#endif
uniform float u_farOuterRadius;
uniform float u_farTileEdge;
uniform int u_farArrivalEligible;
uniform float u_farFinerOuterRadius;
uniform vec2 u_farChildY[4];
uniform ivec3 u_farOriginChunk;
uniform vec3 u_farOriginRemainder;
uniform int u_farLiveCellCount;
layout(std430, binding = 7) readonly buffer FarWorldLiveOwnership {
    ivec4 u_farLiveCells[];
};
// Aliases of the current ladder draw's existing VBO/EBO, not extra stores.
// FarTileVertex is three 32-bit words; position occupies the low 48 bits.
layout(std430, binding = 5) readonly buffer FarWorldVertices {
    uint u_farVertexWords[];
};
layout(std430, binding = 6) readonly buffer FarWorldIndices {
    uint u_farIndices[];
};
// Input from the vertex shader, with "flat" interpolation for the integer ID
in VS_OUT {
    vec3 FragPos;      // VIEW SPACE
    vec3 Normal;       // VIEW SPACE
    vec3 WorldPos;     // WORLD SPACE (triplanar projection)
    vec3 WorldNormal;  // WORLD SPACE
    vec2 UV;           // mesh UV (skinned/static texturing, )
    flat uint MaterialID;
    vec4 GroundWeights; // interpolated Stone, Soil, Grass, Sand coverage
    float DeepslateWeight;
    flat vec3 PropVariation;
    flat vec3 PropStory;
    flat vec4 PropMarks;
    flat vec2 PropFire;
    vec3 Tint;         // per-instance albedo tint (1,1,1 = no-op)
    vec3 PrevWorldPos; //  TAAU: world pos with PREVIOUS-frame wind sway (== WorldPos for static)
    vec3 FarRelativeWorldPos; // ladder-only, unbiased and never view-rotated
    vec3 FarTileLocalPos; // unbiased stored vertex position, before camera subtraction
    flat uint FarRecord;
} fs_in;

bool farUsesRecords() {
    return u_farWorldLadder == 1 && u_farUseRecords == 1;
}
int farArrivalEligible() {
    return farUsesRecords() ? FAR_RECORD.arrival_eligible : u_farArrivalEligible;
}
vec2 farChildY(int child) {
    return farUsesRecords() ? FAR_RECORD.child_local_y_spans[child] : u_farChildY[child];
}
ivec3 farOriginChunk() {
    return farUsesRecords() ? FAR_RECORD.origin_chunk : u_farOriginChunk;
}
vec3 farOriginRemainder() {
    return farUsesRecords() ? FAR_RECORD.origin_remainder : u_farOriginRemainder;
}
float farTileEdge() {
    return farUsesRecords() ? FAR_RECORD.tier_values.x : u_farTileEdge;
}
float farOuterRadius() {
    return farUsesRecords() ? FAR_RECORD.tier_values.y : u_farOuterRadius;
}
float farFinerOuterRadius() {
    return farUsesRecords() ? FAR_RECORD.tier_values.z : u_farFinerOuterRadius;
}
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
float farRayBiasMeters() {
    return farUsesRecords() ? FAR_RECORD.tier_values.w : u_farRayBiasMeters;
}
#endif
bool farCellLess(ivec3 a, ivec3 b) {
    if (a.x != b.x) return a.x < b.x;
    if (a.y != b.y) return a.y < b.y;
    return a.z < b.z;
}
bool farLiveOwns(vec3 local, uint materialId) {
    // Canonical tile/span origins are integer multiples of 16 (remainder=0).
    // Adding zero preserves the stored float local; /16 is exact binary scaling.
    // Integer boundary locals, or integer remainder + integer local below 2^24,
    // are exact. farTileLocal restores constant axes from the indexed vertices.
    // floor supplies negative half-open semantics; key addition stays integer.
    // CPU mirror: FarWorldChunkCell(FarWorldCellOrigin, local). Never use camera
    // relative round trips or view rotation to decide a chunk or child boundary.
    ivec3 cell = farOriginChunk() + ivec3(floor((farOriginRemainder() + local) / 16.0));
    int lo = 0;
    int hi = u_farLiveCellCount;
    // 8192 cells need at most 14 lower-bound steps, including the final cell.
    for (int stepIndex = 0; stepIndex < 14 && lo < hi; ++stepIndex) {
        int middle = lo + (hi - lo) / 2;
        if (farCellLess(u_farLiveCells[middle].xyz, cell)) lo = middle + 1;
        else hi = middle;
    }
    int readiness = materialId == 200u ? 2 : 1;
    return lo < u_farLiveCellCount && all(equal(u_farLiveCells[lo].xyz, cell)) &&
           (u_farLiveCells[lo].w & readiness) != 0;
}



vec3 farVertexLocal(uint index) {
    uint vertexBase = farUsesRecords() ? FAR_RECORD.vertex_word_base : 0u;
    uint word = vertexBase + index * 3u;
    uint packedXY = u_farVertexWords[word];
    uint packedZ = u_farVertexWords[word + 1u];
    float edge = farTileEdge();
    return vec3(packedXY & 65535u, packedXY >> 16u, packedZ & 65535u) *
           vec3(edge / 32768.0, edge / 8192.0, edge / 32768.0);
}
vec3 farTileLocal() {
    uint indexBase = farUsesRecords() ? FAR_RECORD.index_base : 0u;
    uint first = indexBase + uint(gl_PrimitiveID) * 3u;
    vec3 a = farVertexLocal(u_farIndices[first]);
    vec3 b = farVertexLocal(u_farIndices[first + 1u]);
    vec3 c = farVertexLocal(u_farIndices[first + 2u]);
    // Smooth perspective interpolation can move even a constant nonzero local
    // one ULP below its boundary. Exact vertex equality proves a constant plane;
    // select its stored coordinate without rounding or snapping varying axes.
    // This also survives near clipping, which retains the source primitive ID.
    bvec3 constantAxis = bvec3(equal(a, b).x && equal(a, c).x,
                               equal(a, b).y && equal(a, c).y,
                               equal(a, b).z && equal(a, c).z);
    return mix(fs_in.FarTileLocalPos, a, constantAxis);
}

//  terrain visual-fidelity (visual-fidelity warm palette floor),: the 256px terrain
// textures read muddy/low-contrast. Amplify the EXISTING high-frequency detail
// (unsharp mask vs a mip-blurred base) so the surface de-muds + carries visible
// detail, and boost normal-map strength so relief catches light. Mean-preserving
// (no exposure shift); auto-fades at distance where the texture is minified
// (sharp ~= blur), so it lifts the visible near/mid terrain. Cheap (3 extra
// textureLod + a few mults).
const float kDetailBlurLod = 3.0;   // mip level used as the unsharp low-freq base
const float kDetailGain    = 1.4;   // high-freq amplification (>1 sharpens). Grass overhaul: lowered
                                    // 2.2->1.4 so the terrain (esp. grass) stops reading as a wavy/liquid
                                    // "algae" surface — softer relief, less amplified ripple..
// NOTE: a normal-map strength boost was tried here and dropped — it amplifies a
// pre-existing sky-ambient blue-speckle LIGHTING artifact on terrain facets without
// adding meaningful detail (the albedo unsharp carries the gain). The speckle is a
// separate lighting implementation note (terrain lighting contract).

// Vertex normals smooth across ridges; using them for projection gives cliffs
// weight in the collapsed top-down projection and stretches its texels.
vec3 terrain_surface_normal(vec3 viewPos, vec3 smoothNormal) {
    // Differentiate camera-relative coordinates, then undo the rigid view rotation.
    vec3 face = transpose(u_normalViewMatrix) * cross(dFdx(viewPos), dFdy(viewPos));
    float extent = dot(face, face);
    vec3 n = extent > 1e-20 ? face * inversesqrt(extent) : smoothNormal;
    return dot(n, smoothNormal) < 0.0 ? -n : n;
}

// Triplanar blend weights from a world-space normal (sharpened, normalized).
vec3 triplanar_weights(vec3 n) {
    vec3 w = pow(abs(n), vec3(4.0));
    return w / max(w.x + w.y + w.z, 1e-4);
}

//  macro material variation: cheap spatially-coherent value noise to jitter the
// slope/height material boundaries so they read as natural transitions, not clean
// contour lines. Deterministic in WORLD space (no temporal shimmer under motion).
float hash13(vec3 p) {
    p = fract(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return fract((p.x + p.y) * p.z);
}
float vnoise(vec3 p) {
    vec3 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float n000 = hash13(i + vec3(0,0,0)), n100 = hash13(i + vec3(1,0,0));
    float n010 = hash13(i + vec3(0,1,0)), n110 = hash13(i + vec3(1,1,0));
    float n001 = hash13(i + vec3(0,0,1)), n101 = hash13(i + vec3(1,0,1));
    float n011 = hash13(i + vec3(0,1,1)), n111 = hash13(i + vec3(1,1,1));
    float nx00 = mix(n000, n100, f.x), nx10 = mix(n010, n110, f.x);
    float nx01 = mix(n001, n101, f.x), nx11 = mix(n011, n111, f.x);
    return mix(mix(nx00, nx10, f.y), mix(nx01, nx11, f.y), f.z);
}

// Explicit gradients keep material sampling defined across divergent blend lanes.
vec4 sampleTerrain(sampler2DArray image, vec3 uvw, vec2 dx, vec2 dy) {
    float biasScale = exp2(u_lodBias);
#ifdef LUMIN_DIAG_SURFACE
    // Texel density from the exact production gradients and sampler dimensions.
    diagnosticFootprint(image, dx * biasScale, dy * biasScale);
    diagnosticCheck(textureGrad(image, uvw, dx * biasScale, dy * biasScale));
#endif
    return textureGrad(image, uvw, dx * biasScale, dy * biasScale);
}

// Triplanar albedo sample from the terrain array, with unsharp detail amplification.
vec3 triplanar_albedo(vec3 worldPos, vec3 weights, float layer, float scale, vec3 dx, vec3 dy) {
    vec2 uv_x = worldPos.zy * scale;
    vec2 uv_y = worldPos.xz * scale;
    vec2 uv_z = worldPos.xy * scale;
    vec3 cx = sampleTerrain(u_terrainTextures, vec3(uv_x, layer), dx.zy * scale, dy.zy * scale).rgb;
    vec3 cy = sampleTerrain(u_terrainTextures, vec3(uv_y, layer), dx.xz * scale, dy.xz * scale).rgb;
    vec3 cz = sampleTerrain(u_terrainTextures, vec3(uv_z, layer), dx.xy * scale, dy.xy * scale).rgb;
    vec3 sharp = cx * weights.x + cy * weights.y + cz * weights.z;
    // Mip-blurred base for the unsharp mask (mean-preserving high-freq boost).
    // Track the fragment's ACTUAL mip and keep the blur a fixed number of mips
    // ABOVE it, instead of pinning the blur at kDetailBlurLod. Pinned, the sharp
    // sample minified at distance until sharp~=blur and the detail gain collapsed
    // -> flat plastic terrain at mid/far range. Tracking the mip preserves a
    // constant sharp-vs-blur separation across the whole view distance, so surface
    // detail survives to the horizon. Mean-preserving (unsharp), so the calibration
    // luminance is unchanged near camera.
    vec2 texSize = vec2(textureSize(u_terrainTextures, 0).xy);
    vec3 footprint = vec3(
        max(length(dx.zy * scale * texSize), length(dy.zy * scale * texSize)),
        max(length(dx.xz * scale * texSize), length(dy.xz * scale * texSize)),
        max(length(dx.xy * scale * texSize), length(dy.xy * scale * texSize)));
    vec3 baseLod = max(log2(max(footprint, vec3(1e-8))), vec3(0.0));
    // Keep the blur separated from the biased sharp sample.
    vec3 blurLod = baseLod + kDetailBlurLod + u_lodBias;
    vec3 bx = textureLod(u_terrainTextures, vec3(uv_x, layer), blurLod.x).rgb;
    vec3 by = textureLod(u_terrainTextures, vec3(uv_y, layer), blurLod.y).rgb;
    vec3 bz = textureLod(u_terrainTextures, vec3(uv_z, layer), blurLod.z).rgb;
    vec3 blur = bx * weights.x + by * weights.y + bz * weights.z;
#ifdef LUMIN_DIAG_SURFACE
    diagnosticCheck(vec4(bx, 0.0));
    diagnosticCheck(vec4(by, 0.0));
    diagnosticCheck(vec4(bz, 0.0));
#endif
    return clamp(blur + (sharp - blur) * kDetailGain, 0.0, 1.0);
}

// Triplanar tangent-space normal sample, reoriented to world space via the
// whiteout blend (Ben Golus): perturb each axis projection's geometric normal
// by its sampled tangent-space normal, then blend by the triplanar weights.
vec3 triplanar_normal(vec3 worldPos, vec3 geomN, vec3 weights, float layer, float scale, vec3 dx, vec3 dy) {
    vec2 uv_x = worldPos.zy * scale;
    vec2 uv_y = worldPos.xz * scale;
    vec2 uv_z = worldPos.xy * scale;
    vec3 nx = sampleTerrain(u_terrainNormals, vec3(uv_x, layer), dx.zy * scale, dy.zy * scale).xyz * 2.0 - 1.0;
    vec3 ny = sampleTerrain(u_terrainNormals, vec3(uv_y, layer), dx.xz * scale, dy.xz * scale).xyz * 2.0 - 1.0;
    vec3 nz = sampleTerrain(u_terrainNormals, vec3(uv_z, layer), dx.xy * scale, dy.xy * scale).xyz * 2.0 - 1.0;
    // Whiteout blend: add the geometric normal into the z of each tangent-space
    // sample, swizzle into world axes, then weight-blend.
    vec3 wx = vec3(nx.xy + geomN.zy, abs(nx.z) * geomN.x);
    vec3 wy = vec3(ny.xy + geomN.xz, abs(ny.z) * geomN.y);
    vec3 wz = vec3(nz.xy + geomN.xy, abs(nz.z) * geomN.z);
    vec3 worldN =
        wx.zyx * weights.x +
        wy.xzy * weights.y +
        wz.xyz * weights.z;
    return normalize(worldN);
}

// terrain PBR roughness-map: triplanar per-texel roughness (.r), same projection as albedo.
float triplanar_roughness(vec3 worldPos, vec3 weights, float layer, float scale, vec3 dx, vec3 dy) {
    vec2 uv_x = worldPos.zy * scale;
    vec2 uv_y = worldPos.xz * scale;
    vec2 uv_z = worldPos.xy * scale;
    float rx = sampleTerrain(u_terrainRoughness, vec3(uv_x, layer), dx.zy * scale, dy.zy * scale).r;
    float ry = sampleTerrain(u_terrainRoughness, vec3(uv_y, layer), dx.xz * scale, dy.xz * scale).r;
    float rz = sampleTerrain(u_terrainRoughness, vec3(uv_z, layer), dx.xy * scale, dy.xy * scale).r;
    // Rock-speckle fix (render-only): the AmbientCG roughness plates carry a sparse
    // scatter of near-zero (near-mirror) texels. At the noon sun those collapse GGX
    // a2 -> ~0 and spike a pinpoint white specular highlight = the BRIGHT SPECKS on
    // rock/terrain. Raise the floor to 0.35 (matte stone) so micro-variation survives
    // (0.35..1.0) without the mirror spikes. Shared by all terrain mats (all matte). No world_hash.
    return clamp(rx * weights.x + ry * weights.y + rz * weights.z, 0.35, 1.0);
}

vec3 materialAlbedo(uint materialId) {
    // --- Base (flat) albedo per material id ---
    vec3 albedo = vec3(0.7);
    switch (materialId) {
        case 1u: albedo = vec3(0.5); break;                    // Stone
        case 2u: albedo = vec3(0.3, 0.15, 0.05); break;        // Soil
        case 3u: albedo = vec3(0.2, 0.6, 0.15); break;         // Grass
        case 4u: albedo = vec3(0.9, 0.8, 0.5); break;          // Sand

    }

    return albedo;
}

// Evaluate one material before coverage blending, including its own calibration.
void terrainSurface(uint materialId, vec3 worldPos, vec3 dx, vec3 dy, vec3 surfaceN,
                    inout vec3 worldN, out vec3 albedo, out float roughness,
                    out float metallic, out float ao) {
    float matIndex = float(materialId) / 255.0;
    vec4 matProps = texture(u_materialLUT, vec2(matIndex, lutRowV(0)));
    vec4 texInfo = texture(u_materialLUT, vec2(matIndex, lutRowV(1)));
    float albedoScale = texture(u_materialLUT, vec2(matIndex, lutRowV(2))).g;
    vec3 albedoTint = texture(u_materialLUT, vec2(matIndex, lutRowV(3))).rgb;
#ifdef LUMIN_DIAG_SURFACE
    diagnosticCheck(matProps);
    diagnosticCheck(texInfo);
    diagnosticCheck(vec4(albedoScale, albedoTint));
#endif
    albedo = materialAlbedo(materialId);
    roughness = matProps.g;
    metallic = matProps.r;
    ao = matProps.b;
    if (texInfo.a <= 0.5) return;
    float texLayer = floor(texInfo.r * 255.0 + 0.5);
    float normLayer = floor(texInfo.g * 255.0 + 0.5);
    float tiling = max(texInfo.b * 64.0, 0.0625);
    float scale = 1.0 / tiling; // repeats per world unit
    vec3 weights = triplanar_weights(u_macroRockOverlay == 1 ? surfaceN : worldN);
#ifdef LUMIN_DIAG_SURFACE
    diagnosticRecordMip(diagnosticTerrainMips[materialId >= 1u && materialId <= 5u ? int(materialId) : 0]);
    // Observe the production result, including failures, before any visualization mapping.
    diagnosticHasWeights = true;
    diagnosticWeights = weights;
    diagnosticCheck(vec4(weights, 0.0));
    diagnosticBadWeights = diagnosticBadWeights || any(lessThan(weights, vec3(0.0))) ||
        any(greaterThan(weights, vec3(1.0))) || abs(dot(weights, vec3(1.0)) - 1.0) > 0.001;
#endif
    // Coverage follows the interpolated terrain normal before normal mapping.
    // A derivative face normal is constant per triangle: using it for slope
    // reintroduces hard rock/sand edges even with blended material lanes.
    // Keep that face normal for cliff projection above (avoids stretched texels).
    float geomSlope = worldN.y; // up-facing-ness (1 flat, 0 vertical), pre normal-map
    vec3 baseAlbedo = triplanar_albedo(worldPos, weights, texLayer, scale, dx, dy);
    vec3 baseN      = triplanar_normal(worldPos, worldN, weights, normLayer, scale, dx, dy);
    // terrain PBR roughness-map: per-texel roughness from the AmbientCG roughness map
    // (replaces the flat per-material scalar). Falls back to the scalar when
    // the map array is unavailable.
    float baseRoughness = (u_terrainRoughnessValid == 1)
        ? triplanar_roughness(worldPos, weights, texLayer, scale, dx, dy): roughness;
    // Grass and dry soil are matte. The Grass003 plate is a glossy wet-blade
    // photo (median 0.29, three quarters of its texels under the 0.35 floor),
    // so sunlit grass slopes rendered as white GGX blotches over the dark
    // albedo. Their authored roughness (materials.json) is the floor; the plate
    // only adds variation above it.
    if (materialId == 2u || materialId == 3u) baseRoughness = max(baseRoughness, roughness);

    if (materialId == 4u) {
        // A finer, incommensurate scale breaks the plate's short repeat.
        vec3 detailPos = worldPos * 4.17 + vec3(37.0, 17.0, 53.0);
        vec3 detailDx = dx * 4.17, detailDy = dy * 4.17;
        float detailWeight = mix(0.25, 0.45, vnoise(worldPos * 0.13));
#ifdef LUMIN_DIAG_SURFACE
        diagnosticRecordMip(diagnosticSandMip);
#endif
        baseAlbedo = mix(baseAlbedo, triplanar_albedo(detailPos, weights, texLayer, scale, detailDx, detailDy), detailWeight);
        baseN = normalize(mix(baseN, triplanar_normal(detailPos, worldN, weights, normLayer, scale, detailDx, detailDy), detailWeight));
        if (u_terrainRoughnessValid == 1) {
            baseRoughness = mix(baseRoughness, triplanar_roughness(detailPos, weights, texLayer, scale, detailDx, detailDy), detailWeight);
        }
    }

    // Calibrate each source before rock substitution and coverage blending.
    baseAlbedo *= albedoScale * albedoTint;

    // Natural ground, including sand, exposes rock on steep faces. Flat sand
    // keeps its calibrated reflectance. Jitter is bounded to +/-0.09, so slopes
    // at or above 0.89 need no noise evaluation or additional texture samples.
    if (u_macroRockOverlay == 1 && geomSlope < 0.89 && materialId >= 1u && materialId <= 4u) {
        float jitter = (vnoise(worldPos * 0.05) - 0.5) * 0.18; // ~20 m break-up
        float rockW = 1.0 - smoothstep(0.50 + jitter, 0.80 + jitter, geomSlope); // steep -> rock
        if (rockW > 0.002) {
            vec4 rockInfo = texture(u_materialLUT, vec2(1.0/255.0, lutRowV(1))); // Stone row 1
#ifdef LUMIN_DIAG_SURFACE
            diagnosticCheck(rockInfo);
            diagnosticRecordMip(diagnosticTerrainMips[1]);
#endif
            float rockTex   = floor(rockInfo.r * 255.0 + 0.5);
            float rockNrm   = floor(rockInfo.g * 255.0 + 0.5);
            float rockScale = 1.0 / max(rockInfo.b * 64.0, 0.0625);
            vec3 rockAlbedo = triplanar_albedo(worldPos, weights, rockTex, rockScale, dx, dy);
            float rockAlbedoScale = texture(u_materialLUT, vec2(1.0 / 255.0, lutRowV(2))).g;
            vec3 rockAlbedoTint = texture(u_materialLUT, vec2(1.0 / 255.0, lutRowV(3))).rgb;
#ifdef LUMIN_DIAG_SURFACE
            diagnosticCheck(vec4(rockAlbedoScale, rockAlbedoTint));
#endif
            rockAlbedo *= rockAlbedoScale * rockAlbedoTint;
            vec3 rockN      = triplanar_normal(worldPos, worldN, weights, rockNrm, rockScale, dx, dy);
            baseAlbedo = mix(baseAlbedo, rockAlbedo, rockW);
            baseN      = normalize(mix(baseN, rockN, rockW));
            vec4 rockProps = texture(u_materialLUT, vec2(1.0 / 255.0, lutRowV(0)));
#ifdef LUMIN_DIAG_SURFACE
            diagnosticCheck(rockProps);
#endif
            float rockRough = u_terrainRoughnessValid == 1
                ? triplanar_roughness(worldPos, weights, rockTex, rockScale, dx, dy)
                : rockProps.g;
            baseRoughness = mix(baseRoughness, rockRough, rockW);
            metallic = mix(metallic, rockProps.r, rockW);
        }
    }
    worldN = baseN;
    albedo = baseAlbedo;
    roughness = baseRoughness;
}

float diagnosticProjectionMip(sampler2DArray image, vec3 projected) {
    // Query the actual sampler, including anisotropy and mip clamps. The uniform
    // bias scales the same projection derivatives used by textureGrad/sampleBias.
    return max(textureQueryLod(image, projected.zy).x,
               max(textureQueryLod(image, projected.xz).x,
                   textureQueryLod(image, projected.xy).x));
}
float diagnosticTerrainMip(vec3 position, float scale) {
    vec3 projected = position * (scale * exp2(u_lodBias));
    float lod = max(diagnosticProjectionMip(u_terrainTextures, projected),
                    diagnosticProjectionMip(u_terrainNormals, projected));
    if (u_terrainRoughnessValid == 1)
        lod = max(lod, diagnosticProjectionMip(u_terrainRoughness, projected));
    return lod;
}
#ifdef LUMIN_DIAG_SURFACE
void diagnosticQueryMips() {
    // Six bounded material slots, three projections and at most three arrays per
    // slot, plus sand detail and three UV arrays: <=66 LOD queries + seven LUT fetches.
    // Run before ALL discards and lane divergence; only consumed samples are recorded.
    for (int slot = 0; slot < 6; ++slot) {
        uint material = slot == 0 ? fs_in.MaterialID : uint(slot);
        vec4 info = texture(u_materialLUT, vec2(float(material) / 255.0, lutRowV(1)));
        float scale = 1.0 / max(info.b * 64.0, 0.0625);
        diagnosticTerrainMips[slot] = diagnosticTerrainMip(fs_in.WorldPos, scale);
    }
    vec4 sandInfo = texture(u_materialLUT, vec2(4.0 / 255.0, lutRowV(1)));
    float sandScale = 1.0 / max(sandInfo.b * 64.0, 0.0625);
    diagnosticSandMip = diagnosticTerrainMip(fs_in.WorldPos * 4.17 + vec3(37.0, 17.0, 53.0), sandScale);
    vec2 uv = fs_in.UV * exp2(u_lodBias);
    diagnosticUvMips = vec3(textureQueryLod(u_skinnedTextures, uv).x,
                            textureQueryLod(u_staticNormals, uv).x,
                            textureQueryLod(u_staticSurface, uv).x);
}
#endif
void main()
{
    vec3 worldDx = dFdx(fs_in.WorldPos), worldDy = dFdy(fs_in.WorldPos);
    // The draw-uniform terrain gate keeps derivatives before any discard.
    vec3 surfaceN = vec3(0.0);
    if (u_macroRockOverlay == 1) {
        surfaceN = terrain_surface_normal(fs_in.FragPos, normalize(fs_in.WorldNormal));
    }
    float debugMip = 0.0;
    if (u_mipDebug) {
        if (u_skinnedAlbedoLayer >= 0) {
            debugMip = textureQueryLod(u_skinnedTextures, fs_in.UV * exp2(u_lodBias)).x;
        } else if (u_macroRockOverlay == 1) {
            vec2 coord = vec2(float(fs_in.MaterialID) / 255.0, lutRowV(1));
            float tile = max(texture(u_materialLUT, coord).b * 64.0, 0.0625);
            debugMip = diagnosticTerrainMip(fs_in.WorldPos, 1.0 / tile)
                       + log2(1024.0 / float(textureSize(u_terrainTextures, 0).x));
        }
    }
#ifdef LUMIN_DIAG_SURFACE
    if (u_surfaceMode == 30) {
        diagnosticQueryMips();
    }
    diagnosticRasterDepth = gl_FragCoord.z;
#endif
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
    // A program writing gl_FragDepth must assign it on every surviving path.
    // Live, legacy, static and skinned depth/material outputs stay inert.
    gl_FragDepth = gl_FragCoord.z;
    vec3 depthPosition = fs_in.FragPos;
    if (u_farWorldLadder == 1) {
        if (any(isnan(depthPosition)) || any(isinf(depthPosition)) ||
            isnan(farRayBiasMeters()) || isinf(farRayBiasMeters()) || farRayBiasMeters() < 0.0)
            discard;
        float radius = length(depthPosition);
        if (isnan(radius) || isinf(radius) || radius <= 0.0) discard;
        depthPosition *= 1.0 + farRayBiasMeters() / radius;
        if (any(isnan(depthPosition)) || any(isinf(depthPosition))) discard;
        vec4 biasedClip = projection * vec4(depthPosition, 1.0);
        if (any(isnan(biasedClip)) || any(isinf(biasedClip)) || biasedClip.w <= 0.0) discard;
        float biasedDepth = biasedClip.z / biasedClip.w;
        // Production float near-plane rounding: exactly nextafter(1.0f, 2.0f),
        // matching ProjectFarWorldRayBias without widening any other boundary.
        float nearDepthUpperBound = uintBitsToFloat(floatBitsToUint(1.0) + 1u);
        if (biasedDepth > 1.0 && biasedDepth <= nearDepthUpperBound)
            biasedDepth = 1.0;
        if (isnan(biasedDepth) || isinf(biasedDepth) || biasedDepth < 0.0 || biasedDepth > 1.0)
            discard;
        gl_FragDepth = biasedDepth;
    }
#ifdef LUMIN_DIAG_SURFACE
    diagnosticRasterDepth = gl_FragDepth;
#endif
#endif
    gAuthoredSurface = vec4(0.0);
    // Public procedural trees have no leaf-card texture. Give their cards an
    // explicit silhouette instead of drawing opaque rectangular terrain patches.
    bool proceduralLeaf = u_alphaTest == 2;
    if (proceduralLeaf) {
        vec2 leaf = fs_in.UV * 2.0 - 1.0;
        leaf.x *= 1.0 + 0.10 * sin(fs_in.UV.y * 22.0);
        if (dot(leaf, leaf) > 1.0) discard;
    }
    if (fs_in.MaterialID == 7u) { // Water
        discard;
    }
    if (u_farWorldLadder == 1) {
        vec3 relativeWorld = fs_in.FarRelativeWorldPos;
        // Q25/Q27 bind continuous camera-relative sphere/XZ distance tests,
        // not cell decisions. Float roundoff is confined to the radius surface;
        // the prescribed strict comparisons retain exactly representable limits
        // without expanding a clip band. It cannot change half-open cell ownership.
        float horizontalSquared = dot(relativeWorld.xz, relativeWorld.xz);
        if (dot(relativeWorld, relativeWorld) < 176.0 * 176.0 ||
            horizontalSquared > farOuterRadius() * farOuterRadius())
            discard;
        if (u_farLiveCellCount > 0 || farArrivalEligible() == 1) {
            vec3 local = farTileLocal();
            if (u_farLiveCellCount > 0 && farLiveOwns(local, fs_in.MaterialID))
                discard;
            if (farArrivalEligible() == 1 &&
                horizontalSquared <= farFinerOuterRadius() * farFinerOuterRadius() &&
                all(greaterThanEqual(local.xz, vec2(0.0))) && all(lessThan(local.xz, vec2(farTileEdge())))) {
                int child = int(local.x >= farTileEdge() * 0.5) + 2 * int(local.z >= farTileEdge() * 0.5);
                if (local.y >= farChildY(child).x && local.y <= farChildY(child).y)
                    discard;
            }
        }
    }
    // The vertex band bounds rasterization; retain exact fragment ownership
    // for both far terrain and its water sheets at a reduced horizon. The
    // shipping 3050 m horizon keeps its original vertex-only outer boundary
    // exactly, including rasterization at that boundary (Ultra parity).
    if (u_farWorldLadder != 1 && u_farClipFarRadius > 0.0 && u_farClipFarRadius < 3050.0 &&
        dot(fs_in.FragPos, fs_in.FragPos) > u_farClipFarRadius * u_farClipFarRadius) {
        discard;
    }
    if (u_farWorldLadder != 1 && u_farClipInnerRadius > 0.0 &&
        dot(fs_in.FragPos, fs_in.FragPos) < u_farClipInnerRadius * u_farClipInnerRadius) {
        discard; // far-region fragment inside the live ring: live wins
    }
    if (u_farPreviewInnerRadius > 0.0) {
        // Worldgen-preview far-field: discard far fragments inside the fixed
        // diorama slice (center-relative, world XZ). Keeps the coarse far mesh
        // from poking through the fine live slice for the external orbit camera.
        vec2 dxz = fs_in.WorldPos.xz - u_farPreviewCenterXZ;
        if (dot(dxz, dxz) < u_farPreviewInnerRadius * u_farPreviewInnerRadius) {
            discard;
        }
    }

    // --- Material properties from lookup texture ---
    float matIndex = float(fs_in.MaterialID) / 255.0;
    // sample at the row centers derived from LUT_ROWS (no magic literals).
    vec4 matProps = texture(u_materialLUT, vec2(matIndex, lutRowV(0))); // row 0
    vec4 texInfo  = texture(u_materialLUT, vec2(matIndex, lutRowV(1))); // row 1
#ifdef LUMIN_DIAG_SURFACE
    diagnosticCheck(matProps);
    diagnosticCheck(texInfo);
#endif
    float metallic = matProps.r;
    float roughness = matProps.g;
    float ao = matProps.b;

    vec3 albedo = materialAlbedo(fs_in.MaterialID);
    switch (fs_in.MaterialID) {
        case 6u: albedo = vec3(0.85, 0.95, 1.0); break;        // Luminous Crystal
        // flat far-water sheet. Deep-water albedo so the
        // far field reads as water past the live water ring, WITHOUT the live
        // water.frag reflection/caustic pipeline (too costly and unnecessary at
        // kilometer range). Material id 200 (FarLodSystem::kFarWaterMaterialId).
        //
        // the old albedo (~0.17,0.26,0.36 linear) was
        // a mid-bright sky-tinted blue. The sheet faces straight up, so at the
        // pinned noon sun it takes near-maximum sun irradiance; run through the
        // calibrated exposure chain (SUN_IRRADIANCE_SCALE = PI in lighting_pass)
        // every channel clipped past the ACES knee and the surface rendered flat
        // near-white (measured on-screen sRGB ~233,231,226 - warm-white, B BELOW
        // R) instead of blue. That produced a hard white/cyan seam against the
        // correctly-cyan live water.frag forward pass. The deep-water reflectance
        // of real open ocean is very low (broadband linear albedo well under
        // 0.05, blue-weighted); authoring the sheet at a genuinely deep-water
        // linear albedo keeps the lit surface below the ACES clip so it survives
        // tonemapping as deep blue (B markedly above R) and the live/far seam
        // becomes a soft tint step. Paired with the explicit matte water row in
        // RenderPipeline::init_material_lut (metallic 0, low roughness) so no
        // broad white specular lobe washes the channels back toward white.
        case 200u: albedo = vec3(0.018, 0.065, 0.11); break;
    }

    // --- Triplanar terrain texturing ---
    // Albedo and normal are baked into the G-buffer here so the lighting pass
    // sees the fully textured surface (and the normal-map perturbation feeds
    // shadows/specular). Gated by the LUT has_texture flag so crystal/water and
    // untextured ids keep their flat base color and geometric normal.
    vec3 worldN = normalize(fs_in.WorldNormal);
    float coverage = dot(fs_in.GroundWeights, vec4(1.0)) + fs_in.DeepslateWeight;
    bool naturalCoverage = coverage > 0.999 && fs_in.MaterialID >= 1u && fs_in.MaterialID <= 5u;
    float retentionMask = 1.0;
    bool textured = false;
    // Only authored tangent-space normal maps widen roughness for specular AA.
    bool normalMapped = false;
    float normalLength = 1.0;
    float leafShare = 0.0;
    if (proceduralLeaf || u_leafSurface == 1) {
        // The same leaf reflectance at every mesh LOD avoids a bright green
        // distance band. Keep ground textures and their normal maps off leaves.
        albedo = vec3(0.10, 0.24, 0.045);
        roughness = 0.85;
        metallic = 0.0;
        if (proceduralLeaf) {
            if (!gl_FrontFacing) worldN = -worldN;
            textured = true; // rotate the two-sided world normal into view space below
        }
        // Closed distant shrub hulls keep the inverse-transposed view-space
        // normal: their instances are scaled nonuniformly.
    } else if (u_skinnedAlbedoLayer >= 0 || u_kitFlags != 0) {
        // UV-mapped skinned/creature texturing. Samples the skinned
        // texture array by the mesh UVs; optionally perturbs the normal by a
        // tangent-derivative-free approximation (UV-space normal map, applied in
        // world space via the geometric normal as the z axis).
        // also the static-model lane (tree bark/leaf) — same UV sampling.
#ifdef LUMIN_DIAG_SURFACE
        diagnosticRecordMip(diagnosticUvMips.x);
#endif
        vec4 baseColor = vec4(1.0);
        if ((u_kitFlags & 4) != 0)
            baseColor = texture(u_kitBase, fs_in.UV, u_lodBias);
        else if (u_skinnedAlbedoLayer >= 0)
            baseColor = sampleBias(u_skinnedTextures, vec3(fs_in.UV, float(u_skinnedAlbedoLayer)));
        if (u_kitFlags != 0) {
            baseColor *= u_kitBaseFactor;
            vec3 emission = u_kitEmission.rgb * u_kitEmission.a;
            if ((u_kitFlags & 8) != 0)
                emission *= texture(u_kitMask, fs_in.UV, u_lodBias).rgb;
            if ((u_kitFlags & 2) != 0 && baseColor.a < u_kitCutoff) discard;
            if (u_kitEmission.a > 0.0) gAuthoredSurface = vec4(emission, 1.0);
        } else if (u_alphaTest == 3 && baseColor.a < 0.5) discard;
        albedo = baseColor.rgb * u_albedo_tint;
        leafShare = u_leafLight.a * fs_in.FarRelativeWorldPos.x * baseColor.a;
        if (u_staticSurfaceLayer >= 0) {
#ifdef LUMIN_DIAG_SURFACE
            diagnosticRecordMip(diagnosticUvMips.z);
#endif
            vec4 surface = sampleBias(u_staticSurface, vec3(fs_in.UV, float(u_staticSurfaceLayer)));
            if (u_retentionMask != 0) retentionMask = surface.a;
            ao = surface.r;
            roughness = surface.g;
            metallic = surface.b * u_staticMetallicFactor;
        }
        //  leaf cutout: the source leaf textures are RGB leaf-cards on a BLACK
        // background (no alpha), so key the cutout off luminance — the black inter-
        // leaf gaps are discarded, leaving the lit leaf shapes. NOTE: the array is
        // SRGB8, so `albedo` here is LINEAR; medium-green leaves are only ~0.06-0.1
        // linear luma, so the threshold must be low (black bg is ~0). Only active
        // for alpha-test parts (leaves); opaque otherwise.
        if (u_alphaTest == 1) {
            float leafLuma = dot(albedo, vec3(0.299, 0.587, 0.114));
            if (leafLuma < 0.025) discard;
        }
        if (u_skinnedNormalLayer >= 0) {
#ifdef LUMIN_DIAG_SURFACE
            diagnosticRecordMip(u_staticNormalsBound == 1 ? diagnosticUvMips.y : diagnosticUvMips.x);
#endif
            vec3 tn = (u_staticNormalsBound == 1
                ? sampleBias(u_staticNormals, vec3(fs_in.UV, float(u_skinnedNormalLayer)))
                : sampleBias(u_skinnedTextures, vec3(fs_in.UV, float(u_skinnedNormalLayer)))).xyz * 2.0 - 1.0;
            // BC5 stores X and Y only, and its blue reads as zero.
            if (tn.z <= -0.999) tn.z = sqrt(max(0.0, 1.0 - dot(tn.xy, tn.xy)));
            normalMapped = true;
            // Mip-filtered normals shorten where texels disagree (Toksvig).
            normalLength = length(tn);
            // Derivatives align tangent-space normals to the authored UVs, including mirrors.
            vec3 dp1 = dFdx(fs_in.WorldPos), dp2 = dFdy(fs_in.WorldPos);
            vec2 duv1 = dFdx(fs_in.UV), duv2 = dFdy(fs_in.UV);
            vec3 perpendicular2 = cross(dp2, worldN), perpendicular1 = cross(worldN, dp1);
            vec3 tangent = perpendicular2 * duv1.x + perpendicular1 * duv2.x;
            vec3 bitangent = perpendicular2 * duv1.y + perpendicular1 * duv2.y;
            float extent = max(dot(tangent, tangent), dot(bitangent, bitangent));
            if (extent > 1e-12) {
                float scale = inversesqrt(extent);
                worldN = normalize(tangent * (tn.x * scale) + bitangent * (tn.y * scale) + worldN * tn.z);
            }
        }
        if (u_staticDoubleSided == 1 && !gl_FrontFacing) worldN = -worldN;
        textured = true;
    } else if ((texInfo.a > 0.5 || naturalCoverage) && u_forceFlat == 0) {
        vec3 geomN = worldN;
        if (naturalCoverage) {
            albedo = vec3(0.0);
            worldN = vec3(0.0);
            roughness = 0.0;
            metallic = 0.0;
            ao = 0.0;
            // Packed corners can interpolate to five nonzero lanes. Drop the
            // weakest, preferring the lower registry byte on exact ties.
            int omitted = -1;
            // Reserve Stone for the slope overlay on potentially rocky faces.
            bool rock = u_macroRockOverlay == 1 && geomN.y < 0.89;
            if (fs_in.DeepslateWeight > 0.0 && (rock || fs_in.GroundWeights.x > 0.0) &&
                all(greaterThan(fs_in.GroundWeights.yzw, vec3(0.0)))) {
                omitted = 4;
                float least = fs_in.DeepslateWeight;
                for (int i = 3; i >= (rock ? 1 : 0); --i) {
                    if (fs_in.GroundWeights[i] < least) {
                        least = fs_in.GroundWeights[i];
                        omitted = i;
                    }
                }
                coverage -= least;
            }
            for (int lane = 0; lane < 5; ++lane) {
                if (lane == omitted) continue;
                float weight = lane < 4 ? fs_in.GroundWeights[lane] : fs_in.DeepslateWeight;
                if (weight > 0.0) {
                    vec3 laneN = geomN;
                    vec3 laneAlbedo = vec3(0.7);
                    float laneRoughness, laneMetallic, laneAO;
                    terrainSurface(uint(lane + 1), fs_in.WorldPos, worldDx, worldDy, surfaceN,
                                   laneN, laneAlbedo, laneRoughness, laneMetallic, laneAO);
                    float normalizedWeight = weight / coverage;
                    albedo += laneAlbedo * normalizedWeight;
                    worldN += laneN * normalizedWeight;
                    roughness += laneRoughness * normalizedWeight;
                    metallic += laneMetallic * normalizedWeight;
                    ao += laneAO * normalizedWeight;
                }
            }
            worldN = normalize(worldN);
        } else {
            terrainSurface(fs_in.MaterialID, fs_in.WorldPos, worldDx, worldDy, surfaceN,
                           worldN, albedo, roughness, metallic, ao);
        }
        textured = true;
    }

    // MACRO ALBEDO VARIATION (rendering contract, all-distance terrain detail): the
    // rock/soil triplanar textures mip to a flat uniform tone at vista distance, so
    // terrain — and cave walls especially — read as a single flat brown. Modulate
    // albedo by a low-frequency WORLD-SPACE value noise: computed analytically per
    // fragment, it does NOT mip away, so terrain keeps organic large-scale tonal
    // variation at ANY distance (the visual-fidelity macro-variation lift). Two octaves,
    // natural-ground ids only (1..5; crystal/water/far-water untouched), subtle
    // +-12% so it reads as natural mottling, not blotches. Render-only; the mesh and
    // world_hash are untouched.
    if (fs_in.MaterialID >= 1u && fs_in.MaterialID <= 5u && u_staticSurfaceLayer < 0) {
        float macro  = vnoise(fs_in.WorldPos * 0.012) * 0.6 + vnoise(fs_in.WorldPos * 0.045) * 0.4;
        float macroH = vnoise(fs_in.WorldPos * 0.020 + vec3(31.7));
        albedo *= (1.0 + (macro - 0.5) * 0.45); // +-22% brightness mottle
        // Warm<->cool hue mottle so rock/soil reads as VARIED stone (iron/ochre vs
        // grey/slate) instead of one flat mud tone — the part that actually breaks
        // the uniform-brown look at distance.
        albedo *= mix(vec3(1.10, 1.02, 0.90), vec3(0.90, 0.96, 1.08), macroH);
    }

    // --- G-Buffer output ---
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
    // Depth and position describe the same point. Clips, ownership, material
    // sampling and previous-world reprojection retain their unbiased inputs.
    gPosition = depthPosition;
#else
    gPosition = fs_in.FragPos;
#endif

    // The flat-shaded path keeps the interpolated view-space normal exactly as
    // before (byte-identical for untextured ids); the textured path rotates the
    // normal-mapped world normal into view space so the encoding stays uniform.
    vec3 viewN = textured ? normalize(u_normalViewMatrix * worldN)
: normalize(fs_in.Normal);
    vec2 encoded_normal = encode_octahedral(viewN);
    float material_id_normalized = float(fs_in.MaterialID) / 255.0;
    gNormalMaterial = vec4(encoded_normal * 0.5 + 0.5, 0.0, material_id_normalized);
    writeLeafLight(u_leafLight.rgb, leafShare, gNormalMaterial, gAuthoredSurface);

    // A cutout leaf is one flat card about 4 cm wide. Neither its normal map nor the
    // derivatives inside its triangle see the other leaves sharing a distant pixel, so
    // low sun leaves white dots. Those leaves face any way on this side, and directions
    // spread over a hemisphere average to half length. Close leaves keep their shine.
    if (u_alphaTest == 3) {
        const float leafWidth = 0.04;
        float pixel = min(length(worldDx), length(worldDy));
        normalLength *= 1.0 - 0.5 * clamp(pixel / leafWidth, 0.0, 1.0);
        normalMapped = true;
    }
    // Specular AA: widen normal-mapped roughness by the in-pixel normal variance.
    roughness = filteredRoughness(roughness, worldN, normalLength, normalMapped);
    vec3 variation = propWear(fs_in.PropVariation, fs_in.PropStory);
    tintProp(variation, albedo);
    propStamps(fs_in.UV, fs_in.PropStory, fs_in.PropMarks, albedo, roughness);
    if (variation.y > 0.0 || variation.z > 0.0) {
        float bevel = propBevel(worldDx, worldDy, fs_in.WorldNormal);
        applyPropPatina(variation, bevel, 1.0 - 0.5 * ao, albedo, roughness);
    }
    float propSide = u_staticDoubleSided == 1 && !gl_FrontFacing ? -1.0 : 1.0;
    propDeposits(fs_in.WorldPos, propSide * normalize(fs_in.WorldNormal).y, ao, metallic,
                 fs_in.PropStory, fs_in.PropMarks, albedo, roughness);
    vec3 ember = propFire(fs_in.WorldPos, fs_in.PropFire, albedo, roughness, metallic);
    if (ember.r > 0.0) gAuthoredSurface = vec4(gAuthoredSurface.rgb + ember, max(gAuthoredSurface.a, 1.0));
    if (lodMasked()) discard;
    albedo *= fs_in.Tint;
    // Leaf cards keep their own colour; trunks, rocks and walls take on the soil.
    if (u_alphaTest == 0 &&
        propContact(fs_in.WorldPos, propSide * normalize(fs_in.WorldNormal).y, albedo, roughness,
                    metallic, worldN) > 0.0)
        gNormalMaterial.xy = encode_octahedral(normalize(u_normalViewMatrix * worldN)) * 0.5 + 0.5;
    if (u_coat.w > 0.0) {
        // Kit finish 9: octahedral axis across the hairs plus strength. Subsurface
        // and this kind use even tags, so all eight strength bits stay exact.
        vec3 coatNormal = normalize(worldN);
        vec3 lie = u_coat.xyz - coatNormal * dot(coatNormal, u_coat.xyz);
        float strength = u_coat.w * smoothstep(0.05, 0.35, length(lie));
        uint bits = uint(round(clamp(strength, 0.0, 1.0) * 255.0));
        if (bits > 0u) {
            vec3 across = normalize(cross(coatNormal, lie));
            gNormalMaterial.ba = encode_octahedral(normalize(u_normalViewMatrix * across)) * 0.5 + 0.5;
            gAuthoredSurface.a = float(2560u + 2u * bits);
        }
    }
    gAlbedoRoughness = vec4(albedo, roughness);
    if (fs_in.MaterialID != 200u) {
        vec4 weights = fs_in.GroundWeights + vec4(fs_in.DeepslateWeight, 0.0, 0.0, 0.0);
        float side = (proceduralLeaf || u_staticDoubleSided == 1) && !gl_FrontFacing ? -1.0 : 1.0;
        applySurfaceWeather(gAlbedoRoughness, fs_in.WorldPos, side * normalize(fs_in.WorldNormal).y,
                            ao, naturalCoverage ? u_surfaceGround * (weights / coverage) : u_surfaceResponse,
                            retentionMask, naturalCoverage);
    }
    if (u_mipDebug) {
        float t = clamp(floor(debugMip) / 8.0, 0.0, 1.0);
        gAlbedoRoughness.rgb = vec3(t, 1.0 - abs(2.0 * t - 1.0), 1.0 - t);
    }
#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
    gMetallicAO = vec2(metallic, ao);
#ifdef LUMINUMBRA_FAR_WORLD_LADDER
    // Signed RG16F AO tag, mirrored by FarWorldSurfaceTag.h. Keep RGBA8
    // normal/material and marker emissivity intact. This common output also
    // tags material-200 water; no distance or material-ID classification.
    if (u_farWorldLadder == 1)
        gMetallicAO.g = -(1.0 + ao);
#endif
    // Use the same interpolation and projection arithmetic on both sides. A
    // stationary point cancels exactly even between different jitter phases.
    vec4 currClip = u_current_view_proj * vec4(fs_in.WorldPos, 1.0);
    vec4 prevClip = u_prev_view_proj * vec4(fs_in.PrevWorldPos, 1.0);
    gMotionVector = vec2(0.0);
    if (prevClip.w > 1e-5 && all(greaterThan(u_inv_screen_size, vec2(0.0)))) {
        // Standalone raster probes can supply just the jittered projection.
        // In RH perspective adding jitter to projection[2] subtracts it from NDC.
        vec2 current = currClip.w > 1e-5 ? currClip.xy / currClip.w :
            gl_FragCoord.xy * u_inv_screen_size * 2.0 - 1.0 + u_jitter_ndc;
        vec2 delta = prevClip.xy / prevClip.w - current;
        gMotionVector = delta * vec2(0.5, -0.5) / u_inv_screen_size;
    }
#ifdef LUMIN_DIAG_SURFACE
    // Check raw outputs before RGBA8/RG16F storage, decode, tonemap or clamping.
    diagnosticCheck(vec4(gPosition, 0.0));
    diagnosticCheck(gNormalMaterial);
    diagnosticCheck(gAlbedoRoughness);
    diagnosticCheck(vec4(gMetallicAO, gMotionVector));
    diagnosticCheck(gAuthoredSurface);
    diagnosticCheck(vec4(worldN, 0.0));
    diagnosticCheck(vec4(viewN, 0.0));
    vec3 diagnosticValue = vec3(0.0);
    bool diagnosticAvailable = u_surfaceMode == 33;
    if (u_surfaceMode == 30 || u_surfaceMode == 31) {
        diagnosticAvailable = diagnosticMip >= 0.0;
        diagnosticValue = vec3(u_surfaceMode == 30 ? diagnosticMip : diagnosticDensity);
    } else if (u_surfaceMode == 32) {
        diagnosticAvailable = diagnosticHasWeights;
        diagnosticValue = diagnosticWeights;
    }
    // Negative payloads reserve disjoint sentinel colours; valid data never uses them.
    if (diagnosticBadWeights && u_surfaceMode == 32) diagnosticValue = vec3(-2.0, 0.0, -2.0);
    if (diagnosticNonfinite) diagnosticValue = vec3(-1.0, 0.0, -1.0);
    if (diagnosticAvailable || diagnosticNonfinite)
        gDiagnosticSurface = vec4(diagnosticValue, diagnosticRasterDepth);
    else gDiagnosticSurface = vec4(0.0);
    // Count surviving opaque fragments independently of material colour and raster depth.
    if (u_surfaceMode == 37) gDiagnosticSurface = vec4(1.0, 0.0, 0.0, 0.0);
#endif
}
