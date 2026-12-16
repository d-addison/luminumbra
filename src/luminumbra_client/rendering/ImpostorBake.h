#pragma once

//  far-field tree impostors, : the ATLAS BAKE.
//
// Renders the static tree parts from each full-sphere octahedral view direction
// (OctaImpostor.h) into a single texture atlas — one tile per direction — and
// writes it out (PPM + a per-tile coverage JSON) for review. A distant tree later
// draws ONE camera-facing quad sampling the tile(s) nearest the view direction, so
// a vast forest's far field collapses to a few quads + one shared atlas.
//
// This is a render-only offline-ish bake: it needs a current GL context (run from
// the client's render loop via --bake-tree-impostor). Nothing here is hashed.

#include "ImpostorCoverage.h"
#include "OctaImpostor.h"
#include "StaticModelTex.h"

#include <array>
#include <string>

namespace Luminumbra::Rendering {

class RenderPipeline; // for the loaded static-model texture array + per-part layers

struct ImpostorBakeResult {
    bool ok = false;
    int atlas_size = 0;      // atlas side length in pixels (gridResolution * tileResolution)
    float mean_coverage = 0; // mean fraction of non-background (tree) pixels across all tiles
    float min_coverage = 0;  // the emptiest tile's coverage (a sanity floor — 0 => a blank tile)
    std::string error;       // populated when ok == false
};

// Bakes the tree leaf + branch parts into an octahedral impostor atlas and writes:
//   <outBasePath>            -> the atlas as a binary PPM (RGB; tree on a keyed background)
//   <outBasePath>.json       -> { atlas_size, grid, mean_coverage, min_coverage, per-tile coverage
//   }
// rootDir contains the acquired game-assets/tree-small-02/1.0.0 pack. The pipeline
// supplies each part's albedo, normal and surface maps and authored opacity cutoff.
// The companion _normal PPM exposes packed normal-RG / roughness-B channels.
// Requires a current GL context.
ImpostorBakeResult BakeTreeImpostorAtlas(const std::string& outPpmPath,
                                         const std::string& rootDir,
                                         const RenderPipeline& rp,
                                         const OctaImpostorGrid& grid);

// Runtime variant: bakes the impostor atlas into two KEPT GL_TEXTURE_2D handles (albedo +
// object-space normal) for the runtime LOD3 impostor draw to sample. The caller owns/deletes the
// textures. Also reports the tree's local-space bounding sphere (center + radius) so the runtime
// billboard can be sized to match the geometry it replaces. No disk output. Requires a current GL
// context.
struct ImpostorAtlasTextures {
    bool ok = false;
    unsigned int albedoTex = 0; // GL_TEXTURE_2D, atlas_size^2, linear albedo (alpha zero = empty)
    unsigned int normalTex = 0; // octahedral object normal RG, roughness B, occlusion A
    int grid = 0;               // tiles per axis (== OctaImpostorGrid.gridResolution)
    Vec3f center{};             // tree local bounding-sphere center
    float radius = 0;           // tree local bounding-sphere radius (billboard half-size)
    std::string error;
    ImpostorCoverage alpha_coverage;
    double max_switch_pixels = 0;
    double min_iou = 0; // Zero for legacy packs without reference views.

    bool drawable() const {
        return ok && albedoTex != 0 && normalTex != 0 && alpha_coverage.usable();
    }
};
ImpostorAtlasTextures BakeTreeImpostorAtlasToTextures(const std::string& rootDir,
                                                      const RenderPipeline& rp,
                                                      const OctaImpostorGrid& grid);

// Releases both atlas textures in one call. Requires a current GL context.
void DeleteImpostorTextures(unsigned int albedo, unsigned int normal);

struct Canopy;
struct TreeBakeMaterials {
    unsigned int albedo = 0, normal = 0, surface = 0;
    std::array<StaticModelTex, 3> parts{};
};
TreeBakeMaterials TreeMaterials(const RenderPipeline& rp);
ImpostorAtlasTextures BakeCanopyAtlas(const Canopy& tree, const TreeBakeMaterials& materials);

} // namespace Luminumbra::Rendering
