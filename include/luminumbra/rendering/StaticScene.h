#pragma once

#include "PropVariation.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

using StaticMatrix4 = std::array<double, 16>; // Column-major full affine matrix.
using StaticMatrix3 = std::array<double, 9>;
inline constexpr StaticMatrix4 kStaticIdentity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
struct StaticBounds {
    std::array<double, 3> minimum{}, maximum{};
};
struct StaticVertex {
    std::array<float, 3> position{}, normal{};
    std::array<float, 2> uv{}; // Compiler-selected raw UVs; not transformed again at load.
};
struct StaticMesh {
    std::string identity; // Manifest digest + immutable member name.
    std::vector<StaticVertex> vertices;
    std::vector<std::uint32_t> indices;
    StaticBounds bounds;
    // Baked wear texel per vertex (convex, concave, cavity, relief); empty when the
    // compiled mesh carries no wear channel.
    std::vector<std::array<std::uint8_t, 4>> wear;
    // Normalized trunk, branch, flutter and phase per vertex, as in canopies. Empty stands still.
    std::vector<std::array<std::uint8_t, 4>> wind;
    std::vector<float> growth_order; // Optional CPU stream, indexed like wind.
};
enum class StaticEncoding {
    Linear,
    Srgb
};
enum class StaticStorage {
    Rgba8,
    Bc1,
    Bc5,
    Bc7,
    Bc4,
    Bc6h,
    Rgba16f // Half-float RGBA, the CPU fallback for BC6H.
};
struct StaticMip {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba8; // Packed pixels or 4x4 blocks according to storage.
};
struct StaticTexture {
    std::string identity; // Includes generation manifest, member and encoding.
    StaticEncoding encoding = StaticEncoding::Linear;
    std::vector<StaticMip> mips; // Exact complete authored chain; no regeneration.
    StaticStorage storage = StaticStorage::Rgba8;
};
struct StaticSampler {
    std::uint32_t wrap_s = 10497, wrap_t = 10497;
    std::uint32_t min_filter = 9987, mag_filter = 9729; // Validated glTF sampler values.
};
struct StaticTextureBinding {
    std::shared_ptr<const StaticTexture> texture; // Null means role-specific fallback.
    StaticSampler sampler;
    std::uint32_t source_uv_set = 0; // Provenance: already selected in StaticVertex::uv.
    std::array<double, 2> offset{0, 0}, scale{1, 1};
    double rotation = 0; // Sampling = offset + rotation(scale * raw_uv).
};
enum class StaticTextureRole : std::size_t {
    BaseColor,
    MetallicRoughness,
    Normal,
    Occlusion,
    Emissive,
    Thickness,
    Transmission,
    Count
};
inline constexpr auto kStaticTextureCount = static_cast<std::size_t>(StaticTextureRole::Count);

struct StaticGlassVolume {
    double transmission = 1;
    double ior = 1.5;
    double thickness = 0;            // Mesh metres before instance scale.
    double attenuation_distance = 0; // Zero encodes omitted (infinite).
    std::array<double, 3> attenuation_color{1, 1, 1};
};
enum class StaticAlphaMode {
    Opaque,
    Mask,
    Blend
};
// Numeric tags are shared by static_asset.frag and lighting_pass.frag.
enum class StaticFinishKind {
    Legacy,
    Glossy,
    Coat,
    Pearl,
    Sheen,
    Thin,
    Polished,
    Brushed,
    Subsurface
};
// Close-up relief authored on the material. Unset lets the renderer guess from
// the id and log that it did, for content older than the field.
enum class StaticGrain {
    Unset,
    None,
    Cloth,
    Wood,
    Leather,
    Stone
};
struct StaticFinish {
    StaticFinishKind kind = StaticFinishKind::Legacy;
    double dielectric_f0 = .04;
    double coat = 0, coat_roughness = .1;
    std::array<double, 3> sheen{};
    double sheen_roughness = .5;
    double iridescence = .65, film_ior = 1.3, thickness_nm = 400;
    double transmission = .35;
    double anisotropy = .65, rotation = 0;
    double thickness = .01, attenuation_distance = .02; // Metres at authored scale.
    std::array<double, 3> attenuation_color{1, .4, .2};
};
// One generation shares both arrays. Entry i selects base layer i and
// linear layers 2*i (normal with height in alpha) and 2*i+1 (ORM).
struct StaticTextureArray {
    std::string identity;
    std::uint32_t edge = 0, entries = 0;
    std::vector<std::uint8_t> base_srgb8_alpha8, data_rgba8;
};

// Edge wear, grime, layering and macro tint knobs, fully resolved by the loader.
// Disabled knobs leave the draw byte-identical to a material without wear.
struct StaticWearKnobs {
    bool enabled = false;
    double edge_gain = 0, edge_threshold = 0.4, grime_gain = 0, grime_threshold = 0.3;
    std::array<double, 3> layer_albedo{1, 1, 1};
    double layer_roughness = 1, layer_metallic = 0;
    std::array<double, 3> grime_color{1, 1, 1};
    double grime_roughness = 0, layer_contrast = 1, layer_height_influence = 0;
    double cavity_ao = 0, macro_amplitude = 0, macro_scale = 1;
};
struct StaticMaterial {
    std::string identity;
    std::array<double, 4> base_color{1, 1, 1, 1};
    std::array<double, 3> emissive{0, 0, 0};
    double metallic = 1, roughness = 1, normal_scale = 1, occlusion_strength = 1;
    StaticAlphaMode alpha_mode = StaticAlphaMode::Opaque;
    double alpha_cutoff = .5;
    bool double_sided = false;
    std::array<StaticTextureBinding, kStaticTextureCount> textures;
    StaticFinish finish;
    std::optional<StaticGlassVolume> glass; // Absent for extension-free BLEND meshes.
    std::shared_ptr<const StaticTextureArray> library;
    std::uint32_t library_entry = 0;
    std::array<float, 2> strip_v{0, 1}; // Offset and scale. Identity means a repeating tile.
    double emissive_strength = 1;
    StaticWearKnobs wear;
    // Identity defaults preserve the legacy glTF emissive factor and fallback.
    double glow_intensity = 1, glow_pulse = 1, glow_response = 0;
    double landmark_radius = 0;
    std::string landmark_hum;
    StaticGrain grain = StaticGrain::Unset;
    bool living_glow = false; // A masked plant emitter that fades out in daylight.
};

// Immutable validated generation, loaded by the real pinned PrefabAsset reader.
// project_root is UTF-8. BLEND draws share the glass OIT pass.
// No file access after successful load.
class StaticPrefab {
public:
    static std::shared_ptr<const StaticPrefab> Load(const std::string& project_root,
                                                    const std::string& generation_id,
                                                    const std::string& manifest_sha256);
    ~StaticPrefab();
    const std::string& generation_id() const;
    const std::string& manifest_sha256() const;

private:
    struct Impl;
    explicit StaticPrefab(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
    friend class StaticScene;
};
struct StaticDrawKey {
    std::string instance_id, node_id;
    std::uint32_t primitive_index = 0;
    bool operator==(const StaticDrawKey&) const = default;
};
struct StaticDraw {
    StaticDrawKey key;
    std::string material_id;
    std::shared_ptr<const StaticPrefab> generation;
    std::shared_ptr<const StaticMesh> mesh;
    std::shared_ptr<const StaticMaterial> material;
    StaticMatrix4 model = kStaticIdentity;
    StaticMatrix3 normal{}; // Inverse transpose of model linear part, in world space.
    bool reverse_front_face = false;
    StaticBounds world_bounds;
    PropVariation variation{};
    Props::StoryPlacement story{};
    double story_origin_y = 0; // Shared across all nodes of the placement.
    PropSurfaceState surface{};
    bool hero_held = false;
    std::uint8_t lod_level = 0;
    bool merged_proxy = false; // One replacement instance, even when reusing a member key.
    bool shadow_only = false;  // Hidden from camera passes while still casting shadows.
    bool cast_shadow = true;   // False suppresses sun and local shadow casting.
    std::uint32_t motion_generation = 0; // Reset motion if a new owner reuses this instance id.
};
struct StaticDrawSnapshot {
    std::uint64_t revision = 0;
    std::vector<StaticDraw>
        draws; // Stable instance ID, authored parent-first node, primitive order.
    // The compositor appends this many moving draws. Their transforms and visibility
    // can change between frames while the bindings and order of the list stay fixed.
    std::size_t equipment_count = 0;
};
// Place an immutable group of draws, preserving the authored transforms and
// shared resources. Recompute bounds from local meshes to avoid AABB inflation.
std::shared_ptr<const StaticDrawSnapshot> PlaceStaticDraws(const StaticDrawSnapshot& source,
                                                           const std::string& instance,
                                                           const StaticMatrix4& placement,
                                                           std::uint64_t revision,
                                                           PropAppearance appearance = {});

struct StaticLocalMatrixUpdate {
    std::string instance_id, node_id;
    StaticMatrix4 local = kStaticIdentity;
};
struct StaticNodeMatrix {
    std::string node_id;
    StaticMatrix4 local = kStaticIdentity;
};
struct StaticInstanceDescription {
    std::string instance_id;
    std::shared_ptr<const StaticPrefab> prefab;
    StaticMatrix4 placement = kStaticIdentity;
    std::vector<StaticNodeMatrix> locals; // Every descriptor node exactly once.
    PropAppearance appearance{};
};

// Single owning thread. Snapshots/resources are immutable and can outlive the scene.
// Every mutation requires the current revision; failure preserves snapshot identity.
// No GL, file watching, callbacks, or geometry rebuild occurs in local-matrix updates.
class StaticScene {
public:
    StaticScene();
    ~StaticScene();
    StaticScene(const StaticScene&) = delete;
    StaticScene& operator=(const StaticScene&) = delete;
    std::shared_ptr<const StaticDrawSnapshot> Snapshot() const;
    void Replace(const std::string& instance_id,
                 std::shared_ptr<const StaticPrefab> prefab,
                 const StaticMatrix4& placement,
                 std::uint64_t expected_revision,
                 PropAppearance appearance = {});
    void UpdateLocalMatrices(std::span<const StaticLocalMatrixUpdate> updates,
                             std::uint64_t expected_revision);
    void Remove(const std::string& instance_id, std::uint64_t expected_revision);
    // Complete replacement, including removals, commits once after all instances
    // and exact node membership validate. Decoded immutable resources are reused.
    void ReplaceAll(std::span<const StaticInstanceDescription> instances,
                    std::uint64_t expected_revision);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Luminumbra::Rendering
