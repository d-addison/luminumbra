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
    int atlas_size = 0;      // image side length in pixels, including any clear padding
    float mean_coverage = 0; // mean fraction of non-background (tree) pixels across all tiles
    float min_coverage = 0;  // the emptiest tile's coverage (a sanity floor — 0 => a blank tile)
    std::string error;       // populated when ok == false
};

// Bakes the tree leaf + branch parts into an octahedral impostor atlas and writes:
//   <outBasePath>            -> the atlas as a binary PPM (RGB; tree on a keyed background)
//   <outBasePath>.json       -> { atlas_size, grid, mean_coverage, min_coverage, per-tile coverage
//   }
// The tree is the pipeline's first canopy; without one, its parts are read from
// <rootDir>/<TreeMeshPrefix()>. The pipeline supplies each part's albedo, normal and
// surface maps and opacity cutoff.
// The companion _normal PPM exposes packed normal-RG / roughness-B channels.
// Requires a current GL context.
ImpostorBakeResult BakeTreeImpostorAtlas(const std::string& outPpmPath,
                                         const std::string& rootDir,
                                         const RenderPipeline& rp,
                                         const OctaImpostorGrid& grid);

class RenderResourceRegistry;
namespace Rhi {
struct ImpostorImages;
}

// A successful bake owns both colors until the caller discards them or
// transfers them to the runtime registry. Draws only receive generations.
struct ImpostorAtlasTextures {
    bool ok = false;
    unsigned int albedoTex = 0; // linear albedo, alpha zero outside the silhouette
    unsigned int normalTex = 0; // octahedral object normal RG, roughness B, occlusion A
    // The same two on a device other than OpenGL, which gives them no names.
    Rhi::TextureHandle albedoImage, normalImage;
    unsigned int imageSide = 0;
    bool imagePacked = false; // BC7 with all its mip levels, rather than plain RGBA8.
    int grid = 0;             // tiles per axis (== OctaImpostorGrid.gridResolution)
    Vec3f center{};           // tree local bounding-sphere center
    float radius = 0;         // tree local bounding-sphere radius (billboard half-size)
    std::string error;
    ImpostorCoverage alpha_coverage;
    double max_switch_pixels = 0;
    double min_iou = 0; // Zero for legacy packs without reference views.

    void discard();
    [[nodiscard]] Rhi::ImpostorImages
    adopt(RenderResourceRegistry& resources, unsigned int side, const std::string& part = {});
    bool drawable() const {
        const bool complete = albedoImage ? bool(normalImage) : albedoTex != 0 && normalTex != 0;
        return ok && complete && alpha_coverage.usable();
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
    // The three shared arrays on a device other than OpenGL, in the same order.
    std::array<Rhi::TextureHandle, 3> images{};
};
TreeBakeMaterials TreeMaterials(const RenderPipeline& rp);
ImpostorAtlasTextures BakeCanopyAtlas(const Canopy& tree, const TreeBakeMaterials& materials);

} // namespace Luminumbra::Rendering
