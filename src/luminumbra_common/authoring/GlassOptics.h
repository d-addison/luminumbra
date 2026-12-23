#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace Luminumbra::Authoring {

// Zero distance is the compiled representation of an omitted (infinite)
// attenuationDistance. Explicit zero in glTF must be rejected before conversion.
template<class Optics>
bool ValidGlassOptics(const Optics& glass) {
    return glass.transmission > 0 && glass.transmission <= 1 && glass.ior >= 1 &&
           glass.ior <= 2.5 && glass.thickness >= 0 && glass.thickness <= 2 &&
           (glass.attenuation_distance == 0 ||
            (glass.attenuation_distance >= .001 && glass.attenuation_distance <= 1000)) &&
           std::ranges::all_of(glass.attenuation_color, [](auto v) { return v >= 0 && v <= 1; });
}

// Optional LMS4 extension following the unchanged 40-byte BLEND record.
// The consumer binds the source GLB texture indices (stored one-based, 0 absent).
struct LMeshGlass {
    static constexpr std::uint32_t kTag = 0x31534c47; // GLS1
    std::uint32_t tag = kTag;
    float transmission = 0;
    float ior = 1.5f;
    float thickness = 0;
    float attenuation_distance = 0;
    std::array<float, 3> attenuation_color{1, 1, 1};
    float roughness = 1;
    std::array<std::uint32_t, 5>
        maps{}; // base, metallic-roughness, emissive, thickness, transmission

    bool operator==(const LMeshGlass&) const = default;
    bool valid() const {
        return tag == kTag && ValidGlassOptics(*this) && roughness >= 0 && roughness <= 1;
    }
};
static_assert(sizeof(LMeshGlass) == 56);
} // namespace Luminumbra::Authoring
