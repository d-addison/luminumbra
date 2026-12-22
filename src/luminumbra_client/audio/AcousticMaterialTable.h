#pragma once

// Data-driven acoustic material table and dynamic-body material classifier.
//
// Loaded from `data/audio/acoustic_materials.json` (schema
// `luminumbra.acoustic_materials.v1`, documented in docs/schemas). Pure CPU,
// GL-free, and audio-device-free so client acoustic propagation and standalone
// tests share one deterministic source of truth.
//
// Dynamic bodies resolve their explicit `material_id` from their definition
// when present and known; otherwise they fall back to `dynamic_body` (never
// silently classified as `stone`).

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Client::Audio {

inline constexpr std::string_view kAcousticMaterialsSchema = "luminumbra.acoustic_materials.v1";
inline constexpr std::string_view kDefaultDynamicBodyMaterialId = "dynamic_body";
inline constexpr std::size_t kMaxAcousticMaterialBytes = 1024u * 1024u;
inline constexpr std::size_t kMaxAcousticMaterials = 4096u;

inline constexpr auto kRequiredAcousticMaterialIds = std::to_array<std::string_view>({
    "dynamic_body",
    "foliage",
    "glass",
    "snow",
    "soil",
    "stone",
    "water",
    "wood",
});

struct AcousticBands {
    float low = 0.0f;
    float mid = 0.0f;
    float high = 0.0f;

    bool operator==(const AcousticBands&) const = default;
};

struct AcousticBandRangeHz {
    std::uint32_t low_min_hz = 0u;
    std::uint32_t low_max_hz = 800u;
    std::uint32_t mid_min_hz = 800u;
    std::uint32_t mid_max_hz = 8000u;
    std::uint32_t high_min_hz = 8000u;
    std::uint32_t high_max_hz = 24000u;

    bool operator==(const AcousticBandRangeHz&) const = default;
};

struct AcousticMaterial {
    std::string id;
    AcousticBands absorption;
    AcousticBands scattering;
    AcousticBands transmission;

    bool operator==(const AcousticMaterial&) const = default;
};

struct DynamicBodyAcousticDefinition {
    std::optional<std::string> material_id;
};

struct DynamicBodyAcousticClassification {
    const AcousticMaterial* material = nullptr;
    bool used_default_fallback = false;
};

// Identifier grammar: `^[a-z][a-z0-9_]{0,63}$`.
[[nodiscard]] bool IsAcousticMaterialId(std::string_view id);

class AcousticMaterialTable {
public:
    // Throws std::invalid_argument on any schema, type, range, or key violation.
    [[nodiscard]] static AcousticMaterialTable Parse(std::string_view json_bytes);
    [[nodiscard]] static AcousticMaterialTable LoadFile(const std::filesystem::path& path);

    [[nodiscard]] const AcousticMaterial* Find(std::string_view id) const;
    [[nodiscard]] const AcousticMaterial& Require(std::string_view id) const;
    [[nodiscard]] const AcousticMaterial& DefaultDynamicBodyMaterial() const;

    // Resolves a dynamic body's acoustic material from its definition.
    // When `definition.material_id` is present and matches an entry in this table,
    // returns that entry with `used_default_fallback == false`.
    // When absent, empty, or unknown, falls back to `dynamic_body` (never `stone`)
    // with `used_default_fallback == true`.
    [[nodiscard]] DynamicBodyAcousticClassification
    ClassifyDynamicBody(const DynamicBodyAcousticDefinition& definition) const;

    [[nodiscard]] const AcousticBandRangeHz& BandRanges() const {
        return m_band_ranges;
    }

    [[nodiscard]] std::size_t Size() const {
        return m_materials.size();
    }

    [[nodiscard]] bool Empty() const {
        return m_materials.empty();
    }

private:
    AcousticBandRangeHz m_band_ranges;
    std::string m_default_dynamic_material_id;
    std::map<std::string, AcousticMaterial, std::less<>> m_materials;
};

} // namespace Luminumbra::Client::Audio
