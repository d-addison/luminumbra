#pragma once

// One physical material ID per surface. Friction, density, footstep/impact/scrape sound,
// acoustic class and bands, decals, burnability, wetness response, break behaviour and the
// albedo band all key off the entry with that ID, so no parallel table can drift.
//
// The registry is immutable data loaded from `data/common/physical_materials.json` (schema
// `luminumbra.physical_materials.v1`, documented in docs/schemas). Loading is strict and
// deterministic: unknown keys, duplicate keys, duplicate or unsorted IDs, out-of-range values
// and malformed identifiers are refused with std::invalid_argument and nothing is published.
// Nothing here feeds world_hash; burn seeds are copied into CombustibleComponent by the caller.

#include "../components/CombustionComponents.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Materials {

inline constexpr std::string_view kPhysicalMaterialsSchema = "luminumbra.physical_materials.v1";
// Three fixed bands, matching Steam-Audio-style presets: low (<800 Hz), mid, high (>8 kHz).
inline constexpr std::size_t kAcousticBandCount = 3;
inline constexpr std::size_t kMaxPhysicalMaterials = 4096;
inline constexpr std::size_t kMaxPhysicalMaterialBytes = 1024u * 1024u;

enum class AcousticClass : std::uint8_t {
    Wood,
    Stone,
    Ceramic,
    Metal,
    Glass,
    HardOrganic,
    SoftOrganic,
    Earth,
    Count
};

[[nodiscard]] std::string_view AcousticClassName(AcousticClass value);

// `^[a-z][a-z0-9_]{0,63}$`, shared by material, event and decal-class identifiers.
[[nodiscard]] bool IsPhysicalMaterialId(std::string_view id);

using BandValues = std::array<float, kAcousticBandCount>;

// An authored approximation: a shipped bank event adjusted by gain and pitch, so a material
// whose own recording does not exist yet is never silent.
struct SoundFallback {
    std::string event;
    float gainDb = 0.0f;
    float pitchRatio = 1.0f;
};

struct SoundBinding {
    std::string event; // The authored event the producer will deliver.
    SoundFallback fallback;
};

struct BurnProfile {
    bool flammable = false;
    std::uint16_t fuelMilli = 0;
    std::uint16_t moistureMilli = 0;
    std::uint32_t burnTicks = 0; // Fixed 30 Hz ticks.
    float ignitionRadiusM = 0.0f;
};

struct WetnessResponse {
    float darkening = 0.0f;      // Fraction of albedo luminance lost when fully wet.
    float roughnessDelta = 0.0f; // Added to roughness when fully wet (negative is glossier).
    float dryingRatePerS = 0.0f; // Fraction of wetness lost per second.
    float retention = 0.5f;      // Weight of pore water, zero for a sealed surface.
};

struct PhysicalMaterial {
    std::string id;
    float friction = 0.0f;
    float restitution = 0.0f;
    float densityKgM3 = 0.0f;
    AcousticClass acousticClass = AcousticClass::Stone;
    SoundBinding footstep;
    SoundBinding impact;
    SoundBinding scrape;
    BandValues absorption{};
    BandValues scattering{};
    BandValues transmission{};
    BurnProfile burn;
    WetnessResponse wetness;
    // Joules for a 1 kg reference part; the break system scales by part mass.
    float breakEnergyJ = 0.0f;
    float albedoMin = 0.0f; // Linear relative luminance band of the base colour.
    float albedoMax = 0.0f;
    std::string decalClass;
    bool transparent = false;
    float translucency = 0.0f;
};

class PhysicalMaterialRegistry {
public:
    // Throws std::invalid_argument on any violation; no partial registry is observable.
    [[nodiscard]] static PhysicalMaterialRegistry Parse(std::string_view json);
    [[nodiscard]] static PhysicalMaterialRegistry LoadFile(const std::string& path);

    // Materials in ascending ID order (the file must already be sorted).
    [[nodiscard]] std::span<const PhysicalMaterial> Materials() const {
        return m_materials;
    }
    [[nodiscard]] const PhysicalMaterial* Find(std::string_view id) const;
    // SHA-256 of the canonical (key-sorted, formatting-free) document: pin it in a kit.
    [[nodiscard]] const std::string& Digest() const {
        return m_digest;
    }

private:
    std::vector<PhysicalMaterial> m_materials;
    std::string m_digest;
};

// Seeds CombustibleComponent from a flammable material; nullopt when not flammable.
[[nodiscard]] std::optional<Components::CombustibleComponent>
CombustibleSeed(const PhysicalMaterial& material);

// Mass in kilograms of a solid of `volumeM3` made of this material.
[[nodiscard]] float MassKg(const PhysicalMaterial& material, float volumeM3);

} // namespace Luminumbra::Materials
