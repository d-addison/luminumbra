#pragma once

// Deferred-decal stamp data: the manifest, deterministic placement on kit parts, the per-frame
// budget and a procedural atlas. See docs/decals.md ({#decals}).
//
// The manifest is immutable data loaded from `data/common/decal_stamps.json` (schema
// `luminumbra.decal_stamps.v1`, documented in docs/schemas). Loading is strict and
// deterministic: unknown keys, duplicate keys, unsorted or duplicate identifiers, out-of-range
// values and dangling references are refused with std::invalid_argument and nothing is
// published. Placement is a pure function of the manifest, the part role, a seed and the part's
// existing state keys, so stamps need no save data and replicate for free: every peer that holds
// the same retained part state derives the same stamps. Nothing here feeds world_hash.

#include "PhysicalMaterial.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Materials {

inline constexpr std::string_view kDecalStampsSchema = "luminumbra.decal_stamps.v1";
// Receiver classes are bits of a 16 bit mask.
inline constexpr std::size_t kMaxDecalClasses = 16;
inline constexpr std::size_t kMaxDecalStamps = 64;
inline constexpr std::size_t kMaxStampRules = 256;
inline constexpr std::size_t kMaxSlotsPerRule = 16;
inline constexpr std::size_t kMaxStampChoicesPerSlot = 8;
// Prop kit v2 composites up to eight stamps per part.
inline constexpr std::size_t kMaxStampsPerPart = 8;
inline constexpr std::size_t kMaxDecalManifestBytes = 256u * 1024u;
inline constexpr std::uint32_t kMinAtlasCellPx = 16;
inline constexpr std::uint32_t kMaxAtlasCellPx = 256;
inline constexpr std::uint32_t kMaxAtlasColumns = 8;

using StampVec3 = std::array<float, 3>;

// The four strata of the prop-kit v2 surface composite, in application order.
enum class StampLayer : std::uint8_t {
    Maker,
    Trade,
    Damage,
    Repair,
    Count
};

// Selects the procedural atlas generator for a stamp cell.
enum class StampKind : std::uint8_t {
    MakerMark,
    Glyph,
    Crack,
    Repair,
    Scorch,
    Splatter,
    Count
};

[[nodiscard]] std::string_view StampLayerName(StampLayer value);
[[nodiscard]] std::string_view StampKindName(StampKind value);

struct DecalStamp {
    std::string id;
    StampKind kind = StampKind::MakerMark;
    StampLayer layer = StampLayer::Maker;
    // Bit i is set when the manifest class i may receive this stamp.
    std::uint16_t receiverMask = 0;
    std::array<float, 2> sizeM{0.1f, 0.1f}; // Footprint along the box X and Y axes.
    float depthM = 0.05f;                   // Box extent along the projection axis.
    StampVec3 tint{1.0f, 1.0f, 1.0f};       // Linear RGB multiplied into the atlas colour.
    float opacity = 1.0f;
    float normalStrength = 1.0f;
    // Added to the receiver's roughness at full coverage (negative is glossier).
    float roughnessDelta = 0.0f;
    // Surface-to-projection angle at which coverage starts and ends fading, in degrees.
    float angleFadeStartDeg = 45.0f;
    float angleFadeEndDeg = 80.0f;
    float edgeFade = 0.2f; // Fraction of the half extent that fades to zero at the box edge.
    std::uint32_t cell = 0;
};

struct StampSlot {
    std::string id;
    std::vector<std::uint32_t> stampIndices; // Candidates; the seed picks one.
    StampVec3 anchor{};                      // Part-local position on the surface.
    StampVec3 normal{0.0f, 1.0f, 0.0f};      // Part-local outward surface normal.
    std::array<float, 2> jitterM{};          // Seeded offset along the surface tangents.
    std::array<float, 2> rollDeg{};          // Seeded roll range around the normal.
    std::uint16_t chanceMilli = 1000;
    std::string state; // Empty is always active; otherwise the part state key that enables it.
};

struct StampRule {
    std::string role; // The kit part role this applies to.
    std::vector<StampSlot> slots;
};

struct DecalAtlasSpec {
    std::uint32_t cellPx = 64;
    std::uint32_t columns = 4;
};

class DecalManifest {
public:
    // Throws std::invalid_argument on any violation; no partial manifest is observable.
    [[nodiscard]] static DecalManifest Parse(std::string_view json);
    [[nodiscard]] static DecalManifest LoadFile(const std::string& path);

    [[nodiscard]] std::span<const std::string> Classes() const {
        return m_classes;
    }
    [[nodiscard]] std::span<const DecalStamp> Stamps() const {
        return m_stamps;
    }
    [[nodiscard]] std::span<const StampRule> Rules() const {
        return m_rules;
    }
    [[nodiscard]] const DecalAtlasSpec& Atlas() const {
        return m_atlas;
    }
    [[nodiscard]] const DecalStamp* FindStamp(std::string_view id) const;
    [[nodiscard]] const StampRule* FindRule(std::string_view role) const;
    // The class bit for a decal-class identifier, or zero when the class is not declared.
    [[nodiscard]] std::uint16_t ClassBit(std::string_view decalClass) const;
    // SHA-256 of the canonical document.
    [[nodiscard]] const std::string& Digest() const {
        return m_digest;
    }

private:
    std::vector<std::string> m_classes;
    std::vector<DecalStamp> m_stamps;
    std::vector<StampRule> m_rules;
    DecalAtlasSpec m_atlas;
    std::string m_digest;
};

// The receiver class bit of a physical material; zero when the manifest does not declare the
// material's decal class, so the material receives nothing.
[[nodiscard]] std::uint16_t ReceiverBitFor(const DecalManifest& manifest,
                                           const PhysicalMaterial& material);

// Every decal class a physical material uses must be declared by the manifest, or that material
// can never be addressed. Returns one message per undeclared class (empty means consistent).
[[nodiscard]] std::vector<std::string> UndeclaredReceiverClasses(const DecalManifest& manifest,
                                                                 const PhysicalMaterialRegistry&);

struct PlacedStamp {
    std::uint32_t stampIndex = 0;
    std::uint32_t slotIndex = 0;
    StampLayer layer = StampLayer::Maker;
    StampVec3 position{};
    StampVec3 normal{0.0f, 1.0f, 0.0f}; // Unit outward normal; the projection axis is its inverse.
    float rollRad = 0.0f;
    std::array<float, 2> sizeM{};
    float depthM = 0.0f;
};

// Deterministic stamps for one part. `activeStates` are the part's retained state keys (for
// example "worn" or "repaired"); a slot with a state key only applies while that key is present.
// The result holds at most kMaxStampsPerPart entries ordered by (layer, stamp id, slot) and is a
// pure function of the arguments: no clock, no global state, no platform-dependent arithmetic.
[[nodiscard]] std::vector<PlacedStamp>
PlaceStamps(const DecalManifest& manifest,
            std::string_view role,
            std::uint64_t seed,
            std::span<const std::string_view> activeStates = {});

enum class DecalQuality : std::uint8_t {
    Off,
    Low,
    Medium,
    High
};

[[nodiscard]] std::string_view DecalQualityName(DecalQuality value);
[[nodiscard]] bool ParseDecalQuality(std::string_view name, DecalQuality& value);

// Deterministic count budget, never a timing bar.
struct DecalBudget {
    std::uint32_t maxDecals = 0; // Per frame, across all batches.
    float maxDistanceM = 0.0f;   // Decals whose bounding sphere starts beyond this are culled.
};

[[nodiscard]] DecalBudget BudgetFor(DecalQuality quality);

struct DecalCandidate {
    std::uint64_t id = 0; // Stable tie-break; unique per candidate.
    StampVec3 center{};
    float radius = 0.0f;
};

// Inward-facing plane: a point is inside when dot(normal, p) + d >= 0.
using DecalFrustumPlane = std::array<float, 4>;

struct DecalSelection {
    std::vector<std::uint32_t> indices; // Ascending candidate indices, application order kept.
    std::uint32_t culledByDistance = 0;
    std::uint32_t culledByFrustum = 0;
    std::uint32_t culledByCap = 0;
};

// Culls by distance and frustum, then keeps the nearest `maxDecals` (ties broken by id). The
// result never exceeds the cap and never depends on candidate order except for the output order.
[[nodiscard]] DecalSelection SelectDecals(std::span<const DecalCandidate> candidates,
                                          const StampVec3& eye,
                                          const DecalBudget& budget,
                                          std::span<const DecalFrustumPlane> frustum = {});

struct DecalAtlasImage {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // RGBA8. RGB is the linear stamp colour, A is coverage and doubles as the height field the
    // shader differentiates for the decal normal.
    std::vector<std::uint8_t> rgba;
};

// Bakes every stamp cell of the manifest. Deterministic integer hashing and fixed-order float
// arithmetic; bytes are identical for identical manifests.
[[nodiscard]] DecalAtlasImage BakeProceduralAtlas(const DecalManifest& manifest);

// Atlas rectangle of a stamp in normalised texture space: {u0, v0, u1, v1}.
[[nodiscard]] std::array<float, 4> AtlasRect(const DecalManifest& manifest, const DecalStamp&);

} // namespace Luminumbra::Materials
