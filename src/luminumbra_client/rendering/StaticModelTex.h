#pragma once
#include "RenderResourceHandles.h"
#include "SeasonRamp.h"
#include <array>
#include <cstdint>
#include <glm/glm.hpp>
#include <optional>
#include <string>
#include <unordered_map>

namespace Luminumbra::Rendering {

// Per-mesh material metadata. SceneTextures owns the shared arrays and publishes
// a layer only after loading the complete albedo, normal and surface mip chains.
struct StaticModelTex {
    int albedoLayer = -1;
    int normalLayer = -1;
    int surfaceLayer = -1; // linear occlusion, roughness, metallic
    bool alphaTest = false;
    bool doubleSided = false;
    // Seen from behind, a leaf card turns its normal to the viewer. A bush does not: its
    // normals are those of its round body, and turned over they point into the ground.
    bool flipBackNormals = true;
    float metallicFactor = 1.0f;
    std::string physicalMaterial;
    bool retentionMask = false;
    std::optional<SeasonRamp> seasonRamp{};
    // A kit page: its own one-layer albedo, normal and surface textures, sampled at layer 0
    // in place of the shared arrays. Null handles select the shared arrays.
    std::array<Rhi::TextureHandle, 3> maps{};
    std::array<std::uint32_t, 3> mapNames{}; // The same textures for the atlas bake.
    float meanRoughness = 0;                 // Of a page, for the far picture.
    glm::vec4 leafLight{1, 1, 1, 0};         // Tint and share of transmitted light.
};

// Looking up an already loaded material cannot import or replace a texture.
struct StaticModelTexLookup {
    using Table = std::unordered_map<std::string, StaticModelTex>;
    const Table& textures;

    const StaticModelTex* operator()(const std::string& path) const {
        const auto it = textures.find(path);
        return it == textures.end() ? nullptr : &it->second;
    }
};

} // namespace Luminumbra::Rendering
