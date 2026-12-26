#pragma once

#include "luminumbra_common/authoring/VariationSet.h"
#include "luminumbra_common/core/DeterministicRng.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <luminumbra/rendering/PropVariation.h>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Destruction {
struct FractureSet;
}

namespace Luminumbra::Client::App {

// Prop geometry is authored in metres in a right-handed bench frame: +Y is up and +Z is the
// working direction. All prop coordinates below are expressed in that frame.
using KitVec3 = std::array<double, 3>;

struct KitFrame {
    KitVec3 origin{};
    std::array<KitVec3, 3> axes{}; // Orthonormal x, y, z with x cross y equal to z.
};

struct KitSocket {
    std::string name;
    KitFrame frame; // Expressed in the bench frame.
};

struct KitProxy {
    enum class Shape {
        Box,
        Sphere,
        Capsule,
        Hull
    };
    Shape shape = Shape::Box;
    KitVec3 center{};            // Box, sphere and capsule centre.
    KitVec3 halfExtents{};       // Box only. Axis-aligned in the bench frame.
    double radius = 0;           // Sphere and capsule.
    double halfHeight = 0;       // Capsule cylinder half length along +Y.
    std::vector<KitVec3> points; // Hull only.
};

// The placeable-object contract. Limits are shared with the offline validator in
// tools/assets/asset_kit.py and documented in docs/schemas/asset-kit.v2.schema.json.
struct KitProp {
    static constexpr std::size_t maxFootprintVertices = 32;
    static constexpr std::size_t maxProxies = 8;     // One structural body budget.
    static constexpr std::size_t maxHullPoints = 32; // Per hull proxy.
    static constexpr std::size_t maxSockets = 16;
    static constexpr std::size_t maxMaterialSlots = 16;
    static constexpr std::uint32_t maxMassGrams = 10'000'000;
    static constexpr std::size_t maxContainerBytes = 16 * 1024;
    KitFrame bench;
    KitVec3 itemOrigin{};                         // Entity origin in the bench frame.
    std::vector<std::array<double, 2>> footprint; // (x, z) with positive shoelace area.
    std::array<double, 2> contactCentroid{};      // (x, z) area centroid of contact hull.
    KitVec3 supportNormal{};                      // Unit vector in the bench frame.
    std::uint32_t massGrams = 0;
    std::string materialId;                           // Default physical material.
    std::map<std::string, std::string> materialSlots; // GLB material name to material ID.
    std::vector<KitProxy> proxies;
    std::vector<KitSocket> sockets;
    std::shared_ptr<const Destruction::FractureSet> fractureSet{};
    std::string fractureGlb;   // Fragment GLB key, empty if absent.
    std::string containerJson; // Reserved free object, canonical dump.
    Rendering::PropVariationRanges variation{};
    bool morph = false; // GLBs are validated with the morph profile and may carry targets.
};

struct KitPlantStage {
    std::string stage;
    std::vector<std::string> lodGlbs;
    std::vector<std::optional<double>> maxDeviationM;
    std::optional<std::size_t> closeupTriangles;
    std::string closeupReason;
};

struct KitPlantGrowth {
    // Every stage is rooted at the origin with +Y up.
    std::string texturePage;
    bool grows = false;
    std::vector<KitPlantStage> stages; // Sprout, young, adult, old, dead.
    std::vector<std::string> warnings; // Outline advice survives bundle and variation joins.
};

struct KitPart {
    std::string kind;
    std::string soundId;              // Empty for props, whose audio comes from material_id.
    std::vector<std::string> lodGlbs; // Index is the contiguous LOD level.
    std::optional<KitProp> prop;      // Present exactly when kind is "prop".
    bool held = false;
    bool hero = false;
    std::vector<std::optional<double>> maxDeviationM; // Parallel to lodGlbs.
    std::optional<KitPlantGrowth> plantGrowth{};      // lodGlbs above stays the adult chain.

    [[nodiscard]] unsigned LodPixelLimit() const {
        return held || hero ? 1U : 2U;
    }

    [[nodiscard]] std::size_t TriangleLimit(std::size_t level) const;
};

struct BiomeContent {
    std::uint8_t id;
    std::string name;
    std::map<std::string, std::string> surfaceParts; // Palette slot to part ID.
    std::vector<std::string> scatterParts;           // Atlas order.
};

// The card renderer needs the same key-to-part join even without installed mesh LODs.
struct BiomeScatterBindings {
    std::string kitId;
    std::map<std::string, std::string> parts;
};

[[nodiscard]] BiomeScatterBindings LoadBiomeScatterBindings(std::string_view bindings);

struct KitBundle {
    std::uint32_t index = 0;
    std::uint32_t count = 1;
};

// A separate domain keeps visual choice independent of placement and simulation streams.
inline std::size_t SpeciesVariantIndex(std::uint64_t seed, std::size_t count) {
    return count > 1 ? luminumbra::core::DeterministicRng::mix(seed ^ 0x56415249414E5401ull) % count
                     : 0;
}

using Authoring::VariationPart;
using Authoring::VariationPools;
using Authoring::VariationSet;
using Authoring::VariationSets;

struct KitLibrarySlot {
    std::string name, pin, id, strip, finish;
    bool macroTint = false;
};

enum class KitAdmission {
    Mod,
    FirstParty,
    OfficialServerList
};

struct KitGlbUsage {
    std::uint64_t glbBytes = 0;
    std::uint64_t textureBytes = 0; // Embedded images, charged as complete RGBA8 mip chains.
    std::uint32_t textureEdge = 0;
};

struct WorldContentKit {
    static constexpr int materialVersion = 1;
    static constexpr int acousticVersion = 1;
    int schemaVersion = 1; // 1 for asset_kit.v1, 2 for asset_kit.v2.
    std::string kitId;
    KitBundle bundle;                              // {0,1} unless a v2 kit is split.
    std::map<std::string, std::string> glbDigests; // GLB key to sha256, for bundle merging.
    std::map<std::string, KitGlbUsage> glbUsage;   // Once per member, including fracture meshes.
    std::map<std::string, std::string> fractureSidecarDigests;
    // Taken from the pinned GLB, independent of any compiled cache receipt.
    std::map<std::string, std::vector<KitLibrarySlot>> librarySlots;
    std::map<std::string, KitPart> parts;
    BiomeScatterBindings scatterBindings;
    std::vector<BiomeContent> biomes; // First-match order, not indexed by biome ID.
    std::map<std::string, std::vector<std::string>> speciesVariants;
    std::set<std::string> treeSpecies;
    // Scatter part to its one-based cover surface page. Empty: procedural blades.
    std::map<std::string, std::uint32_t> coverSlots;
    KitAdmission admission = KitAdmission::Mod;
    std::vector<std::string> warnings;
    VariationSets variations;
    [[nodiscard]] const std::string& scatterPart(const std::string& anchor,
                                                 std::uint64_t seed) const;

    // Load after kit admission or bundle merge. A failed replacement leaves all bindings intact.
    void loadVariationSets(std::string_view sidecar);
};

enum class AcousticClass {
    Contact,
    Rustle
};

struct PartSound {
    std::string soundId;
    std::string event;
    AcousticClass acousticClass = AcousticClass::Contact;
    std::size_t lodCount = 0;
};

// Keyed by part ID. A kit without a sound sidecar remains silent.
using PartSounds = std::map<std::string, PartSound>;
[[nodiscard]] PartSounds
LoadPartSounds(const WorldContentKit& kit, std::string_view sidecar, std::string_view bank);

// The caller supplies immutable GLBs and fracture sidecars keyed by relative path.
// Admission verifies the exact bytes and all joins before returning any metadata.
// Throws std::invalid_argument on malformed input or a mismatched reviewed pin.
using KitGlbs = std::map<std::string, std::span<const std::uint8_t>>;
struct KitLoadOptions {
    // Resolves a physical material ID against the registry. Required when a v2 kit has props;
    // the loader never guesses, so a missing resolver refuses every prop part.
    std::function<bool(std::string_view)> hasPhysicalMaterial;
    bool strictVariants = false; // Refuse undersized species independently of admission policy.
    KitAdmission admission = KitAdmission::Mod;
    // Resolve against the independently pinned library. Unknown tint counts as disabled.
    std::function<bool(const KitLibrarySlot&)> hasMacroTint{};
};

// Recheck complete kits, including their current sidecars, before listing a mod set.
void ValidateOfficialModSet(std::span<const WorldContentKit> kits);

[[nodiscard]] WorldContentKit LoadWorldContentKit(std::string_view atlas,
                                                  std::string_view bindings,
                                                  std::string_view manifest,
                                                  const KitGlbs& glbs,
                                                  std::string_view expectedSha256,
                                                  const KitLoadOptions& options = {});

// Loads a v2 kit manifest without a biome atlas. Prop-only kits and individual bundles of a
// split kit use this entry point. The pin is the sha256 of the canonical manifest dump.
// Surface and scatter parts load but stay unbound; biome resolution needs the full loader.
// Throws std::invalid_argument when the manifest is v1 or otherwise malformed.
[[nodiscard]] WorldContentKit LoadAssetKit(std::string_view manifest,
                                           const KitGlbs& glbs,
                                           std::string_view expectedSha256,
                                           const KitLoadOptions& options = {});

// Offline member parsing only. The delivery checker resolves the physical material IDs
// and joins the inventory to decoded members before admitting the kit.
void ValidateAssetKitManifest(std::string_view manifest);

// Check one pinned stage model for single-file compilation. Returns its grows declaration.
// Cross-stage comparisons and bundle budgets remain the responsibility of LoadAssetKit.
[[nodiscard]] bool ValidatePlantMember(std::string_view manifest,
                                       const std::string& name,
                                       std::span<const std::uint8_t> bytes);

// Canonical manifest digest used as the pin for LoadAssetKit.
[[nodiscard]] std::string AssetKitDigest(std::string_view manifest);

// Merges every bundle of one split kit. Requires the same kit_id, schema version and
// bundle.count, each index in [0, count) present exactly once, unique part IDs and sound IDs,
// and identical digests for any GLB key shared between bundles. Throws std::invalid_argument.
[[nodiscard]] WorldContentKit MergeKitBundles(std::span<const WorldContentKit> bundles);

} // namespace Luminumbra::Client::App
