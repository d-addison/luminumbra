#pragma once

#include "GlassOptics.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <istream>
#include <span>

namespace Luminumbra::Authoring {

// The fourth magic byte versions .lmesh. LMS2 is reserved for skinned geometry;
// LMS3 carries the per-vertex baked wear channel (WearBake.h).
// LMS4 keeps the LMSH geometry offsets and appends one material per compiled part,
// with optional KTX1 kit bindings and a final GLS1 trailer for refractive glass.
inline constexpr std::uint32_t kLMeshLegacyMagic = 0x48534d4c; // LMSH
inline constexpr std::uint32_t kLMeshMagic = 0x34534d4c;       // LMS4
// LMS5 keeps the LMSH vertex and index offsets, then stores one normalized
// RGBA8 wind tuple per compiled vertex, including fully anchored vertices.
inline constexpr std::uint32_t kLMeshWindMagic = 0x35534d4c; // LMS5
// LMS6 appends one binary32 growth order per vertex after the entire LMS5 wind stream.
inline constexpr std::uint32_t kLMeshGrowthMagic = 0x36534d4c; // LMS6
using WindWeights = std::array<std::uint8_t, 4>;

inline constexpr bool HasLMeshWind(std::uint32_t magic) {
    return magic == kLMeshWindMagic || magic == kLMeshGrowthMagic;
}

inline bool ValidGrowthOrder(float value) {
    return std::isfinite(value) && value >= 0 && value <= 1;
}

struct LMeshHeader {
    std::uint32_t magic;
    std::uint32_t vertexCount;
    std::uint32_t indexCount;
    float boundingSphere[4];
};
static_assert(sizeof(LMeshHeader) == 28);

// Byte-backed readers may have unaligned storage. Validate even unreferenced vertices
// before compacting individual draws or using just the position and index buffers.
inline bool
ValidGrowthMesh(std::span<const std::byte> bytes, std::uint32_t vertices, std::uint32_t indices) {
    static_assert(sizeof(float) == 4);
    const auto extent = sizeof(LMeshHeader) + 40ull * vertices + 4ull * indices;
    if (!vertices || !indices || bytes.size() != extent) {
        return false;
    }
    auto orders = bytes.last(sizeof(float) * vertices);
    while (!orders.empty()) {
        float value{};
        std::memcpy(&value, orders.data(), sizeof(value));
        if (!ValidGrowthOrder(value)) {
            return false;
        }
        orders = orders.subspan(sizeof(value));
    }
    return true;
}

enum class LMeshAlphaMode : std::uint32_t {
    Opaque,
    Mask,
    Blend
};
struct LMeshMaterial {
    LMeshAlphaMode alpha_mode = LMeshAlphaMode::Opaque;
    std::array<float, 4> base_color{1, 1, 1, 1};
    float alpha_cutoff = .5f;
    // Linear emissive RGB and a separate engine-unit intensity multiplier in [0, 8].
    std::array<float, 3> emissive{};
    float emission_intensity = 0;

    bool operator==(const LMeshMaterial&) const = default;
    bool valid() const {
        const auto unit = [](float v) {
            return v >= 0 && v <= 1;
        };
        return alpha_mode <= LMeshAlphaMode::Blend && std::ranges::all_of(base_color, unit) &&
               unit(alpha_cutoff) && std::ranges::all_of(emissive, unit) &&
               emission_intensity >= 0 && emission_intensity <= 8;
    }
};
static_assert(sizeof(LMeshMaterial) == 40);

// A single-material kit references its existing .textures.json by source
// material, even when --primitive selects a nonzero material. Generated LODs
// share the base mesh's sidecars. Authored levels have their own index.
struct LMeshMaps {
    static constexpr std::uint32_t kTag = 0x3158544b; // KTX1
    static constexpr std::uint32_t kBase = 1, kEmissive = 2;
    std::uint32_t tag = kTag;
    std::uint32_t material = 0;
    std::uint32_t roles = 0;
    std::uint32_t generated_level = 0;

    bool operator==(const LMeshMaps&) const = default;
    bool valid() const {
        return tag == kTag && roles > 0 && roles <= (kBase | kEmissive) && generated_level <= 4;
    }
};
static_assert(sizeof(LMeshMaps) == 16);

inline bool ReadLMeshMaterial(std::istream& input, std::uint32_t magic, LMeshMaterial& material) {
    material = {};
    if (magic == kLMeshLegacyMagic || HasLMeshWind(magic))
        return true;
    return magic == kLMeshMagic &&
           input.read(reinterpret_cast<char*>(&material), sizeof(material)) && material.valid();
}

inline bool ReadLMeshGlass(std::istream& input, const LMeshMaterial& material, LMeshGlass& glass) {
    return material.alpha_mode == LMeshAlphaMode::Blend && material.base_color[3] > 0 &&
           input.read(reinterpret_cast<char*>(&glass), sizeof(glass)) && glass.valid() &&
           input.peek() == std::istream::traits_type::eof();
}
} // namespace Luminumbra::Authoring
