#pragma once

#include "ImpostorBake.h"
#include "TreeAtlas.h"

#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering {

// Keep the packed mip chains for pool changes. Upload only the requested
// suffix, so a reduced atlas has no hidden full-resolution GPU allocation.
struct TreeAtlasBake {
    StaticTexture albedo, normal;
    ImpostorCoverage coverage;
    Vec3f center{};
    float radius = 0;
    int grid = 0;
    std::string error;

    ImpostorAtlasTextures upload(unsigned first) const;
};

TreeAtlasBake BakeRuntimeTreeAtlas(const std::string& root,
                                   const TreeBakeMaterials& materials,
                                   TreeAtlasTier tier,
                                   const Canopy* tree);

} // namespace Luminumbra::Rendering
