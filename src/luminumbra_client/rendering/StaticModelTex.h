#pragma once
#include "SeasonRamp.h"
#include <optional>
#include <string>

namespace Luminumbra::Rendering {

// Per-mesh material metadata. SceneTextures owns the shared arrays and publishes
// a layer only after loading the complete albedo, normal and surface mip chains.
struct StaticModelTex {
    int albedoLayer = -1;
    int normalLayer = -1;
    int surfaceLayer = -1; // linear occlusion, roughness, metallic
    bool alphaTest = false;
    bool doubleSided = false;
    float metallicFactor = 1.0f;
    std::string physicalMaterial;
    bool retentionMask = false;
    std::optional<SeasonRamp> seasonRamp{};
};

} // namespace Luminumbra::Rendering
